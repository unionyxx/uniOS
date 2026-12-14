; crt0.asm - C Runtime startup for uniOS userspace
bits 64
section .text

global _start
extern __libc_start

_start:
    ; The kernel built the initial stack (System V x86-64 ABI): argc at
    ; [RSP], then the argv and envp pointer arrays and the auxiliary
    ; vector. __libc_start receives them as (argc, argv, envp), runs the
    ; constructors and never returns. RSP is 16-byte aligned at entry, so
    ; the call gives the callee the ABI's entry alignment.
    mov rdi, [rsp]
    lea rsi, [rsp + 8]
    lea rdx, [rsi + rdi*8 + 8]
    and rsp, -16

    ; Clear RBP to mark the top of the stack frame
    xor rbp, rbp

    call __libc_start
    jmp $

global __sigret
__sigret:
    mov rax, 15 ; SYS_SIGRETURN
    syscall
    ret

; pthread_create enters the thread's fn with this address as the return
; address, so a plain return lands here with fn's return value in RAX.
; Route it into pthread_exit(RAX), which unmaps the stack and ends only
; this thread. fn's ret leaves rsp at the page-aligned stack top (0 mod
; 16); a tail jump would enter pthread_exit misaligned, so bias rsp back
; to the SysV function-entry value (8 mod 16) first. pthread_exit never
; returns, so the dead slot below rsp is harmless.
global __thread_exit_shim
extern pthread_exit
__thread_exit_shim:
    mov rdi, rax
    sub rsp, 8
    jmp pthread_exit
