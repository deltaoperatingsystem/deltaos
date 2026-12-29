section .text
global mmu_copy_to_user
global mmu_copy_from_user
extern arch_has_erms

; Both copy routines must keep RSP unmodified and avoid callee-saved registers
; while recovery_rip is armed so a #PF jumping to mmu_user_access_fault can `ret`.

;int mmu_copy_to_user(void *dst, const void *src, size_t len, volatile uintptr_t *recovery_ptr, uintptr_t recovery_addr)
;int mmu_copy_from_user(void *dst, const void *src, size_t len, volatile uintptr_t *recovery_ptr, uintptr_t recovery_addr)
;rdi = dst, rsi = src, rdx = len, rcx = recovery_ptr, r8 = recovery_addr
mmu_copy_to_user:
mmu_copy_from_user:
    test rdx, rdx
    jz .done_zero

    mov r9, rcx             ;save recovery_ptr in caller-saved r9
    mov [r9], r8            ;arm recovery_rip once

    cmp rdx, 8
    jb .tail

    cmp rdx, 64
    jb .qword_loop

    cmp dword [rel arch_has_erms], 0
    je .non_erms

    cld
    mov rcx, rdx
    rep movsb
    jmp .clear_done

.non_erms:
    mov rcx, rdi
    neg rcx
    and rcx, 7
    jz .aligned_movsq
    sub rdx, rcx
.align_loop:
    mov al, [rsi]
    mov [rdi], al
    inc rsi
    inc rdi
    dec rcx
    jnz .align_loop

.aligned_movsq:
    mov rcx, rdx
    shr rcx, 3
    jz .tail_masked
    cld
    rep movsq
.tail_masked:
    and rdx, 7
    jz .clear_done
    jmp .tail

.qword_loop:
    mov rax, [rsi]
    mov [rdi], rax
    add rsi, 8
    add rdi, 8
    sub rdx, 8
    cmp rdx, 8
    jae .qword_loop

.tail:
    test dl, 7
    jz .clear_done
    test dl, 4
    jz .tail2
    mov eax, [rsi]
    mov [rdi], eax
    add rsi, 4
    add rdi, 4
.tail2:
    test dl, 2
    jz .tail1
    mov ax, [rsi]
    mov [rdi], ax
    add rsi, 2
    add rdi, 2
.tail1:
    test dl, 1
    jz .clear_done
    mov al, [rsi]
    mov [rdi], al

.clear_done:
    mov qword [r9], 0       ;clear recovery_rip once

.done_zero:
    xor eax, eax
    ret

;helper for syscall recovery
global mmu_user_access_fault
mmu_user_access_fault:
    xor rax, rax
    inc rax                 ;return 1 (error)
    ret
