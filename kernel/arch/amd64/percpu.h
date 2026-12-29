#ifndef ARCH_AMD64_PERCPU_H
#define ARCH_AMD64_PERCPU_H

#include <arch/types.h>
#include <lib/spinlock.h>

struct thread;

//maximum number of CPUs supported (matches ACPI arrays)
#define MAX_CPUS 64

/*
 *per-CPU data structure for AMD64
 * 
 *accessed via GS segment after swapgs:
 *- kernel mode: GS points to this structure
 *- user mode: GS points to user-defined TLS
 * 
 *The syscall instruction uses swapgs to swap between user and kernel GS.
 */

//offsets for assembly access (must match struct layout)
#define PERCPU_KERNEL_RSP   0
#define PERCPU_USER_RSP     8
#define PERCPU_CURRENT      16
#define PERCPU_CURRENT_PROC 24
#define PERCPU_PREV         32
#define PERCPU_SELF         40
#define PERCPU_TSS          48
#define PERCPU_GDT          56
#define PERCPU_IST_STACK    64
#define PERCPU_RUN_Q_HEAD   72
#define PERCPU_RUN_Q_TAIL   80
#define PERCPU_IDLE         88
#define PERCPU_CPU_INDEX    96
#define PERCPU_APIC_ID      100
#define PERCPU_STARTED      104
#define PERCPU_TICKS        108

//forward declarations
struct tss;
struct gdt_entry;

typedef struct percpu {
    //0-47: core pointers
    uint64 kernel_rsp;      // 0: kernel stack pointer (top of kernel stack)
    uint64 user_rsp;        // 8: saved user stack pointer during syscall
    void *current_thread;   //16: current thread pointer
    void *current_process;  //24: current process pointer
    void *prev_thread;      //32: thread we just switched from (to be cleared)
    struct percpu *self;    //40: pointer to self (for accessing via GS)

    //48-71: arch pointers
    struct tss *tss;        //48: pointer to this CPU's TSS
    struct gdt_entry *gdt;  //56: ...
    void *ist_stack;        //64: ...

    //72-95: scheduler pointers
    struct thread *run_queue_head; //72
    struct thread *run_queue_tail; //80
    struct thread *idle_thread;    //88

    //96-111: counters and IDs
    uint32 cpu_index;       //96
    uint32 apic_id;         //100
    volatile uint32 started;//104
    uint32 tick_count;      //108
    volatile uint32 sched_running; //112: 1 if scheduler is active on this CPU
    volatile uint32 in_sched;      //116: 1 if currently inside a schedule operation
    volatile uint64 recovery_rip;           //120: RIP to jump to on fault during safe copy
    void *fpu_owner;                 //128: thread whose FP state is currently live on this CPU
    
    //136+: synchronisation
    spinlock_irq_t sched_lock;

    //TLB shootdown generation acked by this CPU (8-aligned for CAS)
    volatile uint64 tlb_gen;
    void *active_pagemap;
} __attribute__((aligned(64))) percpu_t;
_Static_assert(__alignof__(percpu_t) >= 64, "percpu must stay 64-byte cacheline aligned");
_Static_assert(sizeof(percpu_t) % 64 == 0, "percpu size must be a multiple of cacheline size");
_Static_assert(__builtin_offsetof(percpu_t, tlb_gen) % 8 == 0, "tlb_gen must stay 8-aligned for CAS");

//get pointer to current CPU's per-CPU data
static inline percpu_t *percpu_get(void) {
    percpu_t *cpu;
    __asm__ volatile ("mov %%gs:%c1, %0" : "=r"(cpu) : "i"(PERCPU_SELF));
    return cpu;
}

//get percpu by CPU index
percpu_t *percpu_get_by_index(uint32 index);

//initialize per-CPU data for the boot CPU
void percpu_init(void);

//initialize per-CPU data for an AP (called by AP after entering long mode)
void percpu_init_ap(uint32 cpu_index, uint32 apic_id);

//set kernel stack for syscalls (called on context switch to user thread)
void percpu_set_kernel_stack(void *stack_top);

//get number of CPUs detected
uint32 percpu_cpu_count(void);

#endif
