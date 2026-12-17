# Core Utilities

The core utilities are uniOS's own Unix-style userland, written in-tree (`src/usr/coreutils/`). They exist so that shells and scripts can `exec` real programs by their conventional names: `dash`, and any script or build tool that follows, find `/bin/cat`, `/bin/wc` and the rest through `PATH`. The desktop shell keeps its own builtins; the utilities are separate programs with POSIX syntax and output.

## One Program, Many Names

All commands are one statically linked program. `exec` decides what a file is by its contents, not its name, so the same program is staged under every command name and selects the command from the last component of `argv[0]`. `/bin/coreutils` is the program under its own name: `coreutils wc -l` runs a command explicitly, a bare `coreutils` lists them, and an unknown command exits 127. The image stores the program once; every entry points at the same bytes (see [The Boot Image](#the-boot-image)).

The build reads the command names from the dispatch table in `coreutils.c` (`tools/coreutils_commands.py`), so the program and its staging cannot disagree. The table must stay sorted.

## Conventions

Every command follows the same rules.

- **Exit status:** 0 on success, 1 when an operation failed or a command like `false` must fail, 2 for a usage error (unknown option, missing option argument, malformed number). A command that fails on one operand reports it and carries on with the others.
- **Diagnostics:** on standard error, starting with the command name. A failed operation reads `cat: /no/such/file: No such file or directory`. A usage error prints `cat: illegal option -- z` followed by `usage: cat [-u] [file ...]`.
- **Options:** POSIX syntax. Options precede operands, `-` as an operand means standard input, and `--` ends the options. Every command also answers `--help` (synopsis and description) and `--version` before doing anything else.
- **Output:** each command builds its output and writes it once where that is natural, without stdio on hot paths.

## Commands

| Command | Synopsis | Behavior |
| --- | --- | --- |
| `basename` | `string [suffix]` | Prints the final component of a path, with an optional suffix removed when it is shorter than that component. |
| `cat` | `[-u] [file ...]` | Prints files in order; `-u` is accepted because output is never buffered. |
| `dirname` | `string ...` | Prints the directory part of each path; a name without a slash lives in `.`. |
| `echo` | `[-n] [string ...]` | Prints the arguments separated by spaces; `-n` omits the newline. |
| `false` | | Does nothing and exits 1. |
| `head` | `[-n lines \| -c bytes] [file ...]` | Prints the first lines or bytes. `-20` is the old spelling of `-n 20`. |
| `seq` | `[-w] [-s separator] [first [increment]] last` | Prints a sequence of numbers; `-w` pads to equal width and `-s` sets the separator. |
| `sleep` | `duration ...` | Waits for the sum of the durations; `s`, `m`, `h` and `d` suffixes are accepted. |
| `tail` | `[-f] [-c bytes \| -n lines] [file ...]` | Prints the last lines or bytes, or from the N-th with `+N`; `-f` keeps watching. |
| `tee` | `[-ai] [file ...]` | Copies standard input to standard output and to each file; `-a` appends and `-i` ignores `SIGINT`. |
| `true` | | Does nothing and exits 0. |
| `wc` | `[-c \| -m] [-lw] [file ...]` | Counts lines, words and bytes, or characters with `-m`; several files add a `total` line. |

With more than one file, `head` and `tail` separate the files with `==> name <==` headers.

Details worth knowing:

- `tail` reads a regular file through its mapping and scans backwards from the end, so the cost follows the lines printed rather than the file. A stream is buffered, and the buffer is trimmed to the wanted lines as it grows, so memory follows those lines rather than the input. `-f` checks for growth every 250 ms and prints a header when output moves to another file.
- `seq` computes each term as `first + i * increment` instead of adding the step repeatedly, which keeps terms such as `0 0.5 1` exact at the precision of their operands. A step that points away from the last operand prints nothing.
- `wc -m` counts UTF-8 code points by skipping continuation bytes, which is exact for valid UTF-8.

## Reading Files Efficiently

`cat`, `head`, `tail` and `wc` treat a regular file as memory: `mmap` maps the file read-only and the command reads the shared pages directly, so the data is copied once on its way out instead of twice. A file that cannot be mapped falls back to a heap copy, and everything else (pipes, terminals, character devices) streams through 64 KiB buffers.

## The Boot Image

The root filesystem is a UNIFS image loaded into memory at boot. `tools/mkunifs.py` hashes every file it packs and stores identical contents once, with each directory entry pointing at the same offset and size, so thirteen names cost one 114 KiB program. `python3 tools/mkunifs.py --self-test` checks the sharing and is registered as the `mkunifs` test (`meson test -C build/debug --suite tools`).

## Testing

Debug boots run the threadtest `coreutils` scenario, which:

- checks that every command name is an executable regular file with the same size as the shared program;
- runs each command with files, options and error cases, comparing standard output, standard error and exit status exactly;
- joins two utilities with a real pipe and feeds a third through standard input;
- runs `seq 5 | tail -n 2 | head -n 1` under upstream `dash` to prove that `PATH` lookup finds the names.

`coreutils=PASS` is a required smoke marker and `coreutils=FAIL` fails the boot. See [Testing](testing.md).

## Boundaries

This is the first tranche, not a complete Unix userland. There is no pattern matching yet, so `grep`, `sed` and `expr` are absent; `sort`, `uniq`, `cut`, `tr` and the file utilities (`ls`, `cp`, `mv`, `rm`, `mkdir`) come next. `head` does not accept negative counts, and `echo` does not interpret escapes. The [POSIX compatibility baseline](compatibility.md) makes no claim about these utilities beyond the scenario above.
