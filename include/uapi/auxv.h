#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Auxiliary vector entry types (a_type) on the initial stack. */
#define AT_NULL 0      /* end of vector */
#define AT_IGNORE 1    /* entry not used */
#define AT_EXECFD 2    /* file descriptor of program (for fexecve) */
#define AT_PHDR 3      /* program headers */
#define AT_PHENT 4     /* size of program header entry */
#define AT_PHNUM 5     /* number of program headers */
#define AT_PAGESZ 6    /* system page size */
#define AT_BASE 7      /* base address of interpreter */
#define AT_FLAGS 8     /* flags */
#define AT_ENTRY 9     /* entry point of program */
#define AT_UID 11      /* real user id */
#define AT_EUID 12     /* effective user id */
#define AT_GID 13      /* real group id */
#define AT_EGID 14     /* effective group id */
#define AT_PLATFORM 15 /* string identifying platform */
#define AT_HWCAP 16    /* machine dependent hints about processor capabilities */
#define AT_CLKTCK 17   /* frequency of times() */
#define AT_SECURE 23   /* secure mode boolean (setuid...) */
#define AT_RANDOM 25   /* address of 16 random bytes */
#define AT_EXECFN 31   /* filename of program */

#ifdef __cplusplus
}
#endif
