#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* POSIX base types (LP64, matching the Linux/x86-64 ABI). */

typedef int64_t ssize_t;
typedef int64_t off_t;
typedef int64_t off64_t;
typedef uint64_t ino_t;
typedef uint64_t dev_t;
typedef uint32_t mode_t;
typedef uint32_t umode_t;
typedef uint32_t uid_t;
typedef uint32_t gid_t;
typedef uint64_t nlink_t;
typedef int64_t blkcnt_t;
typedef int64_t blksize_t;
typedef int64_t time_t;
typedef int64_t suseconds_t;
typedef int64_t clock_t;
typedef int clockid_t;
typedef uint32_t socklen_t;
typedef uint64_t nfds_t;
typedef unsigned long sigset_t;
typedef int32_t pid_t;
typedef int32_t id_t;
typedef uint32_t useconds_t;
typedef long key_t;

#ifdef __cplusplus
}
#endif
