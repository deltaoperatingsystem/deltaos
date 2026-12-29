section .text

global arch_fpu_init_hw
arch_fpu_init_hw:
    fninit
    ret

global arch_fpu_save_raw
arch_fpu_save_raw:
    fxsave [rdi]
    ret

global arch_fpu_restore_raw
arch_fpu_restore_raw:
    fxrstor [rdi]
    ret

global arch_fpu_xsave_raw
arch_fpu_xsave_raw:
    mov eax, 3
    xor edx, edx
    xsave [rdi]
    ret

global arch_fpu_xsaveopt_raw
arch_fpu_xsaveopt_raw:
    mov eax, 3
    xor edx, edx
    xsaveopt [rdi]
    ret

global arch_fpu_xrstor_raw
arch_fpu_xrstor_raw:
    mov eax, 3
    xor edx, edx
    xrstor [rdi]
    ret
