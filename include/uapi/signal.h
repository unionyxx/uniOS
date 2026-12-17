#pragma once
/* Signals: the numbers, the dispositions, and the frame a handler runs on.
 * The frame follows the x86-64 System V layout (ucontext with the machine
 * context, siginfo, fpstate), so code written against it reads ours. */
#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGSTKFLT 16
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGVTALRM 26
#define SIGPROF 27
#define SIGWINCH 28
#define SIGIO 29
#define SIGPWR 30
#define SIGSYS 31

#define SIGPOLL SIGIO
#define SIGIOT SIGABRT
#define SIGCLD SIGCHLD

/* Signals run from 1 to NSIG - 1. */
#define NSIG 32

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIG_ERR ((void (*)(int)) - 1)

/* A signal set holds 64 bits; signal n is bit n - 1. */
#define SIGSET_NBITS 64

typedef void (*sighandler_t)(int);
typedef int sig_atomic_t;

/* sigaction flags. */
#define SA_NOCLDSTOP 0x00000001u
#define SA_NOCLDWAIT 0x00000002u
#define SA_SIGINFO 0x00000004u
#define SA_RESTORER 0x04000000u
#define SA_ONSTACK 0x08000000u
#define SA_RESTART 0x10000000u
#define SA_NODEFER 0x40000000u
#define SA_RESETHAND 0x80000000u
#define SA_NOMASK SA_NODEFER
#define SA_ONESHOT SA_RESETHAND

/* How sigprocmask combines the set it is given with the current mask. */
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

struct siginfo;

struct sigaction
{
    union
    {
        sighandler_t sa_handler;
        void (*sa_sigaction)(int, struct siginfo *, void *);
    };
    sigset_t sa_mask;          /* also blocked while the handler runs */
    uint64_t sa_flags;         /* SA_* */
    void (*sa_restorer)(void); /* returns from the handler; the kernel calls it */
};

/* ---- siginfo: how a signal was raised ---------------------------------- */

typedef union sigval
{
    int sival_int;
    void *sival_ptr;
} sigval_t;

/* si_code */
#define SI_USER 0
#define SI_KERNEL 0x80
#define SI_QUEUE -1
#define SI_TIMER -2
#define SI_MESGQ -3
#define SI_ASYNCIO -4
#define SI_SIGIO -5
#define SI_TKILL -6

#define ILL_ILLOPC 1
#define ILL_ILLOPN 2
#define ILL_ILLADR 3
#define ILL_ILLTRP 4
#define ILL_PRVOPC 5
#define ILL_PRVREG 6
#define ILL_COPROC 7
#define ILL_BADSTK 8

#define FPE_INTDIV 1
#define FPE_INTOVF 2
#define FPE_FLTDIV 3
#define FPE_FLTOVF 4
#define FPE_FLTUND 5
#define FPE_FLTRES 6
#define FPE_FLTINV 7
#define FPE_FLTSUB 8

#define SEGV_MAPERR 1
#define SEGV_ACCERR 2
#define SEGV_BNDERR 3

#define BUS_ADRALN 1
#define BUS_ADRERR 2
#define BUS_OBJERR 3

#define TRAP_BRKPT 1
#define TRAP_TRACE 2
#define TRAP_BRANCH 3
#define TRAP_HWBKPT 4

#define CLD_EXITED 1
#define CLD_KILLED 2
#define CLD_DUMPED 3
#define CLD_TRAPPED 4
#define CLD_STOPPED 5
#define CLD_CONTINUED 6

typedef struct siginfo
{
    int si_signo;
    int si_errno;
    int si_code;
    union
    {
        int _pad[28];
        struct
        {
            pid_t pid;
            uid_t uid;
        } _kill;
        struct
        {
            int tid;
            int overrun;
            sigval_t sigval;
        } _timer;
        struct
        {
            pid_t pid;
            uid_t uid;
            int status;
            clock_t utime;
            clock_t stime;
        } _sigchld;
        struct
        {
            void *addr;
        } _sigfault;
    } _sifields;
} siginfo_t;

#define si_pid _sifields._kill.pid
#define si_uid _sifields._kill.uid
#define si_timerid _sifields._timer.tid
#define si_overrun _sifields._timer.overrun
#define si_value _sifields._timer.sigval
#define si_status _sifields._sigchld.status
#define si_utime _sifields._sigchld.utime
#define si_stime _sifields._sigchld.stime
#define si_addr _sifields._sigfault.addr

/* ---- the saved context a handler returns to ---------------------------- */

#define SS_ONSTACK 0x00000001
#define SS_DISABLE 0x00000002
#define MINSIGSTKSZ 2048UL
#define SIGSTKSZ 8192UL

/* The alternate stack, empty until sigaltstack is called. */
typedef struct
{
    void *ss_sp;
    int ss_flags;
    size_t ss_size;
} stack_t;

/* Indices into mcontext_t.gregs. */
enum
{
    REG_R8 = 0,
    REG_R9,
    REG_R10,
    REG_R11,
    REG_R12,
    REG_R13,
    REG_R14,
    REG_R15,
    REG_RDI,
    REG_RSI,
    REG_RBP,
    REG_RBX,
    REG_RDX,
    REG_RAX,
    REG_RCX,
    REG_RSP,
    REG_RIP,
    REG_EFL,
    REG_CSGSFS, /* cs in the low 16 bits, then gs and fs */
    REG_ERR,
    REG_TRAPNO,
    REG_OLDMASK,
    REG_CR2,
    NGREG = 23
};

typedef int64_t greg_t;
typedef greg_t gregset_t[NGREG];

/* x87, SSE and (in the bytes past 512) the AVX state, in the layout
 * xsave writes. */
struct _fpstate
{
    uint16_t cwd;
    uint16_t swd;
    uint16_t ftw;
    uint16_t fop;
    uint64_t rip;
    uint64_t rdp;
    uint32_t mxcsr;
    uint32_t mxcr_mask;
    uint32_t st_space[32];
    uint32_t xmm_space[32];
    uint32_t reserved2[24];
    uint64_t xstate_bv;
    uint64_t reserved1[7];
    uint8_t ymmh_space[256];
};

typedef struct _fpstate *fpregset_t;

typedef struct
{
    gregset_t gregs;
    fpregset_t fpregs; /* where the floating point state was saved, or null */
    uint64_t reserved1[8];
} mcontext_t;

/* uc_flags */
#define UC_FP_XSTATE 0x00000001u /* fpstate is in the extended xsave format */
#define UC_ALT_ENTER 0x00000002u /* sigreturn leaves the outermost alt-stack frame */

typedef struct ucontext_t
{
    unsigned long uc_flags;
    struct ucontext_t *uc_link;
    stack_t uc_stack;
    mcontext_t uc_mcontext;
    sigset_t uc_sigmask; /* the mask to restore when the handler returns */
} ucontext_t;

#ifdef __cplusplus
}
#endif
