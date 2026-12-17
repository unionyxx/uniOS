# POSIX Compatibility Baseline

uniOS provides native ELF processes, a freestanding libc subset, and native kernel syscalls. It does not contain a POSIX translation layer and is not POSIX-complete. The compatibility baseline is a small, named set of real-userspace assertions, not a certification suite or a claim that unlisted interfaces work.

The matrix also covers a few native ABI contracts where they underpin the POSIX-shaped interfaces, such as raw syscall errors and `SystemProfile`.

## Running the Baseline

The app is staged as `/bin/posixtest.elf` in every build. Debug boots launch it alongside `/bin/threadtest.elf` from the existing deferred-services path, so the normal QEMU smoke boots include it without another boot. Release users can run it from the shell.

```sh
/bin/posixtest.elf
/bin/posixtest.elf --list
/bin/posixtest.elf --case process.ids
```

With no arguments, the runner executes every registered case in the stable order shown below. `--list` prints only the case names, one per line. `--case` executes exactly one named case and rejects unknown names with exit status 2.

Every selected case produces one line in this form:

```text
posixtest case=<name> result=<PASS|FAIL|XFAIL|XPASS> [detail=<reason>] [expectation=<known deviation>]
```

A summary follows, then one final baseline marker:

```text
posixtest summary total=<n> pass=<n> fail=<n> xfail=<n> xpass=<n>
posixtest baseline=PASS
```

The baseline marker is `FAIL`, and the process exit status is 1, if any unexpected `FAIL` or any `XPASS` occurs. Otherwise the marker is `PASS` and the exit status is 0. A baseline pass therefore means that the recorded matrix is unchanged, not that uniOS is POSIX-conformant.

- **PASS**: a required assertion passed.
- **FAIL**: a required assertion failed. This is fatal to the baseline.
- **XFAIL**: an assertion failed in a specifically documented, confirmed deviation. It is visible in the summary but is not fatal.
- **XPASS**: an XFAIL assertion now passes. This is fatal so a fixed kernel or libc behavior cannot leave a stale expected-failure entry unnoticed. Promote the case to a normal PASS assertion and update this page in the change that fixes the behavior.

All child waits use bounded `WNOHANG` polling. Failure paths kill and reap their children, and the idle child used by the signal-wait case also has its own bounded lifetime.

## Compatibility Matrix

These are the current verified outcomes for this baseline.

| Case | Result | Assertion scope |
| --- | --- | --- |
| `abi.errno` | PASS | Failed `read` and `close` calls return `-1` with `EBADF`; opening a missing path reports `ENOENT`. |
| `abi.native_sysinfo` | PASS | `get_sysinfo` returns terminated strings, the build commit and Meridian identity, nonzero timer and CPU counts, the correct debug flag, and zeroed reserved bytes. |
| `abi.unknown_syscall_enosys` | PASS | An unknown raw syscall number returns `-ENOSYS`, allowing accurate feature probing instead of misreporting `EPERM`. |
| `process.ids` | PASS | The leader has a positive PID with matching PID/TID, a nonnegative distinct parent ID, working signal-0 self lookup, and `ESRCH` for a missing PID. |
| `process.fork_exec_wait` | PASS | Fork plus exec preserves the parent relationship and supplied argv, and `waitpid` reports the exec'd child's exit status 42. |
| `process.signal_wait` | PASS | A child killed by `SIGKILL` reports `WIFSIGNALED` and `WTERMSIG == SIGKILL`; a second wait reports `ECHILD`. |
| `process.groups_sessions` | PASS | Process-group and session IDs survive fork; a non-leader child can create its own session and group, a second `setsid` reports `EPERM`, and missing IDs report `ESRCH`. |
| `signal.mask_pending_action` | PASS | A blocked `SIGUSR1` stays pending without running its handler, unblocking delivers it once, public `sigaction` queries preserve caught and ignored dispositions, and an ignored `SIGUSR2` is discarded. |
| `signal.fork_caught_disposition` | PASS | Fork preserves both caught and ignored dispositions; exec remains the operation that resets caught handlers. |

The normal debug result is therefore 9 PASS, 0 FAIL, 0 XFAIL, and 0 XPASS.

## Scope and Deviations

There are currently no XFAIL entries in this initial baseline. Unknown syscalls report `ENOSYS`, and fork preserves caught handlers while exec resets them. These are required regression assertions, not claims of broader conformance.

The wider `threadtest` suite separately verifies process-group wait selectors, `SA_NOCLDWAIT` and explicit `SIGCHLD = SIG_IGN` auto-reaping, background PTY `SIGTTIN`/`SIGTTOU` behavior, drain-aware `TCSADRAIN`, stopped-process `SIGKILL` reaping, native shell `&`, `jobs`, `fg`, and `bg` behavior, and the native non-root privilege boundary. Its `dash` scenario also runs upstream dash 0.5.12 noninteractively and through interactive PTY job control; that is a named runtime slice, not a POSIX shell conformance suite or an entry in this baseline. Its `coreutils` scenario covers the native utilities under their `/bin` names; see [Core utilities](utilities.md). See [Testing](testing.md) and [Upstream dash](ports.md#upstream-dash). These scenarios are not individual `posixtest` cases.

The uid interface is intentionally narrower than POSIX credentials. There is one uid per thread group, not separate real, effective, and saved IDs. UID 0 may replace it; every `SYS_SETUID` from a nonzero group reports `EPERM`, so a dropped group cannot restore UID 0 or select another nonzero uid. The `priv` threadtest scenario verifies this rule and the root-only native system-mutation calls from a real userspace child. See [Processes: UID Model and Privilege Boundary](processes.md#uid-model-and-privilege-boundary).

No compatibility status should be inferred beyond this table. In particular, passing process-group, session, or signal cases does not imply coverage of every terminal, job-control, threading, realtime-signal, credential, or wait-option rule. Broader userspace stress coverage remains in [Testing](testing.md); the underlying interfaces are described in [Processes](processes.md), [System Calls](syscalls.md), and [Userspace Runtime](userspace.md).
