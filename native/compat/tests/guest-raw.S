/* No PLT or libc call between the guest entry point and the instruction. */
.text
.globl guest_raw
.type guest_raw, %function
guest_raw:
#if defined(__aarch64__)
    mov x8, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    svc #0
    ret
#elif defined(__x86_64__)
    mov %rdi, %rax
    mov %rsi, %rdi
    mov %rdx, %rsi
    mov %rcx, %rdx
    mov %r8, %r10
    mov %r9, %r8
    syscall
    ret
#endif
.size guest_raw, .-guest_raw
.section .note.GNU-stack,"",%progbits
