bits 64
section .text

%define PERCPU_KERNEL_RSP   0
%define PERCPU_USER_RSP     8
%define PERCPU_CURRENT      16
;thread->user_context offset keep in sync with proc/thread.h
%define THREAD_USER_CTX_OFFSET   224

;arch_context field offsets from kernel/arch/amd64/context.h
%define CTX_RBX     0
%define CTX_RBP     8
%define CTX_R12     16
%define CTX_R13     24
%define CTX_R14     32
%define CTX_R15     40
%define CTX_RIP     48
%define CTX_RSP     56
%define CTX_RFLAGS  64
%define CTX_CS      72
%define CTX_SS      80
%define CTX_RAX     88
%define CTX_RDI     96
%define CTX_RSI     104
%define CTX_RDX     112
%define CTX_R10     120
%define CTX_R8      128
%define CTX_R9      136
%define CTX_R11     144
%define CTX_RCX     152

%define USER_CS     0x23
%define USER_DS     0x1B

extern syscall_dispatch
extern proc_prepare_fast_syscall_return
extern proc_prepare_syscall_return
extern arch_return_to_usermode

global syscall_entry_simple
syscall_entry_simple:
    ;syscall enters with user rip in rcx, user rflags in r11, and IF=0 (IA32_FMASK)
    swapgs
    mov [gs:PERCPU_USER_RSP], rsp
    mov rsp, [gs:PERCPU_KERNEL_RSP]

    ;save syscall frame + caller/arg registers (user syscall stubs assume preserved)
    ;callee-saved rbx/rbp/r12-r15 are preserved automatically by C callees
    push qword [gs:PERCPU_USER_RSP] ;[rsp + 72] once retval is pushed
    push rcx                        ;[rsp + 64] user RIP
    push r11                        ;[rsp + 56] user RFLAGS
    push rdi                        ;[rsp + 48] arg1
    push rsi                        ;[rsp + 40] arg2
    push rdx                        ;[rsp + 32] arg3
    push r10                        ;[rsp + 24] arg4
    push r8                         ;[rsp + 16] arg5
    push r9                         ;[rsp + 8]  arg6

    ;shuffle syscall args to C calling convention
    ;syscall: rax=num, rdi=a1, rsi=a2, rdx=a3, r10=a4, r8=a5, r9=a6
    ;C call:  rdi=num, rsi=a1, rdx=a2, rcx=a3, r8=a4, r9=a5, [rsp+8]=a6
    push r9                 ;6th arg on stack (aligns RSP to 16 bytes before call)
    mov r9, r8              ;5th arg
    mov r8, r10             ;4th arg
    mov rcx, rdx            ;3rd arg
    mov rdx, rsi            ;2nd arg
    mov rsi, rdi            ;1st arg
    mov rdi, rax            ;syscall number

    sti                     ;enable interrupts for syscall duration
    call syscall_dispatch
    cli                     ;disable interrupts for return sequence

    add rsp, 8              ;pop 6th arg
    push rax                ;[rsp + 0] = syscall retval (stack aligned to 16 bytes)

    mov rdi, [gs:PERCPU_CURRENT]
    test rdi, rdi
    jz .fast_sysret

    call proc_prepare_fast_syscall_return
    test eax, eax
    jnz .slow_return

    ;ensure user RIP is canonical user-space before o64 sysret
    mov rdx, [rsp + 64]
    shr rdx, 47
    jnz .slow_return

.fast_sysret:
    pop rax                 ;syscall return value
    pop r9
    pop r8
    pop r10
    pop rdx
    pop rsi
    pop rdi
    pop r11                 ;user RFLAGS
    pop rcx                 ;user RIP
    pop rsp                 ;user RSP
    swapgs
    o64 sysret

.slow_return:
    ;eax == 2 means proc_event_return() already populated user_context
    cmp eax, 2
    je .skip_fill_ctx

    mov rcx, [gs:PERCPU_CURRENT]
    lea rcx, [rcx + THREAD_USER_CTX_OFFSET]
    mov qword [rcx + CTX_CS], USER_CS
    mov qword [rcx + CTX_SS], USER_DS

    ;callee-saved regs still hold their exact pre-syscall user values
    mov [rcx + CTX_RBX], rbx
    mov [rcx + CTX_RBP], rbp
    mov [rcx + CTX_R12], r12
    mov [rcx + CTX_R13], r13
    mov [rcx + CTX_R14], r14
    mov [rcx + CTX_R15], r15

    mov rax, [rsp + 0]
    mov [rcx + CTX_RAX], rax
    mov rax, [rsp + 8]
    mov [rcx + CTX_R9], rax
    mov rax, [rsp + 16]
    mov [rcx + CTX_R8], rax
    mov rax, [rsp + 24]
    mov [rcx + CTX_R10], rax
    mov rax, [rsp + 32]
    mov [rcx + CTX_RDX], rax
    mov rax, [rsp + 40]
    mov [rcx + CTX_RSI], rax
    mov rax, [rsp + 48]
    mov [rcx + CTX_RDI], rax
    mov rax, [rsp + 56]
    mov [rcx + CTX_RFLAGS], rax
    mov [rcx + CTX_R11], rax
    mov rax, [rsp + 64]
    mov [rcx + CTX_RIP], rax
    mov [rcx + CTX_RCX], rax
    mov rax, [rsp + 72]
    mov [rcx + CTX_RSP], rax

.skip_fill_ctx:
    mov rbx, [gs:PERCPU_CURRENT]
    mov rsi, [rsp + 0]      ;retval
    add rsp, 80             ;drop frame so kernel stack is clean & 16-byte aligned
    mov rdi, rbx
    call proc_prepare_syscall_return
    lea rdi, [rbx + THREAD_USER_CTX_OFFSET]
    jmp arch_return_to_usermode
