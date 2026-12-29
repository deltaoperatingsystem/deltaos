#include <drivers/usb/xhci.h>
#include <drivers/usb/usb.h>
#include <drivers/hid.h>
#include <drivers/pci.h>
#include <drivers/init.h>
#include <fs/fs.h>
#include <fs/tmpfs.h>
#include <obj/handle.h>
#include <mm/kheap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/mm.h>
#include <arch/mmu.h>
#include <arch/cpu.h>
#include <arch/timer.h>
#include <arch/irq.h>
#include <lib/io.h>
#include <errno.h>
#include <lib/time.h>
#include <lib/string.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <proc/thread.h>
#include <proc/wait.h>

//up to 4 xHCI controllers
#define XHCI_MAX_CTRLS 4
static xhci_ctrl_t *g_ctrls[XHCI_MAX_CTRLS];
static uint32       g_ctrl_count = 0;
//track which BAR0 physical addresses are already initialised (dedup guard)
static uint64       g_ctrl_bar[XHCI_MAX_CTRLS];
static spinlock_irq_t g_ctrl_lock = SPINLOCK_IRQ_INIT;
static bool g_xhci_boot_started = false;

//ntel PCH xHC/EHCI mux registers,
//panther/ lynx /wildcat point can leave ports routed to EHCI until the kernel
//explicitly enables superspeed terminations and switches USB2 wires to xHCI
#define INTEL_XUSB2PR       0xD0
#define INTEL_XUSB2PRM      0xD4
#define INTEL_USB3_PSSEN    0xD8
#define INTEL_USB3PRM       0xDC

//forward declarations
static void xhci_drain_events(xhci_ctrl_t *c);
static void xhci_ack_events(xhci_ctrl_t *c);
static void xhci_process_events(xhci_ctrl_t *c);
static void xhci_process_disconnects(xhci_ctrl_t *c);
static uint32 xhci_poll_pending_hid(xhci_ctrl_t *c);
static void xhci_recover_hid_endpoints(xhci_ctrl_t *c);
static void xhci_queue_intr(xhci_ctrl_t *c, xhci_device_t *dev, uint8 hid_idx);
static int xhci_claim_bios_ownership(xhci_ctrl_t *c, uint32 hccparams1);
static void xhci_decode_supported_protocols(xhci_ctrl_t *c, uint32 hccparams1);
static void xhci_intel_route_ports_to_xhci(xhci_ctrl_t *c);
static void xhci_scan_controllers(void);
static void xhci_boot_worker(void *arg);
static void xhci_event_poll_worker(void *arg);

static void *xhci_dma_alloc(xhci_ctrl_t *c, uint32 pages) {
    if (c && c->dma32_only) {
        return pmm_alloc_zone(pages, 0x100000000ULL);
    }
    return pmm_alloc(pages);
}

//register accessors
static inline uint8 cap_read8(xhci_ctrl_t *c, uint32 off) {
    return *(volatile uint8 *)((uint8 *)c->cap_base + off);
}
static inline uint32 cap_read32(xhci_ctrl_t *c, uint32 off) {
    return *(volatile uint32 *)((uint8 *)c->cap_base + off);
}
static inline void cap_write32(xhci_ctrl_t *c, uint32 off, uint32 val) {
    *(volatile uint32 *)((uint8 *)c->cap_base + off) = val;
}

static inline uint32 op_read32(xhci_ctrl_t *c, uint32 off) {
    return *(volatile uint32 *)((uint8 *)c->op_base + off);
}
static inline void op_write32(xhci_ctrl_t *c, uint32 off, uint32 val) {
    *(volatile uint32 *)((uint8 *)c->op_base + off) = val;
}
static inline uint64 op_read64(xhci_ctrl_t *c, uint32 off) {
    uint32 lo = *(volatile uint32 *)((uint8 *)c->op_base + off);
    uint32 hi = *(volatile uint32 *)((uint8 *)c->op_base + off + 4);
    return ((uint64)hi << 32) | lo;
}
static inline void op_write64(xhci_ctrl_t *c, uint32 off, uint64 val) {
    *(volatile uint32 *)((uint8 *)c->op_base + off)     = (uint32)(val & 0xFFFFFFFF);
    *(volatile uint32 *)((uint8 *)c->op_base + off + 4) = (uint32)(val >> 32);
}

static inline uint32 rt_read32(xhci_ctrl_t *c, uint32 off) {
    return *(volatile uint32 *)((uint8 *)c->rt_base + off);
}
static inline void rt_write32(xhci_ctrl_t *c, uint32 off, uint32 val) {
    *(volatile uint32 *)((uint8 *)c->rt_base + off) = val;
}
static inline void rt_write64(xhci_ctrl_t *c, uint32 off, uint64 val) {
    *(volatile uint32 *)((uint8 *)c->rt_base + off)     = (uint32)(val & 0xFFFFFFFF);
    *(volatile uint32 *)((uint8 *)c->rt_base + off + 4) = (uint32)(val >> 32);
}

static inline void db_write(xhci_ctrl_t *c, uint8 slot, uint8 target) {
    c->db_base[slot] = (uint32)target;
}

//ensure TRBs/context writes are globally visible before ringing MMIO doorbells
static inline void db_ring(xhci_ctrl_t *c, uint8 slot, uint8 target) {
    arch_wmb();
    db_write(c, slot, target);
}

//strip RW1CS (PED), reset triggers (PR/WPR), and W1C bits before PORTSC RMW
static inline uint32 xhci_portsc_neutral(uint32 portsc) {
    return portsc & ~(PORTSC_PED | PORTSC_PR | PORTSC_WPR | PORTSC_W1C_MASK);
}

//context field accessors (handles 32 vs 64 byte context entries)

//get a pointer to a context block within a raw context page
//in_ctx layout: [ICC][slot][EP0..EP30], each block = ctx_size bytes
//out_ctx layout: [slot][EP0..EP30]
static inline uint32 *ctx_block(void *base, uint8 ctx_size, uint32 block_idx) {
    return (uint32 *)((uint8 *)base + (uint32)ctx_size * block_idx);
}

//write a dword at a specific dword-offset within a context block
static inline void ctx_wr(uint32 *blk, uint32 dw_off, uint32 val) {
    blk[dw_off] = val;
}
static inline uint32 ctx_rd(uint32 *blk, uint32 dw_off) {
    return blk[dw_off];
}

//ring management

//allocate a single-segment TRB ring of 'size' entries
//the last entry is always a link TRB with TC=1 (toggle cycle)
static void ring_reinit(xhci_ring_t *ring) {
    if (!ring || !ring->trbs || ring->size < 2) return;

    uint32 bytes = ring->alloc_trbs * (uint32)sizeof(xhci_trb_t);
    memset(ring->trbs, 0, bytes);

    ring->enq = 0;
    ring->deq = 0;
    ring->pcs = 1;

    xhci_trb_t *link = &ring->trbs[ring->size - 1];
    link->param   = (uint64)ring->phys;
    link->status  = 0;
    link->control = ((uint32)TRB_TYPE_LINK << TRB_TYPE_SHIFT) | TRB_TC | TRB_C;
    if (ring->chain_links) {
        link->control |= TRB_CH;
    }
}

static int ring_alloc(xhci_ctrl_t *c, xhci_ring_t *ring, uint32 size, bool chain_links) {
    bool overfetch_guard = xhci_has_quirk(c, XHCI_QUIRK_TRB_OVERFETCH);
    uint32 alloc_trbs = size + (overfetch_guard ? 1 : 0);
    uint32 bytes = alloc_trbs * (uint32)sizeof(xhci_trb_t);
    uint32 pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    void *phys = xhci_dma_alloc(c, pages);
    if (!phys) return -1;

    ring->trbs = (xhci_trb_t *)P2V(phys);
    ring->phys = (uintptr)phys;
    ring->size = size;
    ring->alloc_trbs = alloc_trbs;
    ring->pages = pages;
    ring->chain_links = chain_links;
    ring->overfetch_guard = overfetch_guard;
    ring_reinit(ring);

    return 0;
}

static void ring_free(xhci_ring_t *ring) {
    if (!ring) return;
    if (ring->trbs && ring->pages) {
        pmm_free((void *)ring->phys, ring->pages);
    }
    memset(ring, 0, sizeof(*ring));
}

static void xhci_free_controller_resources(xhci_ctrl_t *c) {
    if (!c) return;

    ring_free(&c->cmd_ring);

    if (c->scratchpad_pages) {
        for (uint16 i = 0; i < c->scratchpad_count; i++) {
            if (c->scratchpad_pages[i]) {
                pmm_free((void *)c->scratchpad_pages[i], 1);
            }
        }
        kfree(c->scratchpad_pages);
        c->scratchpad_pages = NULL;
    }

    if (c->scratchpad_array && c->scratchpad_array_phys) {
        uint32 sp_array_bytes = (uint32)c->scratchpad_count * (uint32)sizeof(uint64);
        uint32 sp_array_pages = (sp_array_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        if (sp_array_pages == 0) sp_array_pages = 1;
        pmm_free((void *)c->scratchpad_array_phys, sp_array_pages);
        c->scratchpad_array = NULL;
        c->scratchpad_array_phys = 0;
    }

    if (c->dcbaa && c->dcbaa_phys) {
        pmm_free((void *)c->dcbaa_phys, 1);
        c->dcbaa = NULL;
        c->dcbaa_phys = 0;
    }

    if (c->evt_ring && c->evt_ring_phys) {
        uint32 evt_bytes = XHCI_EVT_RING_SIZE * (uint32)sizeof(xhci_trb_t);
        uint32 evt_pages = (evt_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        pmm_free((void *)c->evt_ring_phys, evt_pages);
        c->evt_ring = NULL;
        c->evt_ring_phys = 0;
    }

    if (c->erst && c->erst_phys) {
        pmm_free((void *)c->erst_phys, 1);
        c->erst = NULL;
        c->erst_phys = 0;
    }
}

static bool xhci_stop_controller(xhci_ctrl_t *c) {
    if (!c) return true;

    //stop software polling first so no kernel thread keeps touching rings
    //while the controller is being halted for cleanup
    c->event_polling = false;

    //mask the interrupter before clearing RUN so hardware stops signalling
    //against event-ring storage that the caller may be about to free
    uint32 iman = rt_read32(c, XHCI_RT_IMAN(0));
    rt_write32(c, XHCI_RT_IMAN(0), iman & ~IMAN_IE);

    //clear RUN/INTE/HSEE and wait for HCH so DMA should be quiesced before
    //the allocator gets any controller-owned pages back
    uint32 cmd = op_read32(c, XHCI_OP_USBCMD);
    op_write32(c, XHCI_OP_USBCMD, cmd & ~(USBCMD_RUN | USBCMD_INTE | USBCMD_HSEE));
    for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
        if (op_read32(c, XHCI_OP_USBSTS) & USBSTS_HCH) return true;
        sleep(1);
    }

    return (op_read32(c, XHCI_OP_USBSTS) & USBSTS_HCH) != 0;
}

static void xhci_zero_64b_regs_quirk(xhci_ctrl_t *c, uint32 max_intrs) {
    if (!xhci_has_quirk(c, XHCI_QUIRK_ZERO_64B_REGS)) return;

    printf("[xhci] quirk: zeroing 64-bit base registers before reset\n");

    uint32 cmd = op_read32(c, XHCI_OP_USBCMD);
    op_write32(c, XHCI_OP_USBCMD, cmd & ~USBCMD_HSEE);

    uint32 sts = op_read32(c, XHCI_OP_USBSTS);
    op_write32(c, XHCI_OP_USBSTS, sts | USBSTS_HSE);

    if ((op_read64(c, XHCI_OP_DCBAAP) >> 32) != 0) {
        op_write64(c, XHCI_OP_DCBAAP, 0);
    }
    if ((op_read64(c, XHCI_OP_CRCR) >> 32) != 0) {
        op_write64(c, XHCI_OP_CRCR, 0);
    }

    for (uint32 i = 0; i < max_intrs; i++) {
        uint64 erstba = rt_read32(c, XHCI_RT_ERSTBA(i));
        erstba |= (uint64)rt_read32(c, XHCI_RT_ERSTBA(i) + 4) << 32;
        if ((erstba >> 32) != 0) {
            rt_write64(c, XHCI_RT_ERSTBA(i), 0);
        }

        uint64 erdp = rt_read32(c, XHCI_RT_ERDP(i));
        erdp |= (uint64)rt_read32(c, XHCI_RT_ERDP(i) + 4) << 32;
        if ((erdp >> 32) != 0) {
            rt_write64(c, XHCI_RT_ERDP(i), 0);
        }
    }
}

static void xhci_apply_stability_quirks(xhci_ctrl_t *c) {
    if (!c || !c->pci) return;

    uint64 lpm_sensitive =
        XHCI_QUIRK_RESET_ON_RESUME |
        XHCI_QUIRK_U2_DISABLE_WAKE |
        XHCI_QUIRK_RESET_PLL_ON_DISCONNECT |
        XHCI_QUIRK_LPM_SUPPORT |
        XHCI_QUIRK_ETRON_HOST |
        XHCI_QUIRK_SLOW_SUSPEND |
        XHCI_QUIRK_AMD_PLL_FIX |
        XHCI_QUIRK_SUSPEND_DELAY |
        XHCI_QUIRK_SNPS_BROKEN_SUSPEND;

    if (c->quirks & lpm_sensitive) {
        printf("[xhci] quirk: disabling PCIe link power management for controller stability\n");
        pci_disable_link_power_management(c->pci);
    }

    uint64 pm_placeholders =
        XHCI_QUIRK_RESET_ON_RESUME |
        XHCI_QUIRK_DEFAULT_PM_RUNTIME_ALLOW |
        XHCI_QUIRK_U2_DISABLE_WAKE |
        XHCI_QUIRK_SLOW_SUSPEND |
        XHCI_QUIRK_SUSPEND_DELAY |
        XHCI_QUIRK_SNPS_BROKEN_SUSPEND;

    if (c->quirks & pm_placeholders) {
        printf("[xhci] note: suspend/runtime-PM quirks recorded; full PM hooks not implemented yet\n");
    }
}

//enqueue one TRB onto a producer ring (command or transfer rin
//returns the physical address of the enqueued TRB (used to match completions)
static uintptr ring_enqueue(xhci_ring_t *ring,
                             uint64 param, uint32 status, uint32 flags) {
    //stamp cycle bit
    uint32 control = (flags & ~TRB_C) | (ring->pcs ? TRB_C : 0);

    xhci_trb_t *trb = &ring->trbs[ring->enq];
    trb->param   = param;
    trb->status  = status;
    trb->control = control;

    uintptr phys = ring->phys + ring->enq * sizeof(xhci_trb_t);

    ring->enq++;

    //if we've hit the link TRB, update its cycle bit, toggle PCS, wrap
    if (ring->enq == ring->size - 1) {
        xhci_trb_t *link = &ring->trbs[ring->size - 1];
        //link TRB cycle bit must equal current PCS so HC follows it
        if (ring->pcs) link->control |= TRB_C;
        else           link->control &= ~TRB_C;
        ring->pcs ^= 1;
        ring->enq = 0;
    }

    return phys;
}

//advance the event ring dequeue pointer by one and toggle CCS on wrap
static void evt_advance(xhci_ctrl_t *c) {
    c->evt_deq++;
    if (c->evt_deq == XHCI_EVT_RING_SIZE) {
        c->evt_deq = 0;
        c->evt_ccs ^= 1;
    }
}

//tell the controller where we have consumed up to in the event rin.
static void evt_update_erdp(xhci_ctrl_t *c) {
    uint64 erdp = c->evt_ring_phys + c->evt_deq * sizeof(xhci_trb_t);
    erdp |= ERDP_EHB;   //write 1 to clear the EHB / pending flag
    rt_write64(c, XHCI_RT_ERDP(0), erdp);
}


//MSI-X setup
static int xhci_enable_msix(xhci_ctrl_t *c) {
    pci_device_t *pci = c->pci;

    //status register bit 4 = capabilities list present
    if (!(pci->status & (1 << 4))) return -1;

    //walk the PCI capability list looking for MSI-X (cap ID 0x11)
    uint8 ptr = pci_config_read(pci->bus, pci->dev, pci->func, 0x34, 1);
    for (uint32 i = 0; ptr && i < 64; i++) {
        uint8 id = pci_config_read(pci->bus, pci->dev, pci->func, ptr, 1);
        if (id == PCI_CAP_MSIX) {
            c->msix_cap = ptr;
            break;
        }
        ptr = pci_config_read(pci->bus, pci->dev, pci->func, ptr + 1, 1);
    }
    if (!c->msix_cap) return -1;

    //MSI-X table: cap+4 -> [BIR:2:0] = BAR index, [31:3] = table offset
    uint32 tbl_info = pci_config_read(pci->bus, pci->dev, pci->func, c->msix_cap + 4, 4);
    uint8  bir      = tbl_info & 0x7;
    uint32 offset   = tbl_info & ~0x7U;
    if (bir >= 6 || pci->bar[bir].addr == 0) return -1;

    uint64 tbl_phys  = pci->bar[bir].addr + offset;
    uint64 map_phys  = tbl_phys & ~((uint64)PAGE_SIZE - 1ULL);
    uint32 map_pages = (uint32)(((tbl_phys + sizeof(xhci_msix_entry_t) - map_phys) +
                                 PAGE_SIZE - 1ULL) / PAGE_SIZE);
    if (map_pages == 0) map_pages = 1;
    vmm_kernel_map((uintptr)P2V(map_phys), map_phys, map_pages,
                   MMU_FLAG_WRITE | MMU_FLAG_NOCACHE);
    c->msix_table = (xhci_msix_entry_t *)P2V(tbl_phys);

    //compose MSI message
    irq_msi_msg_t msg;
    if (irq_compose_msi(XHCI_MSI_VECTOR, &msg) < 0) return -1;

    c->msix_table[0].msg_addr_lo = msg.addr_lo;
    c->msix_table[0].msg_addr_hi = msg.addr_hi;
    c->msix_table[0].msg_data    = msg.data;
    c->msix_table[0].vector_ctrl = 0; //unmask vector 0
    arch_wmb();

    //enable MSI-X (bit 15) and clear Function Mask (bit 14)
    uint16 msgctl = (uint16)pci_config_read(pci->bus, pci->dev, pci->func, c->msix_cap + 2, 2);
    msgctl = (uint16)((msgctl | (1U << 15)) & ~(1U << 14));
    pci_config_write(pci->bus, pci->dev, pci->func, c->msix_cap + 2, 2, msgctl);

    printf("[xhci] MSI-X enabled (vector 0x%02X)\n", XHCI_MSI_VECTOR);
    return 0;
}

static int xhci_enable_msi(xhci_ctrl_t *c) {
    pci_device_t *pci = c->pci;
    if (!(pci->status & (1 << 4))) return -1;

    uint8 ptr = pci_config_read(pci->bus, pci->dev, pci->func, 0x34, 1);
    uint8 msi_cap = 0;
    for (uint32 i = 0; ptr && i < 64; i++) {
        uint8 id = pci_config_read(pci->bus, pci->dev, pci->func, ptr, 1);
        if (id == 0x05) { //PCI_CAP_MSI
            msi_cap = ptr;
            break;
        }
        ptr = pci_config_read(pci->bus, pci->dev, pci->func, ptr + 1, 1);
    }
    if (!msi_cap) return -1;

    irq_msi_msg_t msg;
    if (irq_compose_msi(XHCI_MSI_VECTOR, &msg) < 0) return -1;

    uint16 msgctl   = (uint16)pci_config_read(pci->bus, pci->dev, pci->func, msi_cap + 2, 2);
    bool   is_64bit = (msgctl & (1U << 7)) != 0;
    bool   has_pvm  = (msgctl & (1U << 8)) != 0;

    pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 4, 4, msg.addr_lo);
    if (is_64bit) {
        pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 8, 4, msg.addr_hi);
        pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 12, 2, msg.data);
        if (has_pvm) {
            pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 16, 4, 0);
        }
    } else {
        pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 8, 2, msg.data);
        if (has_pvm) {
            pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 12, 4, 0);
        }
    }

    //program single vector (MME [6:4] = 0) and enable MSI (bit 0)
    msgctl = (uint16)((msgctl & ~(0x7U << 4)) | 1U);
    pci_config_write(pci->bus, pci->dev, pci->func, msi_cap + 2, 2, msgctl);

    printf("[xhci] MSI enabled (vector 0x%02X)\n", XHCI_MSI_VECTOR);
    return 0;
}

static int xhci_enable_interrupts(xhci_ctrl_t *c) {
    if (xhci_enable_msix(c) == 0) return 0;
    if (xhci_has_quirk(c, XHCI_QUIRK_BROKEN_MSI)) {
        printf("[xhci] quirk: skipping MSI fallback on broken-MSI controller\n");
        return -1;
    }
    if (xhci_enable_msi(c) == 0) return 0;
    return -1;
}

static uint32 xhci_find_ext_cap(xhci_ctrl_t *c, uint32 hccparams1, uint8 cap_id) {
    uint32 off = HCCPARAMS1_XECP(hccparams1) << 2;

    for (uint32 i = 0; off && i < 64; i++) {
        uint32 hdr = cap_read32(c, off);
        if ((hdr & 0xFF) == cap_id) return off;
        off = ((hdr >> 8) & 0xFFFF) << 2;
    }

    return 0;
}

static int xhci_claim_bios_ownership(xhci_ctrl_t *c, uint32 hccparams1) {
    uint32 off = xhci_find_ext_cap(c, hccparams1, XHCI_EXT_CAPS_LEGACY);
    if (!off) return 0;

    uint32 leg0 = cap_read32(c, off + XHCI_LEGACY_SUPPORT_OFFSET);
    uint32 leg1 = cap_read32(c, off + XHCI_LEGACY_CONTROL_OFFSET);

    if (!(leg0 & XHCI_HC_BIOS_OWNED) && !(c->quirks & XHCI_QUIRK_FORCE_BIOS_HANDOFF)) {
        //no firmware ownership to reclaim
        return 0;
    }

    printf("[xhci] legacy handoff: claiming OS ownership\n");
    cap_write32(c, off + XHCI_LEGACY_SUPPORT_OFFSET, leg0 | XHCI_HC_OS_OWNED);

    for (uint32 elapsed = 0; elapsed < 500; elapsed++) {
        leg0 = cap_read32(c, off + XHCI_LEGACY_SUPPORT_OFFSET);
        if (!(leg0 & XHCI_HC_BIOS_OWNED)) break;
        sleep(1);
    }

    leg0 = cap_read32(c, off + XHCI_LEGACY_SUPPORT_OFFSET);
    if (leg0 & XHCI_HC_BIOS_OWNED) {
        printf("[xhci] legacy handoff: BIOS ownership stuck, forcing clear\n");
        cap_write32(c, off + XHCI_LEGACY_SUPPORT_OFFSET, leg0 & ~XHCI_HC_BIOS_OWNED);
    }

    //clear any firwmare-generated SMI enables in the companion control dword
    cap_write32(c, off + XHCI_LEGACY_CONTROL_OFFSET, leg1 & ~XHCI_LEGACY_SMI_EVENTS);
    return 0;
}

//decode supported protocol capabilities so the boot log shows which physical
//ports belong to USB2 vs USB3, 0.96 hardware often needs this to make
//sense of connected but never enabled failures
static void xhci_decode_supported_protocols(xhci_ctrl_t *c, uint32 hccparams1) {
    uint32 off = HCCPARAMS1_XECP(hccparams1) << 2;

    for (uint32 i = 0; off && i < 64; i++) {
        uint32 hdr = cap_read32(c, off);
        uint8 cap_id = hdr & 0xFF;
        uint32 next = ((hdr >> 8) & 0xFFFF) << 2;

        if (cap_id == XHCI_EXT_CAPS_PROTOCOL) {
            uint32 rev = hdr >> 16;
            uint32 name = cap_read32(c, off + 4);
            uint32 port_info = cap_read32(c, off + 8);
            uint8 major = (uint8)((rev >> 8) & 0xFF);
            uint8 minor = (uint8)(rev & 0xFF);
            uint8 port_offset = (uint8)(port_info & 0xFF);
            uint8 port_count = (uint8)((port_info >> 8) & 0xFF);
            bool usb_named = (name == 0x20425355); //"USB "
            bool usb3 = usb_named && major >= 3;

            if (port_offset != 0 && port_count != 0) {
                uint8 first = port_offset - 1;
                uint8 last = first + port_count;
                if (last > c->max_ports) last = c->max_ports;
                for (uint8 p = first; p < last; p++) {
                    c->port_proto_valid[p] = true;
                    c->port_is_usb3[p] = usb3;
                }
            }

            printf("[xhci] protocol cap: USB %u.%u ports %u..%u\n",
                   major, minor, port_offset,
                   port_count ? (port_offset + port_count - 1) : port_offset);
        }

        off = next;
    }
}

//intel switchable xHCI controllers share ports with EHCI, so route every port the
//hardware advertises as switchable to xHCI before reset/enumeration so devices
//do not stay invisible behind the EHCI side of the mux
static void xhci_intel_route_ports_to_xhci(xhci_ctrl_t *c) {
    if (!c || !c->pci) return;
    if (!xhci_has_quirk(c, XHCI_QUIRK_PANTHERPOINT)) return;

    pci_device_t *pci = c->pci;

    //USB3 uses a separate SuperSpeed termination enable mask
    //some firmware leaves the mask unreadable/zero so fall back to all bits
    //like the old Linux quirk path did for panther point
    uint32 usb3_mask = pci_config_read(pci->bus, pci->dev, pci->func, INTEL_USB3PRM, 4);
    if (!usb3_mask) usb3_mask = 0xFFFFFFFF;

    pci_config_write(pci->bus, pci->dev, pci->func, INTEL_USB3_PSSEN, 4, usb3_mask);
    uint32 usb3_enabled = pci_config_read(pci->bus, pci->dev, pci->func, INTEL_USB3_PSSEN, 4);

    //USB2 data/power routing is controlled separately from USB3 termination
    //switch it after enabling USB3 so SuperSpeed devices do not first attach as
    //plain high-speed devices during early boot
    uint32 usb2_mask = pci_config_read(pci->bus, pci->dev, pci->func, INTEL_XUSB2PRM, 4);
    if (!usb2_mask) usb2_mask = 0xFFFFFFFF;

    pci_config_write(pci->bus, pci->dev, pci->func, INTEL_XUSB2PR, 4, usb2_mask);
    uint32 usb2_routed = pci_config_read(pci->bus, pci->dev, pci->func, INTEL_XUSB2PR, 4);

    printf("[xhci] Intel routing: USB3_PSSEN=0x%08X XUSB2PR=0x%08X\n",
           usb3_enabled, usb2_routed);
}

//wait for a command completion event
static int xhci_wait_cmd(xhci_ctrl_t *c) {
    //short DMA-ring poll avoids sleep/wakeup overhead for fast completions
    for (int i = 0; i < 64; i++) {
        if (__atomic_load_n(&c->cmd_done, __ATOMIC_ACQUIRE)) goto done;
        xhci_poll_pending_hid(c);
        if (__atomic_load_n(&c->cmd_done, __ATOMIC_ACQUIRE)) goto done;
        arch_pause();
    }

    if (!c->event_polling) {
        irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
        while (!__atomic_load_n(&c->cmd_done, __ATOMIC_ACQUIRE)) {
            thread_sleep_locked_irq(&c->cmd_wq, &c->evt_lock, &fl);
        }
        xhci_ack_events(c);
        spinlock_irq_release(&c->evt_lock, fl);
        return c->cmd_cc;
    }

    //polling fallback for controllers without usable MSI/MSI-X
    for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
        if (__atomic_load_n(&c->cmd_done, __ATOMIC_ACQUIRE)) goto done;
        xhci_poll_pending_hid(c);
        if (__atomic_load_n(&c->cmd_done, __ATOMIC_ACQUIRE)) goto done;
        sleep(1);
    }

    {
        irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
        xhci_ack_events(c);
        spinlock_irq_release(&c->evt_lock, fl);
    }
    return -1;
done:
    {
        irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
        xhci_ack_events(c);
        spinlock_irq_release(&c->evt_lock, fl);
    }
    return c->cmd_cc;
}

//wait for a control transfer (EP0) to complete
static int xhci_wait_ctrl_xfer(xhci_ctrl_t *c, xhci_device_t *dev) {
    for (int i = 0; i < 64; i++) {
        if (__atomic_load_n(&dev->ctrl_done, __ATOMIC_ACQUIRE)) goto done;
        xhci_poll_pending_hid(c);
        if (__atomic_load_n(&dev->ctrl_done, __ATOMIC_ACQUIRE)) goto done;
        arch_pause();
    }

    if (!c->event_polling) {
        irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
        while (!__atomic_load_n(&dev->ctrl_done, __ATOMIC_ACQUIRE)) {
            thread_sleep_locked_irq(&dev->ctrl_wq, &c->evt_lock, &fl);
        }
        xhci_ack_events(c);
        spinlock_irq_release(&c->evt_lock, fl);
        return dev->ctrl_cc;
    }

    for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
        if (__atomic_load_n(&dev->ctrl_done, __ATOMIC_ACQUIRE)) goto done;
        xhci_poll_pending_hid(c);
        if (__atomic_load_n(&dev->ctrl_done, __ATOMIC_ACQUIRE)) goto done;
        sleep(1);
    }

    {
        irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
        xhci_ack_events(c);
        spinlock_irq_release(&c->evt_lock, fl);
    }
    return -1;
done:
    {
        irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
        xhci_ack_events(c);
        spinlock_irq_release(&c->evt_lock, fl);
    }
    return dev->ctrl_cc;
}

//command submission
static int cmd_enable_slot(xhci_ctrl_t *c) {
    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    //clear done flag while holding the lock so we cannot miss a completion
    //that arrives between the doorbell write and xhci_wait_cmd
    c->cmd_done = 0;
    c->cmd_slot = 0;

    uint32 ctrl = (TRB_TYPE_ENABLE_SLOT << TRB_TYPE_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, 0, 0, ctrl);
    db_ring(c, 0, 0);  //ring host controller doorbell

    spinlock_irq_release(&c->cmd_lock, fl);
    int cc = xhci_wait_cmd(c);
    return (cc == TRB_CC_SUCCESS) ? (int)c->cmd_slot : -1;
}

static void xhci_nec_get_fw(xhci_ctrl_t *c) {
    if (!xhci_has_quirk(c, XHCI_QUIRK_NEC_HOST)) return;

    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;
    c->cmd_slot = 0;

    uint32 ctrl = (TRB_NEC_GET_FW << TRB_TYPE_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, 0, 0, ctrl);
    db_ring(c, 0, 0);

    spinlock_irq_release(&c->cmd_lock, fl);

    (void)xhci_wait_cmd(c);
}

static int cmd_disable_slot_submit(xhci_ctrl_t *c, uint8 slot) {
    if (slot < 1 || slot > XHCI_MAX_SLOTS) return -1;

    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;
    uint32 ctrl = (TRB_TYPE_DISABLE_SLOT << TRB_TYPE_SHIFT)
                | ((uint32)slot << TRB_SLOT_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, 0, 0, ctrl);
    db_ring(c, 0, 0);
    spinlock_irq_release(&c->cmd_lock, fl);
    return xhci_wait_cmd(c);
}

static int cmd_address_device(xhci_ctrl_t *c, uint8 slot,
                              uintptr in_ctx_phys, bool bsr) {
    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;  //cleared under lock before enqueue

    uint32 ctrl = (TRB_TYPE_ADDR_DEVICE << TRB_TYPE_SHIFT)
                | ((uint32)slot << TRB_SLOT_SHIFT)
                | (bsr ? TRB_BSR : 0);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, in_ctx_phys, 0, ctrl);
    db_ring(c, 0, 0);

    spinlock_irq_release(&c->cmd_lock, fl);
    return xhci_wait_cmd(c);
}

static int cmd_configure_ep(xhci_ctrl_t *c, uint8 slot, uintptr in_ctx_phys) {
    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;  //cleared under lock before enqueue

    uint32 ctrl = (TRB_TYPE_CONFIG_EP << TRB_TYPE_SHIFT)
                | ((uint32)slot << TRB_SLOT_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, in_ctx_phys, 0, ctrl);
    db_ring(c, 0, 0);

    spinlock_irq_release(&c->cmd_lock, fl);
    return xhci_wait_cmd(c);
}

static int cmd_eval_ctx(xhci_ctrl_t *c, uint8 slot, uintptr in_ctx_phys) {
    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;  //cleared under lock before enqueue

    uint32 ctrl = (TRB_TYPE_EVAL_CTX << TRB_TYPE_SHIFT)
                | ((uint32)slot << TRB_SLOT_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, in_ctx_phys, 0, ctrl);
    db_ring(c, 0, 0);

    spinlock_irq_release(&c->cmd_lock, fl);
    return xhci_wait_cmd(c);
}

static int cmd_reset_ep(xhci_ctrl_t *c, uint8 slot, uint8 dci) {
    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;  //cleared under lock before enqueue

    uint32 ctrl = (TRB_TYPE_RESET_EP << TRB_TYPE_SHIFT)
                | ((uint32)dci << TRB_EP_SHIFT)
                | ((uint32)slot << TRB_SLOT_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, 0, 0, ctrl);
    db_ring(c, 0, 0);

    spinlock_irq_release(&c->cmd_lock, fl);
    return xhci_wait_cmd(c);
}

static int cmd_set_tr_deq(xhci_ctrl_t *c, uint8 slot, uint8 dci,
                          uintptr tr_deq_phys, uint8 dcs) {
    irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
    c->cmd_done = 0;  //cleared under lock before enqueue

    uint64 param = ((uint64)tr_deq_phys & ~0xFULL) | (uint64)(dcs & 1U);
    uint32 ctrl = (TRB_TYPE_SET_TRDEQ << TRB_TYPE_SHIFT)
                | ((uint32)dci << TRB_EP_SHIFT)
                | ((uint32)slot << TRB_SLOT_SHIFT);
    c->last_cmd_phys = ring_enqueue(&c->cmd_ring, param, 0, ctrl);
    db_ring(c, 0, 0);

    spinlock_irq_release(&c->cmd_lock, fl);
    return xhci_wait_cmd(c);
}

//control transfer (EP0 - DCI 1)

//issue a USB control transfer on EP0 of 'dev'
//`setup` is the 8-byte setup packet
//`buf_phys` is the physical address of the data buffer (0 if no data stage)
//`len` is the transfer length (0 if no data stage)
//`dir_in` true = device->host (IN data stage), false = host->device
static int xhci_ctrl_xfer(xhci_ctrl_t *c, xhci_device_t *dev,
                           usb_setup_pkt_t *setup,
                           uintptr buf_phys, uint16 len, bool dir_in) {
    xhci_ring_t *ring = &dev->ep_ring[DCI_EP0 - 1];

    //pack the 8-byte setup packet into a uint64 for the TRB param field
    uint64 setup_param;
    memcpy(&setup_param, setup, 8);

    //TRT (Transfer Type) for setup stage
    uint32 trt = (len == 0) ? TRB_TRT_NO_DATA
               : (dir_in   ? TRB_TRT_IN_DATA : TRB_TRT_OUT_DATA);

    //setup stage TRB
    uint32 setup_ctrl = ((uint32)TRB_TYPE_SETUP << TRB_TYPE_SHIFT)
                      | TRB_IDT        //immediate data: setup packet is inline
                      | trt;
    ring_enqueue(ring, setup_param, 8 /*setup packet length*/, setup_ctrl);

    //data stage TRB (optional)
    if (len > 0) {
        uint32 data_ctrl = ((uint32)TRB_TYPE_DATA << TRB_TYPE_SHIFT)
                         | (dir_in ? TRB_DIR_IN : 0);
        ring_enqueue(ring, (uint64)buf_phys, (uint32)len, data_ctrl);
    }

    //status stage TRB (IOC=1 ->generates transfer event)
    //direction is opposite of data stage (or IN when no data stage)
    uint32 status_dir = (len > 0 && dir_in) ? 0 : TRB_DIR_IN;
    uint32 status_ctrl = ((uint32)TRB_TYPE_STATUS << TRB_TYPE_SHIFT)
                       | TRB_IOC
                       | status_dir;
    ring_enqueue(ring, 0, 0, status_ctrl);

    dev->ctrl_done = 0;
    //ring doorbell for slot 'slot_id', endpoint DCI 1 (target = 1)
    db_ring(c, dev->slot_id, DCI_EP0);

    int cc = xhci_wait_ctrl_xfer(c, dev);
    if (cc == TRB_CC_STALL || cc == TRB_CC_USB_XACT_ERR ||
        cc == TRB_CC_BABBLE || cc == TRB_CC_TRB_ERR) {
        //EP0 entered Halted state; reset endpoint and advance dequeue past failed TRBs
        (void)cmd_reset_ep(c, dev->slot_id, DCI_EP0);
        uintptr deq_phys = ring->phys + ring->enq * sizeof(xhci_trb_t);
        (void)cmd_set_tr_deq(c, dev->slot_id, DCI_EP0, deq_phys, ring->pcs);
    }
    return cc;
}

//convenience wrapper: get a descriptor
static int xhci_get_descriptor(xhci_ctrl_t *c, xhci_device_t *dev,
                                uint8 desc_type, uint8 desc_idx,
                                void *buf_virt, uintptr buf_phys, uint16 len) {
    usb_setup_pkt_t setup = {
        .bmRequestType = USB_DIR_D2H | USB_TYPE_STD | USB_RECIP_DEVICE,
        .bRequest      = USB_REQ_GET_DESCRIPTOR,
        .wValue        = (uint16)((desc_type << 8) | desc_idx),
        .wIndex        = 0,
        .wLength       = len,
    };
    (void)buf_virt;
    return xhci_ctrl_xfer(c, dev, &setup, buf_phys, len, true);
}

static int xhci_get_hid_report_descriptor(xhci_ctrl_t *c, xhci_device_t *dev,
                                          uint8 iface, void *buf_virt,
                                          uintptr buf_phys, uint16 len) {
    usb_setup_pkt_t setup = {
        .bmRequestType = USB_DIR_D2H | USB_TYPE_STD | USB_RECIP_IFACE,
        .bRequest      = USB_REQ_GET_DESCRIPTOR,
        .wValue        = (uint16)((USB_DESC_HID_REPORT << 8) | 0),
        .wIndex        = iface,
        .wLength       = len,
    };
    (void)buf_virt;
    return xhci_ctrl_xfer(c, dev, &setup, buf_phys, len, true);
}

static int xhci_set_config(xhci_ctrl_t *c, xhci_device_t *dev, uint8 cfg_val) {
    usb_setup_pkt_t setup = {
        .bmRequestType = USB_DIR_H2D | USB_TYPE_STD | USB_RECIP_DEVICE,
        .bRequest      = USB_REQ_SET_CONFIG,
        .wValue        = cfg_val,
        .wIndex        = 0,
        .wLength       = 0,
    };
    return xhci_ctrl_xfer(c, dev, &setup, 0, 0, false);
}

static int xhci_hid_set_protocol(xhci_ctrl_t *c, xhci_device_t *dev,
                                  uint8 iface, uint8 proto) {
    usb_setup_pkt_t setup = {
        .bmRequestType = USB_DIR_H2D | USB_TYPE_CLASS | USB_RECIP_IFACE,
        .bRequest      = USB_HID_REQ_SET_PROTO,
        .wValue        = proto,  //0 = boot, 1 = report
        .wIndex        = iface,
        .wLength       = 0,
    };
    return xhci_ctrl_xfer(c, dev, &setup, 0, 0, false);
}

static int xhci_hid_set_idle(xhci_ctrl_t *c, xhci_device_t *dev,
                              uint8 iface, uint8 duration) {
    usb_setup_pkt_t setup = {
        .bmRequestType = USB_DIR_H2D | USB_TYPE_CLASS | USB_RECIP_IFACE,
        .bRequest      = USB_HID_REQ_SET_IDLE,
        .wValue        = (uint16)((duration << 8) | 0), //report ID 0
        .wIndex        = iface,
        .wLength       = 0,
    };
    return xhci_ctrl_xfer(c, dev, &setup, 0, 0, false);
}

//interrupt transfer (for HID polling)

//queue one normal TRB on a HID interrupt IN endpoint
//when the transfer completes the HC writes a transfer event which
//xhci_process_events() will pick up and dispatch to hid_state_report_received()
static void xhci_queue_intr(xhci_ctrl_t *c, xhci_device_t *dev, uint8 hid_idx) {
    if (!dev || !dev->is_hid || hid_idx >= dev->hid_ep_count) return;
    xhci_hid_ep_t *hep = &dev->hid_eps[hid_idx];
    if (!hep->active || hep->ep_dci == 0) return;
    if (hep->recovering || hep->intr_queued) return;

    uint16 xfer_len = hep->ep_mps;
    if (xfer_len == 0) xfer_len = 8;
    if (xfer_len > PAGE_SIZE) xfer_len = PAGE_SIZE;

    xhci_ring_t *ring = &dev->ep_ring[hep->ep_dci - 1];
    uint32 ctrl = ((uint32)TRB_TYPE_NORMAL << TRB_TYPE_SHIFT)
                | TRB_IOC | TRB_ISP;
    ring_enqueue(ring, (uint64)(uintptr)hep->buf_phys, xfer_len, ctrl);
    db_ring(c, dev->slot_id, hep->ep_dci);
    hep->intr_queued = true;
}

//input context helpers

//allocate one page for an input context and zero it
//returns virtual pointer; *phys_out receives physical address
static void *alloc_input_ctx(xhci_ctrl_t *c, uintptr *phys_out) {
    void *phys = xhci_dma_alloc(c, 1);
    if (!phys) return NULL;
    *phys_out = (uintptr)phys;
    void *virt = P2V(phys);
    memset(virt, 0, PAGE_SIZE);
    (void)c;
    return virt;
}

//build the input context for address device (slot + EP0 only)
static void build_addr_device_ctx(xhci_ctrl_t *c, xhci_device_t *dev,
                                   void *in_ctx) {
    uint8 cs = c->ctx_size;

    //block 0 = input control context: A0 (slot) + A1 (EP0)
    uint32 *icc = ctx_block(in_ctx, cs, 0);
    ctx_wr(icc, 0, 0);         //drop flags
    ctx_wr(icc, 1, 0x3);       //add slot (bit 0) + EP0 (bit 1)

    //block 1 = slot context
    uint32 *slot = ctx_block(in_ctx, cs, 1);
    //DW0: speed [23:20], Context Entries [31:27] = 1
    ctx_wr(slot, 0, ((uint32)dev->speed << 20) | (1U << 27));
    //DW1: Root Hub Port Number [23:16] (1-based)
    ctx_wr(slot, 1, (uint32)(dev->port + 1) << 16);
    ctx_wr(slot, 2, 0);
    ctx_wr(slot, 3, 0);

    //block 2 = EP0 context (DCI 1)
    uint32 *ep0 = ctx_block(in_ctx, cs, 2);
    //DW0: Interval = 0
    ctx_wr(ep0, 0, 0);
    //DW1: CErr=3, EP Type=4 (control bidir), max  packet size
    ctx_wr(ep0, 1, (3U << 1) | ((uint32)EP_TYPE_CTRL << 3) | ((uint32)dev->mps0 << 16));
    //DW2+DW3: TR dequeue pointer | DCS=1
    uintptr ep0_ring_phys = dev->ep_ring[DCI_EP0 - 1].phys;
    ctx_wr(ep0, 2, (uint32)((ep0_ring_phys & ~0xFULL) | 1));
    ctx_wr(ep0, 3, (uint32)(ep0_ring_phys >> 32));
    //DW4: average TRB length = 8 for control
    ctx_wr(ep0, 4, 8);
}

//build a evaluate context to update EP0 max packet size after GET_DESCRIPTOR
static void build_eval_mps_ctx(xhci_ctrl_t *c, xhci_device_t *dev, void *in_ctx) {
    uint8 cs = c->ctx_size;
    uint32 *icc = ctx_block(in_ctx, cs, 0);
    ctx_wr(icc, 0, 0);
    ctx_wr(icc, 1, 0x2);    //add EP0 only (bit 1)

    uint32 *ep0 = ctx_block(in_ctx, cs, 2);
    ctx_wr(ep0, 0, 0);
    ctx_wr(ep0, 1, (3U << 1) | ((uint32)EP_TYPE_CTRL << 3) | ((uint32)dev->mps0 << 16));
    uintptr rp = dev->ep_ring[DCI_EP0 - 1].phys;
    ctx_wr(ep0, 2, (uint32)((rp & ~0xFULL) | 1));
    ctx_wr(ep0, 3, (uint32)(rp >> 32));
    ctx_wr(ep0, 4, 8);
}

static void fill_hid_ep_ctx(xhci_ctrl_t *c, xhci_device_t *dev,
                            void *in_ctx, uint8 dci, uint8 hid_proto,
                            uint16 mps, uint8 interval) {
    uint8 cs = c->ctx_size;
    uint32 *ep = ctx_block(in_ctx, cs, dci + 1);

    //interval: for HS/SS/SSP endpoints bInterval is 2^(n-1) microframes;
    //for FS/LS endpoints bInterval is in ms -> convert to 125us microframes
    uint8 ep_interval;
    if (dev->speed == USB_SPEED_HS || dev->speed == USB_SPEED_SS ||
        dev->speed == USB_SPEED_SSP) {
        ep_interval = (interval > 0) ? (interval - 1) : 0;
    } else {
        //FS/LS: bInterval in ms -> microframes: ms * 8; interval field = log2(ms * 8)
        uint32 mf = (uint32)interval * 8U;
        if (mf < 8U) mf = 8U;
        ep_interval = 0;
        while (mf > 1U) { mf >>= 1; ep_interval++; }
    }
    //clamp HID polling to sane minimums under high input rates:
    //keyboard >= 1ms, mouse >= 2ms
    if (hid_proto == USB_HID_PROTO_MOUSE && ep_interval < 4) {
        ep_interval = 4;
    } else if (hid_proto == USB_HID_PROTO_KEYBOARD && ep_interval < 3) {
        ep_interval = 3;
    }

    //NEC host erratum: rejects LS/FS interrupt endpoints with interval < 6
    if (xhci_has_quirk(c, XHCI_QUIRK_NEC_HOST) && ep_interval < 6) {
        ep_interval = 6;
    }

    if (xhci_has_quirk(c, XHCI_QUIRK_LIMIT_ENDPOINT_INTERVAL_9) &&
        ep_interval >= 9) {
        ep_interval = 8;
    }

    if (xhci_has_quirk(c, XHCI_QUIRK_LIMIT_ENDPOINT_INTERVAL_7) &&
        (dev->speed == USB_SPEED_HS || dev->speed == USB_SPEED_SS ||
         dev->speed == USB_SPEED_SSP) &&
        ep_interval >= 7) {
        ep_interval = 6;
    }

    if (ep_interval > 15) ep_interval = 15;

    ctx_wr(ep, 0, (uint32)ep_interval << 16);
    //CErr=3, EP type=interrupt IN, max burst=0, max packet size
    ctx_wr(ep, 1, (3U << 1) | ((uint32)EP_TYPE_INTR_IN << 3) | ((uint32)mps << 16));
    //TR dequeue pointer
    uintptr rp = dev->ep_ring[dci - 1].phys;
    ctx_wr(ep, 2, (uint32)((rp & ~0xFULL) | 1)); //DCS=1
    ctx_wr(ep, 3, (uint32)(rp >> 32));
    //DW4: Max ESIT Payload [31:16] | average TRB length [15:0]
    ctx_wr(ep, 4, ((uint32)mps << 16) | mps);
}

static void write_hid_slot_ctx(xhci_ctrl_t *c, xhci_device_t *dev,
                               void *in_ctx, uint32 add_ep_mask, uint8 max_dci) {
    uint8 cs = c->ctx_size;
    uint32 *icc = ctx_block(in_ctx, cs, 0);
    ctx_wr(icc, 0, 0);
    ctx_wr(icc, 1, (1U << 0) | add_ep_mask);

    uint32 *slot = ctx_block(in_ctx, cs, 1);
    ctx_wr(slot, 0, ((uint32)dev->speed << 20) | ((uint32)max_dci << 27));
    ctx_wr(slot, 1, (uint32)(dev->port + 1) << 16);
    ctx_wr(slot, 2, 0);
    ctx_wr(slot, 3, 0);
}

//build configure endpoint context for one HID endpoint (used during recovery)
static void build_config_hid_ctx(xhci_ctrl_t *c, xhci_device_t *dev,
                                 void *in_ctx, uint8 dci, uint8 hid_proto,
                                 uint16 mps, uint8 interval) {
    uint8 max_dci = dci;
    for (uint8 i = 0; i < dev->hid_ep_count; i++) {
        if (dev->hid_eps[i].active && dev->hid_eps[i].ep_dci > max_dci) {
            max_dci = dev->hid_eps[i].ep_dci;
        }
    }
    write_hid_slot_ctx(c, dev, in_ctx, (1U << dci), max_dci);
    fill_hid_ep_ctx(c, dev, in_ctx, dci, hid_proto, mps, interval);
}

//build configure endpoint context for all active HID endpoints on a device
static void build_config_hid_ctxs(xhci_ctrl_t *c, xhci_device_t *dev, void *in_ctx) {
    uint32 add_mask = 0;
    uint8  max_dci  = 1;

    for (uint8 i = 0; i < dev->hid_ep_count; i++) {
        xhci_hid_ep_t *hep = &dev->hid_eps[i];
        if (!hep->active || hep->ep_dci == 0) continue;
        add_mask |= (1U << hep->ep_dci);
        if (hep->ep_dci > max_dci) max_dci = hep->ep_dci;
        fill_hid_ep_ctx(c, dev, in_ctx, hep->ep_dci, hep->proto,
                        hep->ep_mps, hep->interval);
    }
    write_hid_slot_ctx(c, dev, in_ctx, add_mask, max_dci);
}

//event ring processing (called from IRQ handler and polling loops)

//event ring processing - split into three layers:
//xhci_drain_events; scan DMA ring memory only, no MMIO writes
//sfe to call millions of times in a tight loop
//xhci_ack_events: write ERDP/IMAN/USBSTS to acknowledge to HC
//called once after draining
//xhci_process_events: convenience wrapper (drain + ack) used from
//the IRQ handler path

static void xhci_drain_events(xhci_ctrl_t *c) {
    for (;;) {
        xhci_trb_t *trb = &c->evt_ring[c->evt_deq];

        //check cycle bit - if it doesn't match CCS the ring is empty
        if ((trb->control & TRB_C) != (c->evt_ccs ? TRB_C : 0))
            break;

        uint8  type = (trb->control >> TRB_TYPE_SHIFT) & 0x3F;
        uint8  cc   = (trb->status >> 24) & 0xFF;
        uint32 slot = (trb->control >> TRB_SLOT_SHIFT) & 0xFF;

        switch (type) {
        case TRB_TYPE_CMD_COMPLETE: {
            if (c->last_cmd_phys == 0 || trb->param == c->last_cmd_phys) {
                c->cmd_cc = cc;
                //Enable Slot returns the new slot ID in bits [31:24] of control
                if (cc == TRB_CC_SUCCESS) {
                    c->cmd_slot = slot;
                }
                __atomic_store_n(&c->cmd_done, 1, __ATOMIC_RELEASE);
                thread_wake_all(&c->cmd_wq);
            }
            break;
        }

        case TRB_TYPE_XFER_EVT: {
            //bits [31:24] = slot ID, bits [20:16] = endpoint DCI
            uint8  ep_dci   = (trb->control >> TRB_EP_SHIFT) & 0x1F;
            uint32 residual = trb->status & 0xFFFFFF;

            if (slot >= 1 && slot <= XHCI_MAX_SLOTS) {
                xhci_device_t *dev = &c->devices[slot];
                bool trust_tx_length = xhci_has_quirk(c, XHCI_QUIRK_TRUST_TX_LENGTH);
                bool spurious_success = xhci_has_quirk(c, XHCI_QUIRK_SPURIOUS_SUCCESS);

                if (cc == TRB_CC_SUCCESS && residual != 0 &&
                    (trust_tx_length || spurious_success)) {
                    cc = TRB_CC_SHORT_PKT;
                }

                if (ep_dci == DCI_EP0) {
                    dev->ctrl_cc       = cc;
                    dev->ctrl_residual = residual;
                    __atomic_store_n(&dev->ctrl_done, 1, __ATOMIC_RELEASE);
                    thread_wake_all(&dev->ctrl_wq);
                } else if (dev->is_hid) {
                    for (uint8 idx = 0; idx < dev->hid_ep_count; idx++) {
                        xhci_hid_ep_t *hep = &dev->hid_eps[idx];
                        if (!hep->active || hep->ep_dci != ep_dci) continue;
                        if (hep->recovering) break;

                        //this completion corresponds to the one armed interrupt TRB
                        hep->intr_queued = false;
                        if (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) {
                            uint32 xfer_len = hep->ep_mps ? hep->ep_mps : 8U;
                            if (xfer_len > PAGE_SIZE) xfer_len = PAGE_SIZE;
                            uint32 actual = (residual <= xfer_len) ? (xfer_len - residual) : 0U;
                            //defer HID processing outside evt_lock (including len==0 so pipe re-arms)
                            if (c->hid_pending_count < HID_PENDING_MAX) {
                                hid_pending_t *hp = &c->hid_pending[c->hid_pending_count++];
                                hp->slot    = (uint8)slot;
                                hp->hid_idx = idx;
                                hp->len     = (uint16)(actual > sizeof(hp->data)
                                                       ? sizeof(hp->data) : actual);
                                if (hp->len > 0) {
                                    memcpy(hp->data, hep->buf, hp->len);
                                }
                            }
                        } else {
                            static bool hid_cc_reported[256];
                            if (!hid_cc_reported[cc]) {
                                hid_cc_reported[cc] = true;
                                printf("[xhci] HID transfer error cc=%u slot=%u dci=%u\n",
                                       cc, slot, ep_dci);
                            }
                            c->hid_recovery_needed = true;
                        }
                        break;
                    }
                }
            }
            break;
        }

        case TRB_TYPE_HC_EVT:
            if (cc == TRB_CC_EVENT_RING_FULL || cc == TRB_CC_EVENT_LOST) {
                //defer recovery outside the drain loop
                //doing command traffic inside event consumption can recurse badly
                c->hid_recovery_needed = true;
            }
            break;

        case TRB_TYPE_PORT_CHANGE: {
            //port ID is in DW0 bits [31:24] = param bits [31:24] (xHCI §6.4.2.3)
            uint8 port1 = (uint8)((trb->param >> 24) & 0xFF);
            if (port1 >= 1 && port1 <= c->max_ports) {
                uint32 portsc = op_read32(c, XHCI_PORTSC(port1 - 1));
                if (!(portsc & PORTSC_CCS)) {
                    c->disconnect_ports[port1] = true;
                }
                //acknowledge asserted W1C bits without writing PED=1 (RW1CS disables port)
                op_write32(c, XHCI_PORTSC(port1 - 1),
                           xhci_portsc_neutral(portsc) | (portsc & PORTSC_W1C_MASK));
            }
            break;
        }

        default:
            break;
        }

        evt_advance(c);
    }
}

static void xhci_ack_events(xhci_ctrl_t *c) {
    //clear interrupt-pending in the interrupter first
    uint32 iman = rt_read32(c, XHCI_RT_IMAN(0));
    rt_write32(c, XHCI_RT_IMAN(0), iman | IMAN_IP);

    //clear pending status bits (all W1C): event interrupt, port-change detect,
    //and host-system-error, leaving HSE/PCD latched can cause IRQ storms
    op_write32(c, XHCI_OP_USBSTS, USBSTS_EINT | USBSTS_PCD | USBSTS_HSE);

    //move the HC's dequeue pointer to where we've read up to and clear EHB
    evt_update_erdp(c);
}

static bool xhci_any_hid_active(uint8 target_proto, const xhci_device_t *excluding) {
    xhci_ctrl_t *ctrls[XHCI_MAX_CTRLS];
    uint32 count = 0;

    irq_state_t fl = spinlock_irq_acquire(&g_ctrl_lock);
    count = g_ctrl_count;
    if (count > XHCI_MAX_CTRLS) count = XHCI_MAX_CTRLS;
    for (uint32 i = 0; i < count; i++) {
        ctrls[i] = g_ctrls[i];
    }
    spinlock_irq_release(&g_ctrl_lock, fl);

    for (uint32 ci = 0; ci < count; ci++) {
        xhci_ctrl_t *ctrl = ctrls[ci];
        if (!ctrl) continue;
        for (uint32 s = 1; s <= XHCI_MAX_SLOTS; s++) {
            const xhci_device_t *dev = &ctrl->devices[s];
            if (dev == excluding || !dev->in_use || dev->disable_in_progress || !dev->is_hid) {
                continue;
            }
            for (uint8 ei = 0; ei < dev->hid_ep_count; ei++) {
                const xhci_hid_ep_t *hep = &dev->hid_eps[ei];
                if (!hep->active) continue;
                if (target_proto == HID_PROTO_KEYBOARD &&
                    (hep->state.has_kbd || hep->proto == HID_PROTO_KEYBOARD)) {
                    return true;
                }
                if (target_proto == HID_PROTO_MOUSE &&
                    (hep->state.has_mouse || hep->proto == HID_PROTO_MOUSE)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static uint32 xhci_drain_and_deliver_hid(xhci_ctrl_t *c, bool ack_hw) {
    hid_pending_t local_pending[HID_PENDING_MAX];

    irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
    if (ack_hw) {
        //clear interrupt status before draining to avoid races on 0.96 controllers
        uint32 iman = rt_read32(c, XHCI_RT_IMAN(0));
        rt_write32(c, XHCI_RT_IMAN(0), iman | IMAN_IP);
        op_write32(c, XHCI_OP_USBSTS, USBSTS_EINT | USBSTS_PCD | USBSTS_HSE);
    }

    uint32 prev_deq = c->evt_deq;
    c->hid_pending_count = 0;
    xhci_drain_events(c);

    if (ack_hw || c->evt_deq != prev_deq) {
        evt_update_erdp(c);
    }

    uint32 n = c->hid_pending_count;
    for (uint32 i = 0; i < n; i++) {
        local_pending[i] = c->hid_pending[i];
        hid_pending_t *hp = &local_pending[i];
        if (hp->slot >= 1 && hp->slot <= XHCI_MAX_SLOTS) {
            xhci_device_t *dev = &c->devices[hp->slot];
            if (dev->in_use && dev->is_hid) {
                xhci_queue_intr(c, dev, hp->hid_idx);
            }
        }
    }

    //if burst saturated HID_PENDING_MAX, ensure every active HID pipe stays armed
    if (n >= HID_PENDING_MAX) {
        for (uint32 s = 1; s <= XHCI_MAX_SLOTS; s++) {
            xhci_device_t *dev = &c->devices[s];
            if (!dev->in_use || !dev->is_hid) continue;
            for (uint8 ei = 0; ei < dev->hid_ep_count; ei++) {
                xhci_queue_intr(c, dev, ei);
            }
        }
    }
    spinlock_irq_release(&c->evt_lock, fl);

    xhci_process_disconnects(c);

    for (uint32 i = 0; i < n; i++) {
        hid_pending_t *hp = &local_pending[i];
        if (hp->len == 0) continue;
        if (hp->slot >= 1 && hp->slot <= XHCI_MAX_SLOTS) {
            xhci_device_t *dev = &c->devices[hp->slot];
            if (dev->in_use && dev->is_hid && hp->hid_idx < dev->hid_ep_count) {
                xhci_hid_ep_t *hep = &dev->hid_eps[hp->hid_idx];
                if (hep->active) {
                    hid_state_report_received(&hep->state, hp->data, hp->len);
                }
            }
        }
    }

    return n;
}

static void xhci_process_events(xhci_ctrl_t *c) {
    (void)xhci_drain_and_deliver_hid(c, true);
}

static void xhci_cleanup_device(xhci_ctrl_t *c, uint8 slot) {
    if (slot < 1 || slot > XHCI_MAX_SLOTS) return;

    xhci_device_t *dev = &c->devices[slot];

    //serialize cleanup so only one caller submits disable slot and frees resources
    irq_state_t fl_evt = spinlock_irq_acquire(&c->evt_lock);
    if (dev->disable_in_progress) {
        spinlock_irq_release(&c->evt_lock, fl_evt);
        return;
    }
    dev->disable_in_progress = true;
    spinlock_irq_release(&c->evt_lock, fl_evt);

    uint8 slot_id = dev->slot_id;
    bool had_kbd = false;
    bool had_mouse = false;
    if (dev->is_hid) {
        for (uint8 ei = 0; ei < dev->hid_ep_count; ei++) {
            xhci_hid_ep_t *hep = &dev->hid_eps[ei];
            if (!hep->active) continue;
            if (hep->state.has_kbd || hep->proto == HID_PROTO_KEYBOARD) had_kbd = true;
            if (hep->state.has_mouse || hep->proto == HID_PROTO_MOUSE) had_mouse = true;
        }
    }

    if (dev->in_use && slot_id == slot) {
        (void)cmd_disable_slot_submit(c, slot_id);
    }

    for (uint8 ei = 0; ei < XHCI_MAX_HID_EPS; ei++) {
        if (dev->hid_eps[ei].buf_phys) {
            pmm_free(dev->hid_eps[ei].buf_phys, 1);
            dev->hid_eps[ei].buf_phys = NULL;
            dev->hid_eps[ei].buf = NULL;
        }
        dev->hid_eps[ei].active = false;
    }

    for (uint32 i = 0; i < XHCI_MAX_EP; i++) {
        if (dev->ep_ring_ok[i]) {
            ring_free(&dev->ep_ring[i]);
            dev->ep_ring_ok[i] = false;
        }
    }

    if (dev->out_ctx_phys) {
        pmm_free(dev->out_ctx_phys, 1);
        dev->out_ctx_phys = NULL;
        dev->out_ctx = NULL;
    }

    if (c->dcbaa && slot <= c->max_slots) {
        c->dcbaa[slot] = 0;
    }

    memset(dev, 0, sizeof(*dev));

    if (had_kbd && !xhci_any_hid_active(HID_PROTO_KEYBOARD, dev)) {
        hid_usb_keyboard_detached();
    }
    if (had_mouse && !xhci_any_hid_active(HID_PROTO_MOUSE, dev)) {
        hid_usb_mouse_detached();
    }
}

static void xhci_process_disconnects(xhci_ctrl_t *c) {
    for (uint32 port1 = 1; port1 <= c->max_ports && port1 < 256; port1++) {
        if (!c->disconnect_ports[port1]) continue;
        c->disconnect_ports[port1] = false;

        for (uint32 slot = 1; slot <= XHCI_MAX_SLOTS; slot++) {
            xhci_device_t *dev = &c->devices[slot];
            if (dev->slot_id == slot && dev->port == (port1 - 1) &&
                (dev->in_use || dev->out_ctx_phys || dev->is_hid)) {
                xhci_cleanup_device(c, (uint8)slot);
                break;
            }
        }
    }
}

static uint32 xhci_poll_pending_hid(xhci_ctrl_t *c) {
    return xhci_drain_and_deliver_hid(c, false);
}

static void xhci_recover_hid_endpoints(xhci_ctrl_t *c) {
    for (uint32 s = 1; s <= XHCI_MAX_SLOTS; s++) {
        xhci_device_t *dev = &c->devices[s];
        if (!dev->in_use || !dev->is_hid) continue;

        for (uint8 idx = 0; idx < dev->hid_ep_count; idx++) {
            xhci_hid_ep_t *hep = &dev->hid_eps[idx];
            if (!hep->active || hep->ep_dci == 0) continue;

            irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
            hep->recovering = true;
            hep->intr_queued = false;
            spinlock_irq_release(&c->evt_lock, fl);

            (void)cmd_reset_ep(c, dev->slot_id, hep->ep_dci);
            ring_reinit(&dev->ep_ring[hep->ep_dci - 1]);

            if (xhci_has_quirk(c, XHCI_QUIRK_RESET_EP_QUIRK)) {
                uintptr in_ctx_phys = 0;
                void *in_ctx = alloc_input_ctx(c, &in_ctx_phys);
                if (in_ctx) {
                    memset(in_ctx, 0, PAGE_SIZE);
                    build_config_hid_ctx(c, dev, in_ctx, hep->ep_dci,
                                         hep->proto, hep->ep_mps,
                                         hep->interval);

                    int cc = cmd_configure_ep(c, dev->slot_id, in_ctx_phys);
                    if (cc != TRB_CC_SUCCESS) {
                        printf("[xhci] slot %u: HID reconfigure failed (cc=%d)\n",
                               dev->slot_id, cc);
                    }
                    pmm_free((void *)in_ctx_phys, 1);
                } else {
                    printf("[xhci] slot %u: HID reconfigure context alloc failed\n",
                           dev->slot_id);
                }
            }

            (void)cmd_set_tr_deq(c, dev->slot_id, hep->ep_dci,
                                 dev->ep_ring[hep->ep_dci - 1].phys,
                                 dev->ep_ring[hep->ep_dci - 1].pcs);

            fl = spinlock_irq_acquire(&c->evt_lock);
            hep->recovering = false;
            xhci_queue_intr(c, dev, idx);
            spinlock_irq_release(&c->evt_lock, fl);
        }
    }
}

static int xhci_port_reset(xhci_ctrl_t *c, uint8 port_idx, uint8 speed) {
    uint32 portsc = op_read32(c, XHCI_PORTSC(port_idx));
    bool is_superspeed = (speed == USB_SPEED_SS || speed == USB_SPEED_SSP);
    bool is_v096 = (c->hci_ver < 0x0100);

    if (!(portsc & PORTSC_PP)) {
        op_write32(c, XHCI_PORTSC(port_idx), xhci_portsc_neutral(portsc) | PORTSC_PP);
        sleep(20);
        portsc = op_read32(c, XHCI_PORTSC(port_idx));
    }

    //on some 0.96 controllers setting PR might not clear automatically or
    //might require specific timing
    op_write32(c, XHCI_PORTSC(port_idx), xhci_portsc_neutral(portsc) | PORTSC_PR);

    //wait for reset to complete
    bool success = false;
    for (uint32 elapsed = 0; elapsed < 500; elapsed++) {
        portsc = op_read32(c, XHCI_PORTSC(port_idx));

        //in 1.0+, we wait for PRC but in 0.96 we check if PR has cleared or PED is set
        if (is_v096) {
            if (!(portsc & PORTSC_PR) || (portsc & PORTSC_PED)) {
                success = true;
                break;
            }
        } else {
            //xhci_irq() may acknowledge PRC upon Port Status Change Event;
            //PR==0 with PED==1 confirms reset completed cleanly
            if ((portsc & PORTSC_PRC) ||
                (!(portsc & PORTSC_PR) && (portsc & PORTSC_PED))) {
                success = true;
                break;
            }
        }
        sleep(1);
    }

    if (!success) {
        printf("[xhci] port %u reset timeout (portsc=0x%08X)\n", port_idx, portsc);
    }

    //clear change bits without writing PED=1
    portsc = op_read32(c, XHCI_PORTSC(port_idx));
    op_write32(c, XHCI_PORTSC(port_idx),
               xhci_portsc_neutral(portsc) | (portsc & PORTSC_W1C_MASK));

    //settle time
    sleep(20);

    portsc = op_read32(c, XHCI_PORTSC(port_idx));
    uint32 pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;

    if (portsc & PORTSC_PED) return 0;
    if (is_superspeed && pls == PORTSC_PLS_U0) return 0;

    //if SS port is stuck in Polling (pls=7), it needs a Warm Reset on Renesas
    if (is_superspeed && pls == PORTSC_PLS_POLLING) {
        printf("[xhci] port %u: SS stuck in Polling, attempting Warm Reset\n", port_idx);
        op_write32(c, XHCI_PORTSC(port_idx), xhci_portsc_neutral(portsc) | PORTSC_WPR);

        for (uint32 elapsed = 0; elapsed < 500; elapsed++) {
            portsc = op_read32(c, XHCI_PORTSC(port_idx));
            if ((portsc & PORTSC_WRC) ||
                (!(portsc & PORTSC_WPR) && (portsc & PORTSC_PED))) {
                break;
            }
            sleep(1);
        }

        //clear WRC without clearing PED
        portsc = op_read32(c, XHCI_PORTSC(port_idx));
        op_write32(c, XHCI_PORTSC(port_idx), xhci_portsc_neutral(portsc) | PORTSC_WRC);

        portsc = op_read32(c, XHCI_PORTSC(port_idx));
        if (portsc & PORTSC_PED) return 0;
        pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;
        if (pls == PORTSC_PLS_U0) return 0;
    }

    return -1;
}

static bool xhci_port_polling_recovery(xhci_ctrl_t *c, uint8 port_idx) {
    if (!xhci_has_quirk(c, XHCI_QUIRK_PORT_POLLING_RECOVER)) return false;

    uint32 portsc = op_read32(c, XHCI_PORTSC(port_idx));
    uint8 speed = (portsc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT;
    uint32 pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;
    if (!(portsc & PORTSC_CCS)) return false;
    if (pls != PORTSC_PLS_POLLING && pls != PORTSC_PLS_COMP_MOD) return false;

    //first try one more normal reset, then some ports need to be fucking abused
    //this spec is bullshit it says we gotta do this ONCE AND cleanly
    //EXACLY in xHCI spec § 4.3.1 - resetting a root hub port
    //but manufactuers making controlelrs don't follow it
    if (xhci_port_reset(c, port_idx, speed) == 0) {
        portsc = op_read32(c, XHCI_PORTSC(port_idx));
        pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;
        if (portsc & PORTSC_PED) return true;
        if (speed == USB_SPEED_SS || speed == USB_SPEED_SSP) {
            if (pls == PORTSC_PLS_U0) return true;
        }
    }

    if (!xhci_has_quirk(c, XHCI_QUIRK_PORT_POLLING_WARM_RESET)) return false;

    printf("[xhci] port %u: polling recovery warm reset\n", port_idx);
    portsc = op_read32(c, XHCI_PORTSC(port_idx));
    op_write32(c, XHCI_PORTSC(port_idx),
               xhci_portsc_neutral(portsc) | PORTSC_WPR);

    for (uint32 elapsed = 0; elapsed < 100; elapsed++) {
        portsc = op_read32(c, XHCI_PORTSC(port_idx));
        pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;
        if (portsc & PORTSC_PED) return true;
        if (speed == USB_SPEED_SS || speed == USB_SPEED_SSP) {
            if (pls == PORTSC_PLS_U0) return true;
        }
        sleep(1);
    }

    return false;
}


//device enumeration
static void xhci_enumerate_device(xhci_ctrl_t *c, uint8 port_idx) {
    uint32 portsc = op_read32(c, XHCI_PORTSC(port_idx));
    uint8  speed  = (portsc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT;

    printf("[xhci] port %u: device connected (speed %u)\n", port_idx, speed);

    //enable slot
    int slot = cmd_enable_slot(c);
    if (slot < 1) {
        printf("[xhci] port %u: Enable Slot failed\n", port_idx);
        return;
    }

    xhci_device_t *dev = &c->devices[slot];
    memset(dev, 0, sizeof(*dev));
    dev->in_use  = true;
    dev->slot_id = (uint8)slot;
    dev->port    = port_idx;
    dev->speed   = speed;
    dev->mps0    = usb_default_mps0(speed);

    //allocate output device context
    void *out_phys = xhci_dma_alloc(c, 1);
    if (!out_phys) goto fail_slot;
    dev->out_ctx_phys = out_phys;
    dev->out_ctx      = P2V(out_phys);
    memset(dev->out_ctx, 0, PAGE_SIZE);
    c->dcbaa[slot]    = (uint64)(uintptr)out_phys;
    arch_wmb();

    //allocate EP0 transfer ring
    if (ring_alloc(c, &dev->ep_ring[DCI_EP0 - 1], XHCI_TR_RING_SIZE,
                   xhci_has_quirk(c, XHCI_QUIRK_LINK_TRB_CHAIN)) < 0) goto fail_ctx;
    dev->ep_ring_ok[DCI_EP0 - 1] = true;

    //address device (BSR=0 - sends SET_ADDRESS)
    uintptr in_ctx_phys = 0;
    void   *in_ctx = alloc_input_ctx(c, &in_ctx_phys);
    if (!in_ctx) goto fail_ep0;

    build_addr_device_ctx(c, dev, in_ctx);

    int cc = cmd_address_device(c, (uint8)slot, in_ctx_phys, false);
    if (cc != TRB_CC_SUCCESS) {
        printf("[xhci] port %u slot %u: Address Device failed (cc=%d)\n",
               port_idx, slot, cc);
        pmm_free((void *)in_ctx_phys, 1);
        goto fail_ep0;
    }

    //get first 8 bytes of device descriptor (to learn real mps0)
    void *desc_phys = xhci_dma_alloc(c, 1);
    if (!desc_phys) { pmm_free((void *)in_ctx_phys, 1); goto fail_ep0; }
    void *desc_virt = P2V(desc_phys);
    memset(desc_virt, 0, PAGE_SIZE);

    cc = xhci_get_descriptor(c, dev, USB_DESC_DEVICE, 0,
                             desc_virt, (uintptr)desc_phys, 8);
    if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PKT) {
        printf("[xhci] slot %u: GET_DESCRIPTOR(8) failed (cc=%d)\n", slot, cc);
        pmm_free(desc_phys, 1);
        pmm_free((void *)in_ctx_phys, 1);
        goto fail_ep0;
    }

    usb_device_desc_t *ddesc = (usb_device_desc_t *)desc_virt;
    uint16 real_mps0 = ddesc->bMaxPacketSize0;
    if (speed == USB_SPEED_SS || speed == USB_SPEED_SSP) real_mps0 = 512;
    if (real_mps0 == 0) real_mps0 = dev->mps0;

    //if mps0 changed issue evaluate context to inform the HC
    if (real_mps0 != dev->mps0) {
        dev->mps0 = real_mps0;
        memset(in_ctx, 0, PAGE_SIZE);
        build_eval_mps_ctx(c, dev, in_ctx);
        cmd_eval_ctx(c, (uint8)slot, in_ctx_phys);
    }

    //get full device descriptor
    memset(desc_virt, 0, PAGE_SIZE);
    cc = xhci_get_descriptor(c, dev, USB_DESC_DEVICE, 0,
                             desc_virt, (uintptr)desc_phys, 18);
    if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PKT) {
        printf("[xhci] slot %u: GET_DESCRIPTOR(18) failed\n", slot);
        pmm_free(desc_phys, 1);
        pmm_free((void *)in_ctx_phys, 1);
        goto fail_ep0;
    }

    uint8 dev_class    = ddesc->bDeviceClass;
    uint8 num_cfgs     = ddesc->bNumConfigurations;
    printf("[xhci] slot %u: VID=%04X PID=%04X class=%02X cfgs=%u\n",
           slot, ddesc->idVendor, ddesc->idProduct, dev_class, num_cfgs);

    //get configuration descriptor (first 9 bytes then full)
    memset(desc_virt, 0, PAGE_SIZE);
    cc = xhci_get_descriptor(c, dev, USB_DESC_CONFIG, 0,
                             desc_virt, (uintptr)desc_phys, 9);
    if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PKT) {
        printf("[xhci] slot %u: GET_DESCRIPTOR(config,9) failed\n", slot);
        pmm_free(desc_phys, 1);
        pmm_free((void *)in_ctx_phys, 1);
        goto fail_ep0;
    }

    usb_config_desc_t *cdesc = (usb_config_desc_t *)desc_virt;
    uint16 total_len = cdesc->wTotalLength;
    uint8  cfg_val   = cdesc->bConfigurationValue;
    if (total_len > PAGE_SIZE) total_len = PAGE_SIZE;

    memset(desc_virt, 0, PAGE_SIZE);
    cc = xhci_get_descriptor(c, dev, USB_DESC_CONFIG, 0,
                             desc_virt, (uintptr)desc_phys, total_len);
    if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PKT) {
        printf("[xhci] slot %u: GET_DESCRIPTOR(config,full) failed\n", slot);
        pmm_free(desc_phys, 1);
        pmm_free((void *)in_ctx_phys, 1);
        goto fail_ep0;
    }

    //walk descriptors collecting all HID interfaces and their interrupt IN endpoints
    typedef struct {
        uint8  iface;
        uint8  iface_sub;
        uint8  iface_proto;
        uint8  ep_addr;
        uint8  ep_dci;
        uint16 ep_mps;
        uint8  ep_ivl;
        uint16 report_desc_len;
    } xhci_hid_cand_t;

    xhci_hid_cand_t hid_cands[XHCI_MAX_HID_EPS];
    memset(hid_cands, 0, sizeof(hid_cands));
    uint8 hid_cand_count = 0;

    uint8 *p   = (uint8 *)desc_virt;
    uint8 *end = p + total_len;
    bool   cur_alt_zero = true;
    uint8  cur_iface = 0xFF;
    uint8  cur_iface_class = 0;
    uint8  cur_iface_sub   = 0;
    uint8  cur_iface_proto = 0;
    uint16 cur_report_desc_len = 0;
    bool   cur_iface_claimed = false;

    while (p < end && p[0] >= 2) {
        uint8 dlen  = p[0];
        uint8 dtype = p[1];
        if (p + dlen > end) break;

        if (dtype == USB_DESC_INTERFACE && dlen >= sizeof(usb_iface_desc_t)) {
            usb_iface_desc_t *id = (usb_iface_desc_t *)p;
            cur_alt_zero        = (id->bAlternateSetting == 0);
            cur_iface           = id->bInterfaceNumber;
            cur_iface_class     = id->bInterfaceClass;
            cur_iface_sub       = id->bInterfaceSubClass;
            cur_iface_proto     = id->bInterfaceProtocol;
            cur_report_desc_len = 0;
            cur_iface_claimed   = false;
        } else if (dtype == USB_DESC_HID && cur_alt_zero &&
                   cur_iface_class == USB_CLASS_HID &&
                   dlen >= sizeof(usb_hid_desc_t)) {
            usb_hid_desc_t *hd = (usb_hid_desc_t *)p;
            uint16 rdesc_len = 0;
            const uint8 *opt = p + 6;
            for (uint8 i = 0; i < hd->bNumDescriptors; i++) {
                if ((opt + (uint32)i * 3U + 3U) > p + dlen) break;
                uint8  dt = opt[i * 3U];
                uint16 dl = (uint16)opt[i * 3U + 1U] | ((uint16)opt[i * 3U + 2U] << 8);
                if (dt == USB_DESC_HID_REPORT) {
                    rdesc_len = dl;
                    break;
                }
            }
            if (rdesc_len == 0 && hd->bDescriptorType2 == USB_DESC_HID_REPORT) {
                rdesc_len = hd->wDescriptorLength;
            }
            cur_report_desc_len = rdesc_len;
        } else if (dtype == USB_DESC_ENDPOINT && cur_alt_zero &&
                   cur_iface_class == USB_CLASS_HID && !cur_iface_claimed &&
                   dlen >= sizeof(usb_ep_desc_t)) {
            usb_ep_desc_t *ed = (usb_ep_desc_t *)p;
            bool  is_in = USB_EP_IS_IN(ed->bEndpointAddress);
            uint8 xtype = ed->bmAttributes & 0x03;

            if (is_in && xtype == USB_EP_XFER_INTR) {
                uint8 dci = EP_ADDR_TO_DCI(ed->bEndpointAddress);
                if (dci >= 2 && dci <= XHCI_MAX_EP) {
                    if (hid_cand_count < XHCI_MAX_HID_EPS) {
                        uint16 mps = ed->wMaxPacketSize & 0x7FFU;
                        if (mps == 0) mps = 8U;
                        xhci_hid_cand_t *hc = &hid_cands[hid_cand_count++];
                        hc->iface           = cur_iface;
                        hc->iface_sub       = cur_iface_sub;
                        hc->iface_proto     = cur_iface_proto;
                        hc->ep_addr         = ed->bEndpointAddress;
                        hc->ep_dci          = dci;
                        hc->ep_mps          = mps;
                        hc->ep_ivl          = ed->bInterval;
                        hc->report_desc_len = cur_report_desc_len;
                    }
                    cur_iface_claimed = true;
                } else {
                    printf("[xhci] slot %u: ignoring HID EP 0x%02X with out-of-range DCI %u\n",
                           slot, ed->bEndpointAddress, dci);
                }
            }
        }

        p += dlen;
    }

    //set configuration
    cc = xhci_set_config(c, dev, cfg_val);
    if (cc != TRB_CC_SUCCESS) {
        printf("[xhci] slot %u: SET_CONFIG failed (cc=%d)\n", slot, cc);
        pmm_free(desc_phys, 1);
        pmm_free((void *)in_ctx_phys, 1);
        goto fail_ep0;
    }

    //fetch and parse HID report descriptors for each candidate HID endpoint
    void *report_phys = NULL;
    if (hid_cand_count > 0) {
        report_phys = xhci_dma_alloc(c, 1);
    }

    uint8 hid_cand_ep_addrs[XHCI_MAX_HID_EPS] = {0};

    for (uint8 ci = 0; ci < hid_cand_count; ci++) {
        xhci_hid_cand_t *hc = &hid_cands[ci];
        uint8 boot_hint = 0;
        if (hc->iface_sub == USB_HID_SUBCLASS_BOOT &&
            (hc->iface_proto == USB_HID_PROTO_KEYBOARD ||
             hc->iface_proto == USB_HID_PROTO_MOUSE)) {
            boot_hint = hc->iface_proto;
        }

        hid_device_state_t parsed_state;
        hid_state_init(&parsed_state, boot_hint);

        bool parsed = false;
        if (report_phys && hc->report_desc_len > 0) {
            void *report_virt = P2V(report_phys);
            uint16 fetch_len = hc->report_desc_len;
            if (fetch_len > PAGE_SIZE) fetch_len = PAGE_SIZE;
            memset(report_virt, 0, PAGE_SIZE);

            cc = xhci_get_hid_report_descriptor(c, dev, hc->iface, report_virt,
                                                 (uintptr)report_phys, fetch_len);
            if (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) {
                parsed = hid_state_parse_descriptor(&parsed_state, report_virt, fetch_len);
            }
        }

        if (!parsed && boot_hint == 0) {
            continue;
        }

        uint8 primary_proto = parsed
            ? (parsed_state.has_mouse ? HID_PROTO_MOUSE : HID_PROTO_KEYBOARD)
            : boot_hint;

        if (ring_alloc(c, &dev->ep_ring[hc->ep_dci - 1], XHCI_TR_RING_SIZE,
                       xhci_has_quirk(c, XHCI_QUIRK_LINK_TRB_CHAIN)) < 0) {
            continue;
        }
        dev->ep_ring_ok[hc->ep_dci - 1] = true;

        void *hid_phys = xhci_dma_alloc(c, 1);
        if (!hid_phys) {
            ring_free(&dev->ep_ring[hc->ep_dci - 1]);
            dev->ep_ring_ok[hc->ep_dci - 1] = false;
            continue;
        }

        uint8 hidx = dev->hid_ep_count++;
        xhci_hid_ep_t *hep = &dev->hid_eps[hidx];
        hep->active          = true;
        hep->proto           = primary_proto;
        hep->iface           = hc->iface;
        hep->iface_sub       = hc->iface_sub;
        hep->ep_dci          = hc->ep_dci;
        hep->ep_mps          = hc->ep_mps;
        hep->interval        = hc->ep_ivl;
        hep->report_desc_len = hc->report_desc_len;
        hep->intr_queued     = false;
        hep->recovering      = false;
        hep->buf_phys        = hid_phys;
        hep->buf             = P2V(hid_phys);
        memset(hep->buf, 0, PAGE_SIZE);
        hep->state           = parsed_state;
        hid_cand_ep_addrs[hidx] = hc->ep_addr;
    }

    if (report_phys) {
        pmm_free(report_phys, 1);
    }

    if (dev->hid_ep_count > 0) {
        memset(in_ctx, 0, PAGE_SIZE);
        build_config_hid_ctxs(c, dev, in_ctx);

        cc = cmd_configure_ep(c, (uint8)slot, in_ctx_phys);
        if (cc != TRB_CC_SUCCESS) {
            printf("[xhci] slot %u: Configure Endpoint failed (cc=%d)\n", slot, cc);
            for (uint8 i = 0; i < dev->hid_ep_count; i++) {
                if (dev->hid_eps[i].buf_phys) {
                    pmm_free(dev->hid_eps[i].buf_phys, 1);
                    dev->hid_eps[i].buf_phys = NULL;
                    dev->hid_eps[i].buf = NULL;
                }
                dev->hid_eps[i].active = false;
            }
            dev->hid_ep_count = 0;
            goto skip_hid;
        }

        dev->is_hid = true;

        //select exact HID protocol BEFORE queueing interrupt IN transfers so device
        //reports always match the active parser mode (Report vs Boot)
        for (uint8 i = 0; i < dev->hid_ep_count; i++) {
            xhci_hid_ep_t *hep = &dev->hid_eps[i];
            if (hep->iface_sub == USB_HID_SUBCLASS_BOOT) {
                uint8 proto_mode = hep->state.use_boot_protocol ? 0 : 1;
                (void)xhci_hid_set_protocol(c, dev, hep->iface, proto_mode);
                (void)xhci_hid_set_idle(c, dev, hep->iface, 0);
            }

            const char *kind = (hep->state.has_kbd && hep->state.has_mouse) ? "combo kbd+mouse"
                : (hep->proto == HID_PROTO_KEYBOARD ? "keyboard" : "mouse");
            printf("[xhci] slot %u: HID %s (iface %u EP 0x%02X DCI %u mps %u ivl %u, %s)\n",
                   slot, kind, hep->iface, hid_cand_ep_addrs[i],
                   hep->ep_dci, hep->ep_mps, hep->interval,
                   hep->state.use_boot_protocol ? "boot" : "report");

            irq_state_t fl = spinlock_irq_acquire(&c->evt_lock);
            xhci_queue_intr(c, dev, i);
            spinlock_irq_release(&c->evt_lock, fl);
        }
    }

skip_hid:
    pmm_free(desc_phys, 1);
    pmm_free((void *)in_ctx_phys, 1);
    return;

fail_ep0:
    xhci_cleanup_device(c, (uint8)slot);
    return;
fail_ctx:
    xhci_cleanup_device(c, (uint8)slot);
    return;
fail_slot:
    xhci_cleanup_device(c, (uint8)slot);
}

static void xhci_scan_ports(xhci_ctrl_t *c) {
    for (uint8 i = 0; i < c->max_ports; i++) {
        uint32 portsc = op_read32(c, XHCI_PORTSC(i));
        uint8  speed  = (portsc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT;

        if (!(portsc & PORTSC_CCS)) continue;   //nothing connected
        if (!(portsc & PORTSC_PP))  continue;   //port not powered

        //reset the port to bring it to the Enabled state
        if (xhci_port_reset(c, i, speed) < 0) continue;

        portsc = op_read32(c, XHCI_PORTSC(i));
        bool is_superspeed = (speed == USB_SPEED_SS || speed == USB_SPEED_SSP);
        uint32 pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;
        if (!(portsc & PORTSC_PED) && !(is_superspeed && pls == PORTSC_PLS_U0)) {
            if (xhci_port_polling_recovery(c, i)) {
                portsc = op_read32(c, XHCI_PORTSC(i));
                pls = (portsc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT;
                if (portsc & PORTSC_PED || (is_superspeed && pls == PORTSC_PLS_U0)) {
                    xhci_enumerate_device(c, i);
                    continue;
                }
            }

            printf("[xhci] port %u: not enabled after reset (portsc=0x%08X ccs=%u ped=%u pp=%u pls=%u prc=%u)\n",
                   i, portsc,
                   !!(portsc & PORTSC_CCS),
                   !!(portsc & PORTSC_PED),
                   !!(portsc & PORTSC_PP),
                   pls,
                   !!(portsc & PORTSC_PRC));
            continue;
        }

        xhci_enumerate_device(c, i);
    }
}

//public IRQ entry point
void xhci_irq(void) {
    static bool hse_reported = false;
    static uint32 hid_recovery_count = 0;
    xhci_ctrl_t *ctrls[XHCI_MAX_CTRLS];
    uint32 count = 0;

    irq_state_t flags = spinlock_irq_acquire(&g_ctrl_lock);
    count = g_ctrl_count;
    if (count > XHCI_MAX_CTRLS) count = XHCI_MAX_CTRLS;
    for (uint32 i = 0; i < count; i++) {
        ctrls[i] = g_ctrls[i];
    }
    spinlock_irq_release(&g_ctrl_lock, flags);

    for (uint32 i = 0; i < count; i++) {
        xhci_ctrl_t *c = ctrls[i];
        if (!c) continue;

        __atomic_add_fetch(&c->irq_count, 1, __ATOMIC_RELAXED);
        uint32 sts = op_read32(c, XHCI_OP_USBSTS);

        if ((sts & USBSTS_HSE) && !hse_reported) {
            printf("[xhci] host system error! USBSTS=0x%08X\n", sts);
            hse_reported = true;
        }

        //we are already on the xHCI MSI vector; always drain events
        //some controllers/VMs can present valid TRBs even when USBSTS bits are
        //momentarily clear by the time software reads them
        xhci_process_events(c);
        if (__atomic_exchange_n(&c->hid_recovery_needed, false, __ATOMIC_ACQ_REL)) {
            hid_recovery_count++;
            if (hid_recovery_count <= 16) {
                printf("[xhci] HID endpoint recovery pass %u\n", hid_recovery_count);
            }
            xhci_recover_hid_endpoints(c);
        }
    }
}

//controller initialisation
static void xhci_init_ctrl(pci_device_t *pci) {
    if (g_ctrl_count >= XHCI_MAX_CTRLS) return;

    printf("[xhci] stage 0: init_ctrl enter for %04X:%04X\n",
           pci->vendor_id, pci->device_id);

    xhci_ctrl_t *c = kzalloc(sizeof(xhci_ctrl_t));
    if (!c) return;

    c->pci = pci;
    xhci_apply_pci_quirks(c, pci);
    printf("[xhci] stage 1: quirks applied\n");
    xhci_intel_route_ports_to_xhci(c);
    if (pci->vendor_id == 0x1033 && pci->device_id == 0x0194) {
        pci_disable_link_power_management(pci);
    }
    if (xhci_has_quirk(c, XHCI_QUIRK_RENESAS_FW_LOAD)) {
        (void)xhci_renesas_fw_load(pci);
    }
    pci_enable_mmio(pci);
    pci_enable_bus_master(pci);
    printf("[xhci] stage 2: pci enabled\n");

    //map BAR0 (may be 64-bit)
    uint64 bar_phys = pci->bar[0].addr;
    uint64 bar_size = pci->bar[0].size;
    if (bar_size == 0) bar_size = 0x10000;

    uint32 pages = (uint32)((bar_size + PAGE_SIZE - 1) / PAGE_SIZE);
    c->cap_base  = (void *)P2V(bar_phys);
    vmm_kernel_map((uintptr)c->cap_base, bar_phys, pages,
                   MMU_FLAG_WRITE | MMU_FLAG_NOCACHE);
    printf("[xhci] stage 3: BAR mapped\n");

    printf("[xhci] BAR0 phys=0x%llX virt=%p size=%llu\n",
           (unsigned long long)bar_phys, c->cap_base,
           (unsigned long long)bar_size);

    //read capability registers
    uint32 cap0      = cap_read32(c, 0);
    uint8  caplength  = (uint8)(cap0 & 0xFF);
    c->hci_ver        = (uint16)(cap0 >> 16);

    uint32 hcsparams1 = cap_read32(c, XHCI_CAP_HCSPARAMS1);
    uint32 hcsparams2 = cap_read32(c, XHCI_CAP_HCSPARAMS2);
    uint32 hccparams1 = cap_read32(c, XHCI_CAP_HCCPARAMS1);
    uint32 dboff      = cap_read32(c, XHCI_CAP_DBOFF) & ~0x3U;
    uint32 rtsoff     = cap_read32(c, XHCI_CAP_RTSOFF) & ~0x1FU;

    c->op_base  = (uint8 *)c->cap_base + caplength;
    c->rt_base  = (uint8 *)c->cap_base + rtsoff;
    c->db_base  = (uint32 *)((uint8 *)c->cap_base + dboff);

    uint32 pagesize = op_read32(c, XHCI_OP_PAGESIZE);
    c->ctx_size  = (hccparams1 & HCCPARAMS1_CSZ) ? 64 : 32;
    c->max_ports = (uint8)HCSPARAMS1_MAX_PORTS(hcsparams1);
    c->max_slots = (uint8)HCSPARAMS1_MAX_SLOTS(hcsparams1);
    c->scratchpad_count = (uint16)HCSPARAMS2_MAX_SCRATCHPAD(hcsparams2);
    c->dma32_only = xhci_has_quirk(c, XHCI_QUIRK_NO_64BIT_SUPPORT) ||
                    !(hccparams1 & HCCPARAMS1_AC64);
    if (c->max_slots > XHCI_MAX_SLOTS) c->max_slots = XHCI_MAX_SLOTS;

    printf("[xhci] version 0x%04X ctx_size=%u max_ports=%u max_slots=%u scratchpads=%u dma32=%u\n",
           c->hci_ver, c->ctx_size, c->max_ports, c->max_slots,
           c->scratchpad_count, c->dma32_only ? 1 : 0);
    xhci_decode_supported_protocols(c, hccparams1);
    printf("[xhci] stage 4: capability decode done\n");

    if (!(pagesize & 0x1)) {
        printf("[xhci] ERR: controller does not advertise 4K page support (PAGESIZE=0x%08X)\n",
               pagesize);
        kfree(c);
        return;
    }

    xhci_apply_stability_quirks(c);
    printf("[xhci] stage 5: before BIOS handoff\n");
    xhci_claim_bios_ownership(c, hccparams1);
    printf("[xhci] stage 6: after BIOS handoff\n");

    //wait for controller not ready to clear (up to 1 s)
    for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
        if (!(op_read32(c, XHCI_OP_USBSTS) & USBSTS_CNR)) break;
        sleep(1);
    }
    printf("[xhci] stage 7: controller ready wait done (USBSTS=0x%08X)\n",
           op_read32(c, XHCI_OP_USBSTS));

    //stop controller if running
    uint32 cmd = op_read32(c, XHCI_OP_USBCMD);
    if (cmd & USBCMD_RUN) {
        op_write32(c, XHCI_OP_USBCMD, cmd & ~USBCMD_RUN);
        for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
            if (op_read32(c, XHCI_OP_USBSTS) & USBSTS_HCH) break;
            sleep(1);
        }
    }
    printf("[xhci] stage 8: controller stop done (USBCMD=0x%08X USBSTS=0x%08X)\n",
           op_read32(c, XHCI_OP_USBCMD), op_read32(c, XHCI_OP_USBSTS));

    xhci_zero_64b_regs_quirk(c, HCSPARAMS1_MAX_INTRS(hcsparams1));

    //reset the controller
    op_write32(c, XHCI_OP_USBCMD, USBCMD_HCRST);
    for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
        if (!(op_read32(c, XHCI_OP_USBCMD) & USBCMD_HCRST) &&
            !(op_read32(c, XHCI_OP_USBSTS) & USBSTS_CNR))
            break;
        sleep(1);
    }
    printf("[xhci] reset complete\n");
    printf("[xhci] stage 9: reset done (USBCMD=0x%08X USBSTS=0x%08X)\n",
           op_read32(c, XHCI_OP_USBCMD), op_read32(c, XHCI_OP_USBSTS));

    //DCBAA
    void *dcbaa_phys = xhci_dma_alloc(c, 1);
    if (!dcbaa_phys) { kfree(c); return; }
    c->dcbaa      = (uint64 *)P2V(dcbaa_phys);
    c->dcbaa_phys = (uintptr)dcbaa_phys;
    memset(c->dcbaa, 0, PAGE_SIZE);
    printf("[xhci] stage 10: dcbaa allocated phys=0x%llX\n",
           (unsigned long long)c->dcbaa_phys);

    if (c->scratchpad_count > 0) {
        uint32 sp_array_bytes = (uint32)c->scratchpad_count * (uint32)sizeof(uint64);
        uint32 sp_array_pages = (sp_array_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        if (sp_array_pages == 0) sp_array_pages = 1;

        void *sp_array_phys = xhci_dma_alloc(c, sp_array_pages);
        if (!sp_array_phys) {
            xhci_free_controller_resources(c);
            kfree(c);
            return;
        }

        c->scratchpad_array = (uint64 *)P2V(sp_array_phys);
        c->scratchpad_array_phys = (uintptr)sp_array_phys;
        memset(c->scratchpad_array, 0, sp_array_pages * PAGE_SIZE);

        c->scratchpad_pages = kzalloc((size)c->scratchpad_count * sizeof(uintptr));
        if (!c->scratchpad_pages) {
            xhci_free_controller_resources(c);
            kfree(c);
            return;
        }

        for (uint16 i = 0; i < c->scratchpad_count; i++) {
            void *sp_phys = xhci_dma_alloc(c, 1);
            if (!sp_phys) {
                xhci_free_controller_resources(c);
                kfree(c);
                return;
            }
            c->scratchpad_pages[i] = (uintptr)sp_phys;
            c->scratchpad_array[i] = (uint64)(uintptr)sp_phys;
            memset(P2V(sp_phys), 0, PAGE_SIZE);
        }

        c->dcbaa[0] = (uint64)c->scratchpad_array_phys;
    }

    op_write64(c, XHCI_OP_DCBAAP, c->dcbaa_phys);
    printf("[xhci] stage 11: dcbaap programmed\n");

    //command ring
    spinlock_irq_init(&c->cmd_lock);
    spinlock_irq_init(&c->evt_lock);
    if (ring_alloc(c, &c->cmd_ring, XHCI_CMD_RING_SIZE,
                   xhci_has_quirk(c, XHCI_QUIRK_LINK_TRB_CHAIN)) < 0) {
        xhci_free_controller_resources(c);
        kfree(c);
        return;
    }
    //CRCR: physical base of command ring | RCS (ring cycle state = initial PCS = 1)
    op_write64(c, XHCI_OP_CRCR, c->cmd_ring.phys | CRCR_RCS);
    printf("[xhci] stage 12: command ring ready phys=0x%llX\n",
           (unsigned long long)c->cmd_ring.phys);

    //event ring
    uint32 evt_bytes = XHCI_EVT_RING_SIZE * (uint32)sizeof(xhci_trb_t);
    uint32 evt_pages = (evt_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    void *evt_phys = xhci_dma_alloc(c, evt_pages);
    if (!evt_phys) {
        xhci_free_controller_resources(c);
        kfree(c);
        return;
    }
    c->evt_ring      = (xhci_trb_t *)P2V(evt_phys);
    c->evt_ring_phys = (uintptr)evt_phys;
    memset(c->evt_ring, 0, evt_pages * PAGE_SIZE);
    c->evt_deq = 0;
    c->evt_ccs = 1;
    printf("[xhci] stage 13: event ring ready phys=0x%llX pages=%u\n",
           (unsigned long long)c->evt_ring_phys, evt_pages);

    //event ring segment table (ERST) - single segment
    void *erst_phys = xhci_dma_alloc(c, 1);
    if (!erst_phys) {
        xhci_free_controller_resources(c);
        kfree(c);
        return;
    }
    c->erst      = (xhci_erst_entry_t *)P2V(erst_phys);
    c->erst_phys = (uintptr)erst_phys;
    memset(c->erst, 0, PAGE_SIZE);
    c->erst[0].base = c->evt_ring_phys;
    c->erst[0].size = XHCI_EVT_RING_SIZE;
    arch_wmb();
    printf("[xhci] stage 14: ERST ready phys=0x%llX\n",
           (unsigned long long)c->erst_phys);

    //program interrupter 0
    rt_write32(c, XHCI_RT_ERSTSZ(0), 1);
    rt_write64(c, XHCI_RT_ERSTBA(0), c->erst_phys);
    rt_write64(c, XHCI_RT_ERDP(0),   c->evt_ring_phys | ERDP_EHB);
    //keep moderation small under mixed keyboard+mouse spam so completions
    //are drained before event-ring pressure builds.
    //IMOD units are 250ns, so 1000 == 250us
    rt_write32(c, XHCI_RT_IMOD(0), 1000);

    //enable interrupter 0 (IE bit)
    rt_write32(c, XHCI_RT_IMAN(0), IMAN_IE | IMAN_IP);
    printf("[xhci] stage 15: interrupter programmed\n");

    //max slots
    op_write32(c, XHCI_OP_CONFIG, CONFIG_MAX_SLOTS_EN(c->max_slots));

    //interrupts
    if (xhci_enable_interrupts(c) < 0) {
        //some early controllers either lack MSI-X or have broken MSI delivery,
        //command paths already poll while waiting but HID interrupt endpoints
        //need a event-ring drain too or input dies after enumeration
        c->event_polling = true;
        printf("[xhci] MSI/MSI-X unavailable - using event polling\n");
    }
    printf("[xhci] stage 16: interrupt setup done\n");

    //start controller
    op_write32(c, XHCI_OP_USBCMD, USBCMD_RUN | USBCMD_INTE | USBCMD_HSEE);
    for (uint32 elapsed = 0; elapsed < 1000; elapsed++) {
        if (!(op_read32(c, XHCI_OP_USBSTS) & USBSTS_HCH)) break;
        sleep(1);
    }

    if (op_read32(c, XHCI_OP_USBSTS) & USBSTS_HCH) {
        printf("[xhci] ERR: controller failed to start\n");
        xhci_free_controller_resources(c);
        kfree(c); return;
    }

    //register controller before testing IRQ delivery so xhci_irq() can see it
    irq_state_t ctrl_flags = spinlock_irq_acquire(&g_ctrl_lock);
    uint32 ctrl_slot = g_ctrl_count;
    if (g_ctrl_count < XHCI_MAX_CTRLS) {
        g_ctrl_bar[g_ctrl_count] = bar_phys;
        g_ctrls[g_ctrl_count++]  = c;
    }
    spinlock_irq_release(&g_ctrl_lock, ctrl_flags);

    //verify that MSI/MSI-X interrupts actually invoke xhci_irq() instead of
    //letting boot-time command polling mask broken IRQ routing until after init
    if (!c->event_polling) {
        uint64 irq_before = __atomic_load_n(&c->irq_count, __ATOMIC_ACQUIRE);

        irq_state_t fl = spinlock_irq_acquire(&c->cmd_lock);
        c->cmd_done = 0;
        c->cmd_slot = 0;
        c->last_cmd_phys = ring_enqueue(&c->cmd_ring, 0, 0,
                                        (TRB_TYPE_NOOP_CMD << TRB_TYPE_SHIFT));
        db_ring(c, 0, 0);
        spinlock_irq_release(&c->cmd_lock, fl);

        for (uint32 elapsed = 0; elapsed < 50; elapsed++) {
            if (c->cmd_done &&
                __atomic_load_n(&c->irq_count, __ATOMIC_ACQUIRE) > irq_before) {
                break;
            }
            sleep(1);
        }

        if (!c->cmd_done ||
            __atomic_load_n(&c->irq_count, __ATOMIC_ACQUIRE) == irq_before) {
            for (uint32 elapsed = 0; elapsed < 50 && !c->cmd_done; elapsed++) {
                xhci_poll_pending_hid(c);
                sleep(1);
            }
            c->event_polling = true;
            printf("[xhci] IRQ delivery unverified (irq_count=%llu cmd_done=%d) - using event polling fallback\n",
                   (unsigned long long)c->irq_count, c->cmd_done);
        } else {
            printf("[xhci] IRQ delivery verified (irq_count=%llu)\n",
                   (unsigned long long)c->irq_count);
        }
    }

    if (c->event_polling) {
        process_t *kernel = process_get_kernel();
        thread_t *poll_thread = kernel ? thread_create(kernel, xhci_event_poll_worker, c) : NULL;
        if (poll_thread) {
            sched_add(poll_thread);
            printf("[xhci] event polling fallback enabled\n");
        } else {
            printf("[xhci] ERR: event polling fallback unavailable\n");
            ctrl_flags = spinlock_irq_acquire(&g_ctrl_lock);
            if (ctrl_slot < g_ctrl_count && g_ctrls[ctrl_slot] == c) {
                for (uint32 j = ctrl_slot; j + 1 < g_ctrl_count; j++) {
                    g_ctrls[j] = g_ctrls[j + 1];
                    g_ctrl_bar[j] = g_ctrl_bar[j + 1];
                }
                g_ctrl_count--;
            }
            spinlock_irq_release(&g_ctrl_lock, ctrl_flags);
            if (!xhci_stop_controller(c)) {
                printf("[xhci] ERR: controller failed to halt; leaving DMA rings allocated\n");
                return;
            }
            xhci_free_controller_resources(c);
            kfree(c);
            return;
        }
    }

    printf("[xhci] controller running\n");
    printf("[xhci] stage 17: controller running\n");

    if (!xhci_has_quirk(c, XHCI_QUIRK_RENESAS_FW_LOAD)) {
        xhci_nec_get_fw(c);
    }

    //settling delay, gives the controller time to complete port detection
    sleep(100);

    //scan ports and enumerate attached devices
    xhci_scan_ports(c);
}

//driver entry point
void xhci_init(void) {
    printf("[xhci] controller bring-up deferred until scheduler is running\n");
}

static void xhci_scan_controllers(void) {
    pci_device_t *pdev = pci_get_devices();
    while (pdev) {
        //USB xHCI: class 0x0C, subclass 0x03, prog-if 0x30
        if (pdev->class_code == 0x0C &&
            pdev->subclass   == 0x03 &&
            pdev->prog_if    == 0x30) {

            //skip if we already own a controller at this BAR0 address
            //the PCI device list can contain duplicate entries for the same
            //physical device (pre-existing PCI scanner quirk with multifunction
            //devices), which would cause a double reset + double init
            uint64 bar0 = pdev->bar[0].addr;
            bool already_init = false;
            irq_state_t flags = spinlock_irq_acquire(&g_ctrl_lock);
            for (uint32 i = 0; i < g_ctrl_count; i++) {
                if (g_ctrl_bar[i] == bar0) {
                    already_init = true;
                    break;
                }
            }
            spinlock_irq_release(&g_ctrl_lock, flags);

            if (already_init) {
                printf("[xhci] skipping duplicate controller at BAR0=0x%llX\n",
                       (unsigned long long)bar0);
                pdev = pdev->next;
                continue;
            }

            printf("[xhci] found controller %04X:%04X at %02X:%02X.%X\n",
                   pdev->vendor_id, pdev->device_id,
                   pdev->bus, pdev->dev, pdev->func);
            xhci_init_ctrl(pdev);
        }
        pdev = pdev->next;
    }
}

static void xhci_event_poll_worker(void *arg) {
    xhci_ctrl_t *c = (xhci_ctrl_t *)arg;
    uint32 hid_recovery_count = 0;

    //fallback for controllers where interrupt delivery is unreliable
    //keep the same event/recovery path as xhci_irq so polling and MSI behavior
    //stay identical apart from how the drain is triggered
    while (c && c->event_polling) {
        //skip uncached IMAN/USBSTS/ERDP MMIO traffic unless an event TRB is actually ready
        xhci_trb_t *trb = &c->evt_ring[c->evt_deq];
        uint32 expected_c = c->evt_ccs ? TRB_C : 0U;
        if ((__atomic_load_n(&trb->control, __ATOMIC_ACQUIRE) & TRB_C) == expected_c) {
            xhci_process_events(c);
        }
        if (__atomic_exchange_n(&c->hid_recovery_needed, false, __ATOMIC_ACQ_REL)) {
            hid_recovery_count++;
            if (hid_recovery_count <= 16) {
                printf("[xhci] HID endpoint recovery pass %u\n", hid_recovery_count);
            }
            xhci_recover_hid_endpoints(c);
        }
        sleep(1);
    }
}

static void xhci_boot_worker(void *arg) {
    (void)arg;

    printf("[xhci] boot worker: scanning controllers\n");
    xhci_scan_controllers();
    printf("[xhci] boot worker: scan complete\n");
}

void xhci_start(void) {
    irq_state_t flags = spinlock_irq_acquire(&g_ctrl_lock);
    if (g_xhci_boot_started) {
        spinlock_irq_release(&g_ctrl_lock, flags);
        return;
    }
    g_xhci_boot_started = true;
    spinlock_irq_release(&g_ctrl_lock, flags);

    process_t *kernel = process_get_kernel();
    if (!kernel) {
        printf("[xhci] failed to get kernel process for deferred bring-up\n");
        xhci_boot_worker(NULL);
        return;
    }

    thread_t *thread = thread_create(kernel, xhci_boot_worker, NULL);
    if (!thread) {
        printf("[xhci] failed to create deferred bring-up thread\n");
        xhci_boot_worker(NULL);
        return;
    }

    sched_add(thread);
    printf("[xhci] deferred bring-up thread scheduled\n");
}

DECLARE_DRIVER(xhci_init, INIT_LEVEL_DEVICE);
