# Shell

`uosh` (`/bin/uosh`, `src/usr/uosh/`) is the only production command interpreter. `/bin/sh` names the same program, not another shell. The Terminal app starts `uosh` in a new session with a controlling PTY on stdin/stdout/stderr. The PTY is raw with signal characters enabled because the shell performs its own editing and echo; Ctrl+C therefore reaches the foreground process group directly without duplicate forwarding.

Dash is an independently built validation port. It is not used by Terminal, init, or the account database.

## Starting Programs

Ordinary commands are native programs resolved through libc `execvp`, using `PATH` (default `/bin:/usr/bin`) or an explicit path. The shell does not have duplicate implementations of `cat`, `echo`, `pwd`, `test`, `sleep`, or other staged utilities. A command that cannot be found exits 127; one that cannot be executed exits 126. Diagnostics go to standard error.

Each app is staged as `/bin/<name>.elf` and `/bin/<name>` with shared image contents. `/bin/sh` is an additional name for the `uosh` image.

## Shell Builtins

- **Session and environment**: `:`, `cd`, `exec`, `exit`, `export`, `set`, `unset`, `read`, `return`, `type`, `help`.
- **Aliases and startup files**: `alias`, `unalias`, `source`, `.`.
- **Job control**: `jobs`, `fg`, `bg`.
- **Interactive history**: `history`.

`cd` updates the kernel working directory, `$PWD`, and `$OLDPWD`. It supports `-L`, `-P`, and `cd -`. Native `pwd -L` can therefore print the logical path while `pwd -P` prints the physical path. `set NAME=value` and `export NAME=value` store environment entries inherited by child processes. Prefix assignments are restored after regular builtins and remain isolated to external-command children; assignment-only commands and special builtins keep their persistent environment changes.

Aliases expand only in command position. Their values are parsed as argument words; shell operators inside alias values are rejected rather than reparsed as a second command language.

## Pipelines, Lists, and Redirection

- Pipelines contain up to 32 stages connected by real kernel pipes (64 KiB each).
- Command lists support `;`, newline, `&&`, `||`, `!`, and trailing `&`.
- Input/output supports `<`, `>`, `>>`, numbered forms such as `2>` and `2>>`, and descriptor duplication such as `2>&1` and `1>&2`.
- Redirections on standalone builtins use duplicated backup descriptors and are restored afterward. `exec >file` with no utility is the intentional exception: it keeps the redirected descriptors. `exec utility [args]` replaces the shell image. Builtins in pipelines or background jobs run in forked children and do not mutate the parent shell.
- Each job has one process group. Foreground execution transfers the controlling terminal to that group and restores it to the shell afterward. Up to 32 jobs are tracked. A close-on-exec handoff keeps argument storage alive until every child has entered exec; background job-owned storage lives through the last stage's reap. `jobs` reports a completed background job once and then releases its slot.

See [Shell scripting](scripting.md) for variables, positional parameters, compound commands, and compatibility boundaries.

## Interactive Editing

The editor uses the shared `TextEdit` core and supports cursor and word movement, deletion, Ctrl+A/E/K/U/W/L, and Ctrl+D. It keeps 64 commands of history and suppresses consecutive duplicates. Tab completion covers builtins, executable files in `PATH`, and filesystem paths.

## Environment and Startup

Init supplies `PATH=/bin:/usr/bin`, `HOME=/Users/root`, `USER=root`, `TERM=unios`, and `SHELL=/bin/uosh`. These strings do not change the process UID. An interactive Terminal session starts in `$HOME` and sources `/etc/uosh.rc`. Noninteractive scripts inherit the caller's working directory and do not source the interactive startup file.
