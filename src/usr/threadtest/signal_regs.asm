; signal_regs.asm - raise a signal while every general register holds a known
; value and the direction flag is set, then store what survived.
;
; A handler runs on the register frame the kernel saved at the raising call
; and is restored by sigreturn, so this is the user-side check that the frame
; is complete and exact. Assembly, not inline asm: holding rbp needs no
; frame pointer in this function, which a debug build of C code always has.

bits 64
section .text

extern g_signal_regs

; void signal_raise_preserving(int pid, int sig)
global signal_raise_preserving
signal_raise_preserving:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    push rsi                    ; sig
    push rdi                    ; pid

    mov rbx, 0x1111111111111111
    mov rbp, 0x1212121212121212
    mov r12, 0x1313131313131313
    mov r13, 0x1414141414141414
    mov r14, 0x1515151515151515
    mov r15, 0x1616161616161616
    mov r10, 0x1818181818181818
    mov r8,  0x1919191919191919
    mov r9,  0x1a1a1a1a1a1a1a1a
    mov rdx, 0x1d1d1d1d1d1d1d1d
    std                         ; string operations run downward across the raise

    mov rdi, [rsp]              ; pid
    mov rsi, [rsp + 8]          ; sig
    mov eax, 37                 ; SYS_KILL; the handler runs on the way out
    syscall

    mov [rel g_signal_regs + 0], rbx
    mov [rel g_signal_regs + 8], rbp
    mov [rel g_signal_regs + 16], r12
    mov [rel g_signal_regs + 24], r13
    mov [rel g_signal_regs + 32], r14
    mov [rel g_signal_regs + 40], r15
    mov [rel g_signal_regs + 48], r10
    mov [rel g_signal_regs + 56], r8
    mov [rel g_signal_regs + 64], r9
    mov [rel g_signal_regs + 72], rdx
    mov [rel g_signal_regs + 80], rdi
    mov [rel g_signal_regs + 88], rsi
    pushfq
    pop rax
    mov [rel g_signal_regs + 96], rax
    cld

    pop rdi
    pop rsi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret
