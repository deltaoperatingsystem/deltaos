#include <arch/fpu.h>
#include <arch/cpu.h>
#include <arch/percpu.h>
#include <lib/string.h>
#include <proc/thread.h>

extern void arch_fpu_init_hw(void);
extern void arch_fpu_save_raw(void *state);
extern void arch_fpu_restore_raw(const void *state);
extern void arch_fpu_xsave_raw(void *state);
extern void arch_fpu_xsaveopt_raw(void *state);
extern void arch_fpu_xrstor_raw(const void *state);

static arch_fpu_state_t arch_fpu_default_state;
static bool arch_has_xsave = false;
static bool arch_has_xsaveopt = false;
static bool arch_fpu_default_ready = false;

static inline void arch_fpu_clear_ts(void) {
    __asm__ volatile ("clts" ::: "memory");
}

static inline void arch_fpu_enable_osxsave(void) {
    uint64 cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 18); //CR4.OSXSAVE
    __asm__ volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");

    //XCR0 = x87 (bit 0) | SSE (bit 1)
    uint32 eax = 3, edx = 0, ecx = 0;
    __asm__ volatile ("xsetbv" :: "a"(eax), "d"(edx), "c"(ecx) : "memory");
}

void arch_fpu_init(void) {
    arch_fpu_clear_ts();

    uint32 eax = 0, ebx = 0, ecx = 0, edx = 0;
    arch_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    if (ecx & (1u << 26)) {
        arch_fpu_enable_osxsave();
        arch_has_xsave = true;
        arch_cpuid(0x0D, 1, &eax, &ebx, &ecx, &edx);
        if (eax & (1u << 0)) {
            arch_has_xsaveopt = true;
        }
    }

    arch_fpu_init_hw();
    if ((percpu_get() && percpu_get()->cpu_index == 0) ||
        !__atomic_load_n(&arch_fpu_default_ready, __ATOMIC_ACQUIRE)) {
        memset(&arch_fpu_default_state, 0, sizeof(arch_fpu_default_state));
        arch_fpu_save(&arch_fpu_default_state);
        __atomic_store_n(&arch_fpu_default_ready, true, __ATOMIC_RELEASE);
    }
}

void arch_fpu_init_thread(arch_fpu_state_t *state) {
    //eager FPU lazily loads arch_fpu_default_state on first schedule when !fpu_used
    (void)state;
}

void arch_fpu_save(arch_fpu_state_t *state) {
    if (!state) return;
    if (arch_has_xsaveopt) {
        arch_fpu_xsaveopt_raw(state);
    } else if (arch_has_xsave) {
        arch_fpu_xsave_raw(state);
    } else {
        arch_fpu_save_raw(state);
    }
}

void arch_fpu_restore(const arch_fpu_state_t *state) {
    if (!state) return;
    if (arch_has_xsave) {
        arch_fpu_xrstor_raw(state);
    } else {
        arch_fpu_restore_raw(state);
    }
}

void arch_fpu_activate_thread(struct thread *thread) {
    percpu_t *cpu = percpu_get();
    if (!cpu || !thread) return;

    thread_t *prev = (thread_t *)cpu->fpu_owner;
    if (prev == thread) return;

    if (prev) {
        arch_fpu_save(&prev->fpu_state);
        prev->fpu_used = 1;
    }

    if (thread->fpu_used) {
        arch_fpu_restore(&thread->fpu_state);
    } else {
        arch_fpu_restore(&arch_fpu_default_state);
        thread->fpu_used = 1;
    }

    cpu->fpu_owner = thread;
}

void arch_fpu_thread_exit(struct thread *thread) {
    percpu_t *cpu = percpu_get();
    if (!cpu || !thread) return;

    if (cpu->fpu_owner == thread) {
        cpu->fpu_owner = NULL;
    }
}

int arch_fpu_handle_device_not_available(void) {
    percpu_t *cpu = percpu_get();
    thread_t *current = thread_current();

    if (!cpu || !current) {
        return -1;
    }

    arch_fpu_clear_ts();

    if (cpu->fpu_owner == current) {
        return 0;
    }

    if (cpu->fpu_owner) {
        thread_t *owner = (thread_t *)cpu->fpu_owner;
        arch_fpu_save(&owner->fpu_state);
        owner->fpu_used = 1;
    }

    if (current->fpu_used) {
        arch_fpu_restore(&current->fpu_state);
    } else {
        arch_fpu_restore(&arch_fpu_default_state);
        current->fpu_used = 1;
    }

    cpu->fpu_owner = current;
    return 0;
}
