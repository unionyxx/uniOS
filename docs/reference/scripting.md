# Shell Scripting Reference

`uosh` uses the same lexer, expander, and executor for interactive commands, `-c` input, standard input, and script files.

## Running Scripts

```sh
uosh /data/diagnostics.sh first "second argument"
uosh -c 'echo "$0: $1"; exit 7' demo value
cat /data/diagnostics.sh | uosh
```

A script named explicitly as `uosh script` must be readable, not executable. `$0` is the script path (or the optional name after `-c`), `$1` and later parameters are its arguments, and `$#` is the argument count. The shell exits with the last command status, or the status supplied to `exit`.

An executable script can also start with `#!/bin/uosh` and run directly through exec or `PATH`. The kernel accepts one optional interpreter argument and nested scripts up to four transitions. It replaces the original `argv[0]` with the interpreter, optional argument, and script path, then appends `argv[1..]`; see [Processes — Exec](processes.md#exec) for exact bounds and errors.

`source file` (or `. file`) executes in the current shell. `return [status]` leaves the innermost sourced file; nested sources are limited to 16 levels. Startup aliases and environment changes made by a sourced file remain in effect.

Short options may be combined: `uosh -ic 'echo hi; exit 0'` and `-ci` are equivalent to `-i -c`. `exec utility [args]` replaces the shell image. `exec` with only redirections applies them permanently to the current shell.

## Lexing and Expansion

Whitespace separates words. Single quotes preserve literal text, double quotes permit parameter expansion and backslash escapes, and an unquoted backslash escapes the next character. Empty quoted arguments are preserved. A `#` at a token boundary starts a comment through the end of the line.

Supported expansions are:

- `$NAME` and `${NAME}` from the environment;
- `$?` for the previous status and `$$` for the shell PID;
- `$0` through `$9`, plus `${10}` and later numeric parameters;
- `$#`, `$@`, and `$*` for positional parameters;
- a leading unquoted `~` for `$HOME`.

Expansion happens when each command runs, including each loop iteration. Unquoted parameter expansion splits on default IFS space, tab, and newline, and an unquoted empty expansion disappears. Quoting preserves empty arguments and prevents splitting. Quoted `"$@"` produces one argument per positional parameter, with surrounding prefix/suffix text attached to the first/last argument; quoted `"$*"` produces one joined argument. Custom IFS rules, pathname globbing, command substitution, arithmetic expansion, shell functions, here-documents, and `break`/`continue` are not implemented. These are explicit compatibility boundaries, not a claim of POSIX-shell conformance.

Use `set NAME=value` or `export NAME=value` to set an environment entry and `unset NAME` to remove it. Prefix assignments such as `NAME=value command` apply only to an external-command child and are restored after regular builtins. Assignment-only commands and special builtins (`:`, `.`, `exec`, `exit`, `export`, `return`, `set`, `source`, `unset`) retain the change.

## Conditions

Conditions are ordinary commands and their exit statuses. Use native `/bin/test` or `/bin/[` rather than a shell-specific condition evaluator:

```sh
if test "$OS" = uniOS; then
    echo "Running uniOS"
elif test "$?" -eq 2; then
    echo "The first test returned status 2"
else
    echo "Another system"
fi
```

`&&`, `||`, and `!` use the same status rules. A missing command returns 127 and a nonexecutable command returns 126.

## Loops

`while` reevaluates its condition before every iteration:

```sh
ONCE=yes
while test "$ONCE" = yes; do
    echo "Running one maintenance pass"
    sleep 1
    set ONCE=no
done
```

`for` iterates over explicit words, or over positional parameters when `in` is omitted:

```sh
for item in one two "three words"; do
    echo "item: $item"
done

for argument; do
    echo "argument: $argument"
done
```

Native `sleep` uses seconds, including fractional values and `s`, `m`, `h`, or `d` suffixes. The old shell's millisecond-only builtin no longer exists.

## Pipes and Redirection

```sh
cat /etc/uosh.rc | sort | wc
cat <input >output 2>errors
/bin/cat /missing 2>&1 | cat
```

Pipelines use real kernel pipes and forked stages. Output redirection creates regular files with mode 0644; `>>` appends. Special-purpose mounts can reject regular-file creation: `/tmp` is the Unix-socket filesystem, not a general scratch directory. Use a writable regular filesystem or `/data` for persistent files.

## Resource Limits

- Up to 32 pipeline stages and 32 tracked jobs.
- Up to 32 redirections in one simple command, on descriptors 0, 1, and 2.
- Up to 64 aliases and eight nested alias expansions; alias values contain argument words, not shell operators.
- Up to 16 nested sourced files.
- The interactive editor holds 4095 bytes and 64 history entries.

Script and `-c` input otherwise grows dynamically with available memory. There are no fixed 256-line or 32 KiB script limits.
