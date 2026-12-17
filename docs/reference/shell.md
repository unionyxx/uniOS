# Shell

The shell (`/bin/shell.elf`, `src/usr/shell/`) is a line-oriented command interpreter with builtins, pipelines, redirection, scripting, history, and tab completion. The terminal app starts it in a new session with a controlling PTY on stdin/stdout/stderr. The PTY is raw with signal characters enabled because the shell performs its own editing and echo; Ctrl+C therefore reaches the foreground process group directly without duplicate forwarding.

## Starting Programs

External programs run through libc `execvp`, using `PATH` (default `/bin:/usr/bin`) or an explicit path. Every public app is staged under both `/bin/<name>.elf` and `/bin/<name>`; the image deduplicates their contents. There is no separate `exec` builtin. See [Shell scripting](scripting.md) for variables, conditionals, and loops.

## Builtins

- **File system**: `ls`, `cd`, `pwd`, `cat`, `stat`, `touch`, `rm`, `rmdir`, `mkdir`, `cp`, `mv`, `tree`, `find`, `du`, `df`, `mount`, `write`, `append`, `hexdump`.
- **Text / pipes**: `echo`, `wc`, `head`, `tail`, `grep`, `sort`, `uniq`, `rev`, `tac`, `nl`, `tr`.
- **System info**: `mem`, `kheap`, `ps`, `uptime`, `date [-u]` (local time, `-u` for UTC), `version`, `uname`, `sysinfo`, `cpuinfo`, `dmesg`, `storage`.
- **Networking**: `resolve`, `ifconfig` (live NIC/IP/gateway/DNS via `SYS_NET_STATUS`), `ping <host> [count]` (real ICMP echo via `SYS_PING`, 4 probes by default, per-probe RTT and min/avg/max stats), `dhcp` (force a DHCP renew via `SYS_NET_RENEW`), `ntp [server]` (sync the clock over SNTP, default `pool.ntp.org`; see [Time](time.md)), `fetch [--timeout <ms>] [-o <outfile>|-] <url>` (HTTP/1.0 GET over TCP; saves to `$HOME/Downloads/<basename>` by default (`/Users/root/Downloads/<basename>` for the standard session), `-o -` streams to stdout; only `Content-Length` framing is honored — chunked responses are rejected; a connection that stops sending for 15 seconds fails the fetch by default, overridable with `--timeout`; no TLS).
- **Audio**: `sound` (kernel parser), `play` (userspace playback; the file is probed with libmedia's `media_audio_probe`, then streamed through `sound_stream_open`/`sound_write`/`sound_stream_end`).
- **Scripting / session**: `run`, `source`, `set`, `unset`, `alias`, `unalias`, `read`, `test`, `expr`, `time`, `sleep`, `env`, `history`, `which`, `type`, `random`, `true`, `false`, `quiet`.
- **Process / power**: `kill`, `reboot`, `poweroff`, `help`, `clear`, `exit`.

`storage` shows and sets the storage guard mode (off / read-only / writable). `df` and `mount` list volumes with devices, mount points, and flags.

## Pipelines and Redirection

- Pipelines: up to 10 stages joined with `|`, each junction a real kernel pipe (64 KiB). Stages run as forked children with `dup2`'d ends in one process group; external stages exec directly in that child, and the parent waits through the process-group selector.
- Pipeable builtins include `cat`, `wc`, `head`, `tail`, `grep`, `sort`, `uniq`, `rev`, `tac`, `nl`, `tr`.
- Redirection: `<`, `>`, `>>` via `dup2` with backup descriptors.
- Exit codes: builtin failure 1, unknown command 127, failed external launch 126, otherwise the child's status. `$?` exposes the last status and the prompt marker reflects it.

```sh
cat /etc/shell.rc | grep set | wc
```

## Job Control

A trailing single `&` runs external commands and pipelines in the background. Each job has its own process group, and the shell retains terminal ownership. `jobs` lists running, stopped, and completed jobs with their statuses. `bg [%job]` sends `SIGCONT` and leaves the job in the background; `fg [%job]` continues it, transfers the terminal to its process group, waits for completion or another stop, then restores the shell's foreground group. Omitting the job selects the newest unfinished job. The table holds 16 jobs and up to 10 stages per pipeline; completed foreground jobs are removed, while completed background jobs remain visible for inspection and slot reuse. Builtins other than external pipeline stages remain synchronous.

The shell ignores `SIGTTOU`, `SIGTTIN`, and `SIGTSTP` while performing terminal handoffs, and resets those dispositions plus `SIGINT` before executing a job. Background terminal reads stop with `SIGTTIN`; `TOSTOP` writes follow `SIGTTOU`. Session leaders can restore foreground ownership even when their own process group has no parent in the session.

```sh
/bin/posixtest.elf --case process.signal_wait &
jobs
bg %1
fg %1
```

## Line Editing

- Movement: left/right, Home/End, Ctrl-A/E.
- Editing: backspace, Delete, Ctrl-D (delete or exit on empty line), Ctrl-K (kill to end), Ctrl-U (kill line), Ctrl-W (kill word), Ctrl-L (clear).
- History: up/down with consecutive-duplicate suppression; 32 entries (`history`).
- Tab completion: builtin names at the command position; path completion from `SYS_GETDENTS` elsewhere (unique suffix or common prefix, listing on ambiguity).

## Session

- Environment: init supplies `HOME=/Users/root`, `USER=root`, and `SHELL=/bin/shell.elf`; this changes the session identity strings, not the process UID.
- Prompt: `$USER@unios <cwd> $`, normally `root@unios <cwd> $` (or `!` when the last command failed).
- Initial cwd: `$HOME`, established with `chdir`. Every successful `cd` updates the kernel cwd, the prompt, and `$PWD`; builtin `pwd` and native `/bin/pwd` therefore agree.
- Startup: sources `/etc/shell.rc`, falling back to `/data/shell.rc`.
