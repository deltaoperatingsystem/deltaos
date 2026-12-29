#include <arch/amd64/mmu.h>
#include <mm/pmm.h>
#include <mm/mm.h>
#include <mm/kheap.h>
#include <lib/string.h>
#include <lib/io.h>
#include <arch/amd64/percpu.h>
#include <arch/amd64/int/apic.h>
#include <arch/smp.h>
#include <arch/amd64/cpu.h>
#include <lib/spinlock.h>

static pagemap_t kernel_pagemap;

static uintptr mmu_read_cr3(void) {
    uintptr cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

static bool mmu_is_current_pagemap(pagemap_t *map) {
    return map && map->top_level == mmu_read_cr3();
}

static void mmu_flush_current_tlb(void) {
    uintptr cr3 = mmu_read_cr3();
    __asm__ volatile ("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

static void mmu_flush_all_tlb(void) {
    uint64 cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & (1ULL << 7)) {
        //toggling CR4.PGE flushes both global and non-global TLB entries
        __asm__ volatile ("mov %0, %%cr4" :: "r"(cr4 & ~(1ULL << 7)) : "memory");
        __asm__ volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");
    } else {
        mmu_flush_current_tlb();
    }
}

static void mmu_enable_pge(void) {
    uint64 cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (!(cr4 & (1ULL << 7))) {
        cr4 |= (1ULL << 7); //CR4.PGE
        __asm__ volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");
    }
}

pagemap_t *mmu_get_kernel_pagemap(void) {
    if (kernel_pagemap.top_level == 0) {
        //retrieve current PML4 from CR3 on first call
        kernel_pagemap.top_level = mmu_read_cr3();
    }
    return &kernel_pagemap;
}

uint64 mmu_get_kernel_cr3(void) {
    pagemap_t *map = mmu_get_kernel_pagemap();
    return (uint64)map->top_level;
}

static void mmu_write_msr(uint32 msr, uint64 val) {
    uint32 lo = val & 0xFFFFFFFF;
    uint32 hi = val >> 32;
    __asm__ volatile("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
}

static uint64 mmu_read_msr(uint32 msr) {
    uint32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64)hi << 32) | lo;
}

static uint64 *get_next_level(uint64 *current_table, uint32 index, bool allocate, bool user);

#define TLB_INVLPG_THRESHOLD 32

//global TLB shootdown state (one in-flight request at a time)
static spinlock_irq_t tlb_sd_lock = SPINLOCK_IRQ_INIT;
static volatile uintptr tlb_shootdown_virt = 0;
static volatile size tlb_shootdown_pages = 0;
static volatile uint64 tlb_shootdown_gen = 0;
static volatile uint64 tlb_shootdown_targets = 0;

static void tlb_flush_range_local(uintptr virt, size pages) {
    if (pages == 0) return;
    if (pages <= TLB_INVLPG_THRESHOLD) {
        for (size i = 0; i < pages; i++) {
            __asm__ volatile ("invlpg (%0)" :: "r"(virt + i * PAGE_SIZE) : "memory");
        }
        return;
    }
    if (virt >= 0xFFFF800000000000ULL) {
        mmu_flush_all_tlb();
    } else {
        mmu_flush_current_tlb();
    }
}

static void tlb_ack_gen(uint64 gen) {
    percpu_t *cpu = percpu_get();
    //monotonic: never move tlb_gen backwards
    uint64 cur = cpu->tlb_gen;
    while (cur < gen) {
        if (__sync_bool_compare_and_swap(&cpu->tlb_gen, cur, gen)) {
            break;
        }
        cur = cpu->tlb_gen;
    }
}

static bool tlb_gen_quiescent(uint64 gen) {
    uint64 targets = __atomic_load_n(&tlb_shootdown_targets, __ATOMIC_ACQUIRE);
    uint32 count = percpu_cpu_count();
    for (uint32 i = 0; i < count; i++) {
        if (!(targets & (1ULL << i))) continue;
        percpu_t *cpu = percpu_get_by_index(i);
        if (!cpu || !cpu->started) continue;
        if (cpu->tlb_gen < gen) return false;
    }
    return true;
}

void tlb_shootdown_receive(void) {
    //request slot is stable until every target of this gen has acked, so we can
    //snapshot without holding tlb_sd_lock
    uint64 gen = __atomic_load_n(&tlb_shootdown_gen, __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uintptr virt = tlb_shootdown_virt;
    size pages = tlb_shootdown_pages;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    //if a newer publish raced past us, re-read once
    uint64 regen = __atomic_load_n(&tlb_shootdown_gen, __ATOMIC_ACQUIRE);
    if (regen != gen) {
        gen = regen;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        virt = tlb_shootdown_virt;
        pages = tlb_shootdown_pages;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    }

    tlb_flush_range_local(virt, pages);
    arch_wmb();
    tlb_ack_gen(gen);
}

//sync AP tlb_gen with the global shootdown gen on bring-up
void mmu_tlb_sync_cpu(void) {
    for (;;) {
        uint64 g = tlb_shootdown_gen;
        mmu_flush_current_tlb();
        tlb_ack_gen(g);
        arch_rmb();
        if (tlb_shootdown_gen == g) break;
    }
}

void mmu_tlb_shootdown_range(uintptr virt, size pages) {
    tlb_flush_range_local(virt, pages);
    if (pages == 0) return;

    uint32 count = percpu_cpu_count();
    if (count <= 1) return;
    if (!apic_is_enabled()) return;

    percpu_t *self = percpu_get();
    bool is_kernel_va = (virt >= 0xFFFF800000000000ULL);
    if (!is_kernel_va && self && self->active_pagemap) {
        pagemap_t *cur_map = (pagemap_t *)self->active_pagemap;
        uint64 active = __atomic_load_n(&cur_map->active_cpus, __ATOMIC_ACQUIRE);
        if ((active & ~(1ULL << self->cpu_index)) == 0) {
            return;
        }
    }

    for (;;) {
        irq_state_t flags = spinlock_irq_acquire(&tlb_sd_lock);

        uint64 cur = tlb_shootdown_gen;
        //don't overwrite an in-flight request; drop the lock so we can take IPIs
        if (cur != 0 && !tlb_gen_quiescent(cur)) {
            spinlock_irq_release(&tlb_sd_lock, flags);
            while (!tlb_gen_quiescent(cur)) {
                arch_pause();
            }
            continue;
        }

        uint64 target_mask = 0;
        for (uint32 i = 0; i < count && i < MAX_CPUS; i++) {
            percpu_t *cpu = percpu_get_by_index(i);
            if (!cpu || cpu == self || !cpu->started) continue;
            target_mask |= (1ULL << i);
        }
        if (!is_kernel_va && self && self->active_pagemap) {
            pagemap_t *cur_map = (pagemap_t *)self->active_pagemap;
            target_mask &= __atomic_load_n(&cur_map->active_cpus, __ATOMIC_ACQUIRE);
        }
        if (target_mask == 0) {
            spinlock_irq_release(&tlb_sd_lock, flags);
            return;
        }

        uint64 gen = cur + 1;
        //publish virt/pages/targets before gen so receivers see the updated range
        tlb_shootdown_virt = virt;
        tlb_shootdown_pages = pages;
        tlb_shootdown_targets = target_mask;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        tlb_shootdown_gen = gen;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        //send shootdown IPIs only to targeted CPUs
        for (uint32 i = 0; i < count && i < MAX_CPUS; i++) {
            if (!(target_mask & (1ULL << i))) continue;
            percpu_t *cpu = percpu_get_by_index(i);
            apic_send_ipi(cpu->apic_id, IPI_TLB_SHOOTDOWN);
        }

        tlb_ack_gen(gen);

        //release lock before spinning so other CPUs can wait with IRQs enabled
        spinlock_irq_release(&tlb_sd_lock, flags);

        //wait for all targeted CPUs to ack
        for (uint32 i = 0; i < count && i < MAX_CPUS; i++) {
            if (!(target_mask & (1ULL << i))) continue;
            percpu_t *cpu = percpu_get_by_index(i);
            while (__atomic_load_n(&cpu->tlb_gen, __ATOMIC_ACQUIRE) < gen) {
                arch_pause();
            }
        }
        while (!tlb_gen_quiescent(gen)) {
            arch_pause();
        }
        return;
    }
}

static void mmu_init_pat(void) {
    //configure PAT (page attribute table)
    //index 0 (PAT=0, PCD=0, PWT=0) -> WB (write back) - default
    //index 1 (PAT=0, PCD=0, PWT=1) -> WT (write through) - default
    //index 2 (PAT=0, PCD=1, PWT=0) -> UC- (uncached minus) - default
    //index 3 (PAT=0, PCD=1, PWT=1) -> UC (uncached) - default
    //index 4 (PAT=1, PCD=0, PWT=0) -> WC (write combining) - custom
    // and so on so for

    uint64 pat = mmu_read_msr(MSR_IA32_PAT);
    pat &= ~(0x7ULL << 32); //clear PA4
    pat |= (0x1ULL << 32);  //set PA4 to 0x01 (WC)
    mmu_write_msr(MSR_IA32_PAT, pat);
}

void mmu_init_ap(void) {
    mmu_init_pat();
    mmu_enable_pge();
}

void mmu_init(void) {
    mmu_init_pat();
    mmu_enable_pge();
    
    pagemap_t *map = mmu_get_kernel_pagemap();
    uint64 *pml4 = (uint64 *)P2V(map->top_level);

    for (int i = 256; i < 512; i++) {
        get_next_level(pml4, i, true, false);
    }
}

static uint64 *get_next_level(uint64 *current_table, uint32 index, bool allocate, bool user) {
    uint64 entry = current_table[index];
    if (entry & AMD64_PTE_PRESENT) {
        //if this is a huge page, we cannot traverse further
        if (entry & AMD64_PTE_HUGE) return NULL;

        //if we need user access and entry doesn't have it, add it
        if (user && !(entry & AMD64_PTE_USER)) {
            current_table[index] = entry | AMD64_PTE_USER;
        }
        return (uint64 *)P2V(entry & AMD64_PTE_ADDR_MASK);
    }

    if (!allocate) return NULL;

    //allocate a new page for the next level table
    void *next_table_phys = pmm_alloc(1);
    if (!next_table_phys) return NULL;

    uint64 *next_table_virt = (uint64 *)P2V(next_table_phys);
    memset(next_table_virt, 0, PAGE_SIZE);

    //set entry in current table to point to new table
    //we set all permissions here as actual permissions are enforced in the leaf PTE
    uint64 flags = AMD64_PTE_PRESENT | AMD64_PTE_WRITE;
    if (user) flags |= AMD64_PTE_USER;
    current_table[index] = (uintptr)next_table_phys | flags;

    return next_table_virt;
}

//debug: walk page table for address and print each level
void mmu_debug_walk(pagemap_t *map, uintptr virt, const char *label) {
    uint64 *pml4 = (uint64 *)P2V(map->top_level);

    printf("[mmu] walk %s virt=0x%lx PML4=0x%lx\n", label, virt, map->top_level);

    uint64 pml4_entry = pml4[PML4_IDX(virt)];
    printf("[mmu]   PML4[%d]=0x%lx\n", PML4_IDX(virt), pml4_entry);
    if (!(pml4_entry & AMD64_PTE_PRESENT)) {
        printf("[mmu]   STOP: PML4 not present\n");
        return;
    }

    uint64 *pdp = (uint64 *)P2V(pml4_entry & AMD64_PTE_ADDR_MASK);
    uint64 pdp_entry = pdp[PDP_IDX(virt)];
    printf("[mmu]   PDP[%d]=0x%lx\n", PDP_IDX(virt), pdp_entry);
    if (!(pdp_entry & AMD64_PTE_PRESENT)) {
        printf("[mmu]   STOP: PDP not present\n");
        return;
    }

    uint64 *pd = (uint64 *)P2V(pdp_entry & AMD64_PTE_ADDR_MASK);
    uint64 pd_entry = pd[PD_IDX(virt)];
    printf("[mmu]   PD[%d]=0x%lx\n", PD_IDX(virt), pd_entry);
    if (!(pd_entry & AMD64_PTE_PRESENT)) {
        printf("[mmu]   STOP: PD not present\n");
        return;
    }
    if (pd_entry & AMD64_PTE_HUGE) {
        printf("[mmu]   2MB huge page\n");
        return;
    }

    uint64 *pt = (uint64 *)P2V(pd_entry & AMD64_PTE_ADDR_MASK);
    uint64 pt_entry = pt[PT_IDX(virt)];
    printf("[mmu]   PT[%d]=0x%lx\n", PT_IDX(virt), pt_entry);
    if (!(pt_entry & AMD64_PTE_PRESENT)) {
        printf("[mmu]   STOP: PT not present\n");
        return;
    }
    printf("[mmu]   mapped to phys=0x%lx\n", pt_entry & AMD64_PTE_ADDR_MASK);
}

static uint64 mmu_flags_to_pte(uint64 flags, bool *is_wc_out, bool *user_out) {
    uint64 pte_flags = AMD64_PTE_PRESENT;
    if (flags & MMU_FLAG_WRITE) pte_flags |= AMD64_PTE_WRITE;
    if (flags & MMU_FLAG_USER)  pte_flags |= AMD64_PTE_USER;
    if (flags & MMU_FLAG_NOCACHE) pte_flags |= (AMD64_PTE_PCD | AMD64_PTE_PWT);
    if (!(flags & MMU_FLAG_EXEC)) pte_flags |= AMD64_PTE_NX;

    *is_wc_out = (flags & MMU_FLAG_WC) != 0;
    *user_out = (flags & MMU_FLAG_USER) != 0;
    return pte_flags;
}

static bool mmu_map_4k_in_pd(uint64 *pd, uintptr cur_virt, uintptr cur_phys,
                             uint64 pte_flags, bool is_wc, bool user) {
    //if the PD entry is already a HUGE page we must split/overwrite it to map a 4KB page
    if (pd[PD_IDX(cur_virt)] & AMD64_PTE_HUGE) {
        uint64 old_entry = pd[PD_IDX(cur_virt)];
        uintptr base_phys = old_entry & AMD64_PTE_ADDR_MASK;
        uint64 split_flags = old_entry & ~AMD64_PTE_ADDR_MASK & ~AMD64_PTE_HUGE;

        void *pt_phys = pmm_alloc(1);
        if (!pt_phys) {
            printf("[mmu] ERR: failed to allocate PT for split\n");
            return false;
        }
        uint64 *pt_virt = (uint64 *)P2V(pt_phys);
        for (int j = 0; j < 512; j++) {
            pt_virt[j] = (base_phys + ((uintptr)j * 4096)) | split_flags;
        }
        pd[PD_IDX(cur_virt)] = (uintptr)pt_phys | AMD64_PTE_PRESENT | AMD64_PTE_WRITE | (user ? AMD64_PTE_USER : 0);
    }

    uint64 *pt = get_next_level(pd, PD_IDX(cur_virt), true, user);
    if (!pt) {
        printf("[mmu] ERR: failed to allocate PT for virt 0x%lx\n", cur_virt);
        return false;
    }

    uint64 leaf_flags = pte_flags;
    if (is_wc) {
        leaf_flags |= AMD64_PTE_PAT;
        leaf_flags &= ~(AMD64_PTE_PCD | AMD64_PTE_PWT);
    }
    pt[PT_IDX(cur_virt)] = (cur_phys & AMD64_PTE_ADDR_MASK) | leaf_flags;
    return true;
}

void mmu_map_range(pagemap_t *map, uintptr virt, uintptr phys, size pages, uint64 flags) {
    if (!map || pages == 0) return;
    uint64 *pml4 = (uint64 *)P2V(map->top_level);
    bool is_wc = false;
    bool user = false;
    uint64 pte_flags = mmu_flags_to_pte(flags, &is_wc, &user);
    if (!user && virt >= 0xFFFF800000000000ULL) {
        pte_flags |= AMD64_PTE_GLOBAL;
    }
    bool flush_tlb = mmu_is_current_pagemap(map) || map == mmu_get_kernel_pagemap();

    uint32 cached_pml4 = ~0U;
    uint32 cached_pdp_idx = ~0U;
    uint64 *pdp = NULL;
    uint64 *pd = NULL;

    size i = 0;
    while (i < pages) {
        uintptr cur_virt = virt + (i * PAGE_SIZE);
        uintptr cur_phys = phys + (i * PAGE_SIZE);
        uint32 pml4_i = PML4_IDX(cur_virt);
        uint32 pdp_i = PDP_IDX(cur_virt);

        if (pml4_i != cached_pml4) {
            pdp = get_next_level(pml4, pml4_i, true, user);
            if (!pdp) {
                printf("[mmu] ERR: failed to traverse PML4 index %d for 0x%lx\n", pml4_i, cur_virt);
                return;
            }
            cached_pml4 = pml4_i;
            cached_pdp_idx = ~0U;
        }

        if (pdp_i != cached_pdp_idx) {
            pd = get_next_level(pdp, pdp_i, true, user);
            if (!pd) {
                printf("[mmu] ERR: failed to traverse PDP index %d for 0x%lx\n", pdp_i, cur_virt);
                return;
            }
            cached_pdp_idx = pdp_i;
        }

        //try to map a 2MB huge page
        if (pages - i >= 512 && (cur_virt % 0x200000 == 0) && (cur_phys % 0x200000 == 0)) {
            uint64 old_pd_entry = pd[PD_IDX(cur_virt)];
            if ((old_pd_entry & AMD64_PTE_PRESENT) && !(old_pd_entry & AMD64_PTE_HUGE)) {
                pmm_free((void *)(old_pd_entry & AMD64_PTE_ADDR_MASK), 1);
            }

            uint64 huge_flags = pte_flags | AMD64_PTE_HUGE;
            if (is_wc) {
                huge_flags |= (1ULL << 12);
                huge_flags &= ~(AMD64_PTE_PCD | AMD64_PTE_PWT);
            }

            pd[PD_IDX(cur_virt)] = (cur_phys & AMD64_PTE_ADDR_MASK) | huge_flags;
            i += 512;
            continue;
        }

        if (!mmu_map_4k_in_pd(pd, cur_virt, cur_phys, pte_flags, is_wc, user)) {
            return;
        }
        i++;
    }

    if (flush_tlb) {
        tlb_flush_range_local(virt, pages);
    }

#ifdef MMU_DEBUG_VERIFY_MAPS
    for (size v = 0; v < pages; v++) {
        uintptr check_virt = virt + (v * PAGE_SIZE);
        uintptr resolved = mmu_virt_to_phys(map, check_virt);
        if (resolved == (uintptr)-1) {
            printf("[mmu] VERIFY FAIL: page %zu at 0x%lx not mapped!\n", v, check_virt);
        }
    }
#endif
}

void mmu_map_pages(pagemap_t *map, uintptr virt, void *const *phys_pages, size pages, uint64 flags) {
    if (!map || !phys_pages || pages == 0) return;

    uint64 *pml4 = (uint64 *)P2V(map->top_level);
    bool is_wc = false;
    bool user = false;
    uint64 pte_flags = mmu_flags_to_pte(flags, &is_wc, &user);
    if (!user && virt >= 0xFFFF800000000000ULL) {
        pte_flags |= AMD64_PTE_GLOBAL;
    }
    bool flush_tlb = mmu_is_current_pagemap(map) || map == mmu_get_kernel_pagemap();

    uint64 leaf_flags = pte_flags;
    if (is_wc) {
        leaf_flags |= AMD64_PTE_PAT;
        leaf_flags &= ~(AMD64_PTE_PCD | AMD64_PTE_PWT);
    }

    uint32 cached_pml4 = ~0U;
    uint32 cached_pdp_idx = ~0U;
    uint32 cached_pd_idx = ~0U;
    uint64 *pdp = NULL;
    uint64 *pd = NULL;
    uint64 *pt = NULL;

    for (size i = 0; i < pages; i++) {
        uintptr cur_virt = virt + (i * PAGE_SIZE);
        uintptr cur_phys = (uintptr)phys_pages[i];
        uint32 pml4_i = PML4_IDX(cur_virt);
        uint32 pdp_i = PDP_IDX(cur_virt);
        uint32 pd_i = PD_IDX(cur_virt);

        if (pml4_i != cached_pml4) {
            pdp = get_next_level(pml4, pml4_i, true, user);
            if (!pdp) return;
            cached_pml4 = pml4_i;
            cached_pdp_idx = ~0U;
            cached_pd_idx = ~0U;
        }
        if (pdp_i != cached_pdp_idx) {
            pd = get_next_level(pdp, pdp_i, true, user);
            if (!pd) return;
            cached_pdp_idx = pdp_i;
            cached_pd_idx = ~0U;
        }
        if (pd_i != cached_pd_idx) {
            if (pd[pd_i] & AMD64_PTE_HUGE) {
                if (!mmu_map_4k_in_pd(pd, cur_virt, cur_phys, pte_flags, is_wc, user)) return;
                pt = get_next_level(pd, pd_i, false, user);
                cached_pd_idx = pd_i;
                continue;
            }
            pt = get_next_level(pd, pd_i, true, user);
            if (!pt) return;
            cached_pd_idx = pd_i;
        }
        pt[PT_IDX(cur_virt)] = (cur_phys & AMD64_PTE_ADDR_MASK) | leaf_flags;
    }

    if (flush_tlb) {
        tlb_flush_range_local(virt, pages);
    }
}

void mmu_unmap_range(pagemap_t *map, uintptr virt, size pages) {
    if (!map || pages == 0) return;
    uint64 *pml4 = (uint64 *)P2V(map->top_level);
    bool flush_tlb = mmu_is_current_pagemap(map) || map == mmu_get_kernel_pagemap();

    uint32 cached_pml4 = ~0U;
    uint32 cached_pdp_idx = ~0U;
    uint32 cached_pd_idx = ~0U;
    uint64 *pdp = NULL;
    uint64 *pd = NULL;
    uint64 *pt = NULL;

    for (size i = 0; i < pages; ) {
        uintptr cur_virt = virt + (i * PAGE_SIZE);
        uint32 pml4_i = PML4_IDX(cur_virt);
        uint32 pdp_i = PDP_IDX(cur_virt);
        uint32 pd_i = PD_IDX(cur_virt);

        if (pml4_i != cached_pml4) {
            pdp = get_next_level(pml4, pml4_i, false, false);
            cached_pml4 = pml4_i;
            cached_pdp_idx = ~0U;
            cached_pd_idx = ~0U;
        }
        if (!pdp) { i++; continue; }

        if (pdp_i != cached_pdp_idx) {
            pd = get_next_level(pdp, pdp_i, false, false);
            cached_pdp_idx = pdp_i;
            cached_pd_idx = ~0U;
        }
        if (!pd) { i++; continue; }

        uint64 pd_entry = pd[pd_i];
        if (pd_entry & AMD64_PTE_HUGE) {
            cached_pd_idx = ~0U;
            //only fast-path when unmapping a full 2MiB-aligned huge page
            if ((cur_virt & 0x1FFFFF) == 0 && i + 512 <= pages) {
                pd[pd_i] = 0;
                i += 512;
            } else {
                //partial huge page unmap: split into 4K pages first
                uintptr base_phys = pd_entry & AMD64_PTE_ADDR_MASK;
                uint64 flags = pd_entry & ~AMD64_PTE_ADDR_MASK & ~AMD64_PTE_HUGE;
                void *pt_phys = pmm_alloc(1);
                if (!pt_phys) { i++; continue; }
                uint64 *pt_virt = (uint64 *)P2V(pt_phys);
                for (int j = 0; j < 512; j++) {
                    pt_virt[j] = (base_phys + (j * 4096)) | flags;
                }
                pd[pd_i] = (uintptr)pt_phys | AMD64_PTE_PRESENT | AMD64_PTE_WRITE
                         | (pd_entry & AMD64_PTE_USER);
                //now unmap the single page via the new page table
                pt_virt[PT_IDX(cur_virt)] = 0;
                pt = pt_virt;
                cached_pd_idx = pd_i;
                i++;
            }
        } else {
            if (pd_i != cached_pd_idx) {
                pt = get_next_level(pd, pd_i, false, false);
                cached_pd_idx = pd_i;
            }
            if (pt) {
                pt[PT_IDX(cur_virt)] = 0;
            }
            i++;
        }
    }

    if (flush_tlb) {
        tlb_flush_range_local(virt, pages);
        //cross-CPU shootdown is done by the caller outside kheap_lock
    }
}

uintptr mmu_virt_to_phys(pagemap_t *map, uintptr virt) {
    uint64 *pml4 = (uint64 *)P2V(map->top_level);

    uint64 *pdp = get_next_level(pml4, PML4_IDX(virt), false, false);
    if (!pdp) return (uintptr)-1;

    uint64 *pd = get_next_level(pdp, PDP_IDX(virt), false, false);
    if (!pd) {
        //check if the PD itself has a huge page entry (get_next_level returns NULL for huge)
        uint64 entry = pdp[PDP_IDX(virt)];
        if ((entry & AMD64_PTE_PRESENT) && (entry & AMD64_PTE_HUGE)) {
            return (entry & AMD64_PTE_ADDR_MASK) + (virt & 0x3FFFFFFF);
        }
        return (uintptr)-1;
    }

    uint64 pd_entry = pd[PD_IDX(virt)];
    if ((pd_entry & AMD64_PTE_PRESENT) && (pd_entry & AMD64_PTE_HUGE)) {
        return (pd_entry & AMD64_PTE_ADDR_MASK) + (virt & 0x1FFFFF);
    }

    uint64 *pt = get_next_level(pd, PD_IDX(virt), false, false);
    if (!pt) return (uintptr)-1;

    uint64 pt_entry = pt[PT_IDX(virt)];
    if (!(pt_entry & AMD64_PTE_PRESENT)) return (uintptr)-1;

    return (pt_entry & AMD64_PTE_ADDR_MASK) + (virt & 0xFFF);
}

void mmu_switch(pagemap_t *map) {
    if (!map) return;

    percpu_t *cpu = percpu_get();
    if (cpu && cpu->cpu_index < MAX_CPUS) {
        pagemap_t *old = (pagemap_t *)cpu->active_pagemap;
        if (old == map && mmu_read_cr3() == map->top_level) {
            return;
        }
        uint64 bit = 1ULL << cpu->cpu_index;
        if (old && old != map) {
            __atomic_fetch_and(&old->active_cpus, ~bit, __ATOMIC_ACQ_REL);
        }
        __atomic_fetch_or(&map->active_cpus, bit, __ATOMIC_ACQ_REL);
        cpu->active_pagemap = map;
    }

    if (mmu_read_cr3() != map->top_level) {
        __asm__ volatile ("mov %0, %%cr3" :: "r"(map->top_level) : "memory");
    }
}

uintptr mmu_kvtop(void *virt) {
    uintptr vaddr = (uintptr)virt;
    if (vaddr >= HHDM_OFFSET && vaddr < KHEAP_VIRT_START) {
        return vaddr - HHDM_OFFSET;
    }
    return mmu_virt_to_phys(mmu_get_kernel_pagemap(), vaddr);
}

pagemap_t *mmu_pagemap_create(void) {
    pagemap_t *map = (pagemap_t *)kzalloc(sizeof(pagemap_t));
    if (!map) return NULL;

    //allocate PML4
    void *pml4_phys = pmm_alloc(1);
    if (!pml4_phys) {
        kfree(map);
        return NULL;
    }

    uint64 *pml4 = (uint64 *)P2V(pml4_phys);
    memset(pml4, 0, PAGE_SIZE);

    //copy kernel upper-half entries (indices 256-511) from kernel pagemap
    pagemap_t *kernel_map = mmu_get_kernel_pagemap();
    uint64 *kernel_pml4 = (uint64 *)P2V(kernel_map->top_level);

    for (int i = 256; i < 512; i++) {
        pml4[i] = kernel_pml4[i];
    }

    map->top_level = (uintptr)pml4_phys;
    map->active_cpus = 0;
    return map;
}

static void free_page_table_level(uint64 *table, int level) {
    if (level < 1) return;

    for (int i = 0; i < 512; i++) {
        uint64 entry = table[i];
        if (!(entry & AMD64_PTE_PRESENT)) continue;
        if (entry & AMD64_PTE_HUGE) continue;

        // If we are at level > 1, the entry points to the next page table level
        if (level > 1) {
            uint64 *next = (uint64 *)P2V(entry & AMD64_PTE_ADDR_MASK);
            free_page_table_level(next, level - 1);

            // After returning from child, it's safe to free the CHILD table page
            pmm_free((void *)(entry & AMD64_PTE_ADDR_MASK), 1);
        }
        // If level == 1, the entry points to a DATA page.
        // We do NOT free data pages here; that is the responsibility of the VMA system.
    }
}

void mmu_pagemap_destroy(pagemap_t *map) {
    if (!map || !map->top_level) return;

    uint64 *pml4 = (uint64 *)P2V(map->top_level);

    //only free user-space entries (lower half indices 0-255)
    //don't touch kernel entries (256-511)
    for (int i = 0; i < 256; i++) {
        uint64 entry = pml4[i];
        if (!(entry & AMD64_PTE_PRESENT)) continue;

        uint64 *pdp = (uint64 *)P2V(entry & AMD64_PTE_ADDR_MASK);
        free_page_table_level(pdp, 3);  //PDP is level 3
        pmm_free((void *)(entry & AMD64_PTE_ADDR_MASK), 1);
    }

    //free PML4 itself
    pmm_free((void *)map->top_level, 1);

    //free pagemap structure
    kfree(map);
}
