# Core Utilities

The core utilities are uniOS's own Unix-style userland, written in-tree (`src/usr/coreutils/`). `uosh`, scripts, the independent `dash` validation port, and future build tools execute these real programs by their conventional names through `PATH`. The production shell has no duplicate utility implementations; its builtins are limited to operations that require shell state or syntax.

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
| `[` | `[!] [operand ...]` | Evaluates a conditional expression like `test`, and requires a final `]`. |
| `base64` | `[-d] [-D] [-w count] [file ...]` | Encodes or decodes base64. `-w` sets the exact output width, and zero disables wrapping. |
| `basename` | `string [suffix]` | Prints the final component of a path, with an optional suffix removed when it is shorter than that component. |
| `cat` | `[-u] [file ...]` | Prints files in order; `-u` is accepted because output is never buffered. |
| `chmod` | `[-Rf] mode file ...` | Applies octal or symbolic mode changes, recursively with `-R` and without most diagnostics with `-f`. |
| `chown` | `[-Rh] owner[:group] file ...` | Confirms root ownership by name or ID; other owners are refused. |
| `clear` | | Clears the terminal and homes the cursor. |
| `cp` | `[-Rrpf] source ... target` | Copies regular files and recursive directory trees; `-p` preserves modes and times. |
| `cut` | `-b list \| -c list \| -f list [-d delim] [-s] [file ...]` | Selects byte ranges or delimiter-separated fields from each line. |
| `date` | `[-u] [+format]` | Prints the local date and time, or UTC with `-u`, using `strftime` formats. |
| `dd` | `[if=file] [of=file] [ibs=n] [obs=n] [bs=n] [count=n] [skip=n] [seek=n] [conv=notrunc] [status=none]` | Copies and reblocks bytes between files or standard streams. |
| `df` | `[-kP] [file ...]` | Reports real total, used and available filesystem capacity in 1024-byte blocks. |
| `dirname` | `string ...` | Prints the directory part of each path; a name without a slash lives in `.`. |
| `du` | `[-a] [-s] [-k] [-c] [file ...]` | Reports 512-byte VFS block counts, 1 KiB counts with `-k`, per-file output with `-a`, and totals with `-c`. |
| `echo` | `[-n] [string ...]` | Prints the arguments separated by spaces; `-n` omits the newline. |
| `env` | `[-i] [-u name] [name=value ...] [utility [argument ...]]` | Prints or modifies the environment, then runs a utility when one is given. |
| `false` | | Does nothing and exits 1. |
| `find` | `[-H\|-L\|-P] [path ...] [expression]` | Traverses trees deterministically with name/type/depth/empty predicates, boolean expressions, pruning, and per-result `-exec`. |
| `grep` | `[-EFHhicLlnsqvwx] [-e pattern] [-f file] [pattern] [file ...]` | Selects lines matching byte-oriented BRE/ERE patterns or fixed strings, with file lists, counts, inversion, and quiet mode. |
| `head` | `[-n lines \| -c bytes] [file ...]` | Prints the first lines or bytes. `-20` is the old spelling of `-n 20`. |
| `id` | `[-u\|-g\|-G] [-r] [-n] [user]` | Prints real or effective user and group identity with numeric IDs or names. |
| `ln` | `[-sf] source ... target` | Creates hard links, or symbolic links with `-s`; `-f` replaces an existing destination. |
| `ls` | `[-aAdFlSrt] [file ...]` | Lists files and directories with sorting, classification and long-format details. |
| `mkdir` | `[-p] [-m mode] directory ...` | Creates directories, including missing parents with `-p`; the final mode is octal. |
| `mv` | `[-f] source ... target` | Renames when possible and otherwise moves by recursive copy and removal. |
| `pwd` | `[-L\|-P]` | Prints the working directory. |
| `rm` | `[-f] [-r\|-R] file ...` | Removes files or recursive directory trees; `-f` ignores missing operands. |
| `sed` | `[-E] [-n] [-e script] [-f file] [script] [file ...]` | Edits line streams with addresses, groups, substitution/transliteration, hold-space operations, and file input/output commands. |
| `seq` | `[-w] [-s separator] [first [increment]] last` | Prints a sequence of numbers; `-w` pads to equal width and `-s` sets the separator. |
| `sleep` | `duration ...` | Waits for the sum of the durations; `s`, `m`, `h` and `d` suffixes are accepted. |
| `sort` | `[-nruf] [-o output] [file ...]` | Stably sorts arbitrary-length lines with numeric, reverse, unique and ASCII case-folding options. |
| `tail` | `[-f] [-c bytes \| -n lines] [file ...]` | Prints the last lines or bytes, or from the N-th with `+N`; `-f` keeps watching. |
| `tee` | `[-ai] [file ...]` | Copies standard input to standard output and to each file; `-a` appends and `-i` ignores `SIGINT`. |
| `test` | `[!] [operand ...]` | Evaluates string, integer and file predicates, negation, `-a`, `-o`, and parentheses. |
| `touch` | `[-acm] [-r reference] [-t time] file ...` | Creates missing files and sets access and modification times without truncating data. |
| `tr` | `[-c\|-C] [-d] [-s] string1 [string2]` | Translates, deletes and squeezes bytes, with ranges, escapes, character classes and complements. |
| `true` | | Does nothing and exits 0. |
| `uname` | `[-asnrvm]` | Prints the system name, node, kernel commit, build type and architecture selected by short flags. |
| `uniq` | `[-cdu] [-f fields] [-s chars] [input [output]]` | Filters adjacent repeated lines with counts, repeated-only or unique-only selection, and field/character skipping. |
| `wc` | `[-c \| -m] [-lw] [file ...]` | Counts lines, words and bytes, or characters with `-m`; several files add a `total` line. |
| `xargs` | `[-0prt] [-d delim] [-E eof] [-I repl] [-L lines] [-n count] [utility ...]` | Builds argument lists from delimited or quoted input, with replacement, prompting, tracing, and recursive size-based batching. |

With more than one file, `head` and `tail` separate the files with `==> name <==` headers.

Details worth knowing:

- `tail` reads a regular file through its mapping and scans backwards from the end, so the cost follows the lines printed rather than the file. A stream is buffered, and the buffer is trimmed to the wanted lines as it grows, so memory follows those lines rather than the input. `-f` checks for growth every 250 ms and prints a header when output moves to another file.
- `seq` computes each term as `first + i * increment` instead of adding the step repeatedly, which keeps terms such as `0 0.5 1` exact at the precision of their operands. A step that points away from the last operand prints nothing.
- `sort` uses a stable bottom-up mergesort, taking O(n log n) comparisons and O(n) auxiliary line storage. It streams input in 64 KiB chunks with no fixed line-length or line-count cap, parses numeric keys once, and opens `-o` only after every input has been read so the output may replace an input safely.
- `wc -m` counts UTF-8 code points by skipping continuation bytes, which is exact for valid UTF-8.
- `cut` accepts `N`, `N-M`, `N-` and `-M` ranges. Byte output is ordered and deduplicated even when the list is not. Empty selected fields and empty lines retain their newlines; only `-s` suppresses an undelimited line. A list can contain at most 64 ranges.
- `test` returns 0 for true, 1 for false and 2 for an invalid expression. It supports the file predicates in `test.c`, string and signed-integer comparisons, `-nt`, `-ot`, `-ef`, and compound expressions.
- `tr` applies translation before squeezing. With `-d -s` and two sets, it deletes the first set and squeezes the second. Omitting the second set with `-d` or `-s` performs no translation; `[x*]` pads the second set to the effective length of the first.
- `env` uses the libc environment operations, including `clearenv` for `-i`. It returns 127 when the utility cannot be found, 126 when it cannot be executed, and 125 when `env` itself cannot start or wait for it.
- `mkdir -p` creates missing parents with mode `0777` and the final directory with the requested or default mode, all subject to the umask. Existing directories are accepted; existing non-directories are errors.
- `cp`, `mv` and `rm` share checked path and tree operations. Paths are normalized before same-file and containment checks, recursive depth is bounded at 12, and `rm` snapshots child names before deleting any of them. `mv` tries `rename` first and copies then removes only when the backend cannot complete the rename.
- `chmod` accepts up to 32 symbolic clauses using `u/g/o/a`, `+/-/=`, and `rwxXst`. `X` executes only directories or files that already have an execute bit, and omitted-who `+` clauses honor the umask. `chown` supports root by name or ID, including `root:`, `:root` and `root:root`; other identities fail with `EPERM`. Both use the same bounded pre-order attribute walker for `-R`.
- `touch` accepts `[[CC]YY]MMDDhhmm[.ss]` in local time, validates the normalized calendar fields, and takes timestamps from `-r` files or the current clock. `-a` and `-m` select times independently, and `-c` prevents creation.
- `cp -p` and cross-volume `mv` preserve modes and timestamps when the destination filesystem can represent them. An unsupported mode is an error and the source is not removed. FAT32 accepts only `0555` and `0755` after creation; UNIFS regular-file modes remain content-derived.
- `dd` accepts decimal values with `b`, `k`, `m` or `g` suffixes and an `x` product. It reports full and partial input and output records unless `status=none` is given. `skip` reads through a non-seekable input, while `seek` requires a seekable output.
- `du` uses `st_blocks`, which VFS derives from logical file size in 512-byte units. It is apparent-size accounting, not physical FAT cluster allocation or UNIFS memory consumption.
- `df` uses the real `statfs` syscall. FAT32 reports its cluster size, total data clusters and current free clusters; UNIFS and other pseudo filesystems report zero fixed capacity. Bare `df` enumerates mounted volumes, while operands resolve the owning mount.
- `ln` uses the real link syscalls. Hard links share the underlying regular file and its identity; directories and symlink objects are not accepted as hard-link sources. `-s` stores the source operand unchanged as target text, including relative text and dangling targets. `-f` removes the destination before creating the link.
- `ls` sorts entries by name by default, by descending size with `-S`, or by descending modification time with `-t`; `-r` reverses the selected order. Long listings include type and permission bits, link count, account names, size, timestamp and `total` VFS blocks. `-a`/`-A` and `-S`/`-t` are last-option-wins. Long and classified operands use `lstat`, so a symlink to a directory is shown as a link rather than silently listing its target; ordinary directory operands still follow it. Link targets are terminated using the `readlink` byte count, not an assumed trailing NUL.
- `uname` takes its commit and build type from the running kernel's `SystemProfile`. `id` reads the real or effective process IDs and resolves names through passwd/group lookup; the primary group is the only group currently available.
- `date` uses UTC for `time(NULL)`, local zone conversion by default and UTC conversion with `-u`. Its default format is `%a %b %e %T %Z %Y`; a `+format` operand is passed to `strftime`.

`grep` and `sed` share the byte-oriented `cu_regex` engine, with BRE/ERE alternation, captures, bracket classes, and bounded empty-repeat handling. It uses ASCII case folding and leftmost-first matching, not locale-aware or POSIX leftmost-longest matching. Dynamic line buffers are filled in 64 KiB chunks, so input lines are not capped at 64 KiB.

`find` sorts each directory before traversal, tracks symlink cycles, supports `!`, implicit/explicit AND, OR and parentheses, and executes one command per result with a complete-argument `{}` replacement. `xargs` preserves empty items, handles shell-style quoting and NUL-delimited input, and splits oversized batches recursively on `E2BIG`. Its exec-error pipe distinguishes utility statuses 126/127 from an actual exec failure.

## Reading Files Efficiently

`cat`, `cp`, `head`, `tail` and `wc` treat a regular file as memory: `mmap` maps the file read-only and the command reads the shared pages directly, so the data is copied once on its way out instead of twice. A file that cannot be mapped falls back to a heap copy, and everything else (pipes, terminals, character devices) streams through 64 KiB buffers.

## The Boot Image

The root filesystem is a UNIFS image loaded into memory at boot. `tools/mkunifs.py` hashes every file it packs and stores identical contents once, with each directory entry pointing at the same offset and size, so all command names share one copy of the program in the image. `python3 tools/mkunifs.py --self-test` checks the sharing and is registered as the `mkunifs` test (`meson test -C build/debug --suite tools`).

## Testing

Debug boots run the threadtest `coreutils` scenario, which:

- checks that every command name is an executable regular file with the same size as the shared program;
- runs each command with files, options and error cases, comparing standard output, standard error and exit status exactly;
- joins two utilities with a real pipe and feeds a third through standard input;
- runs `seq 5 | tail -n 2 | head -n 1` under upstream `dash` to prove that `PATH` lookup finds the names.

`coreutils=PASS` is a required smoke marker and `coreutils=FAIL` fails the boot. See [Testing](testing.md).

## Boundaries

This is not a complete Unix userland. Regex intervals and backreferences are unsupported, and pathological expressions can require substantial backtracking. `grep` has no recursive/context/only-matching modes, `sed` has no in-place editing, labels/branching or multiline `N/D/P`, `uniq` has no zero-delimited or full repeated-group modes, `find` has no regex/time/size/permission predicates or `-delete`, and `xargs` has no `-s`, `-a`, or parallel `-P`. `expr` is absent. `touch` has no free-form `-d` date parser, and `chown` cannot change ownership because the account and filesystem models have only root. `ls` has no recursive mode, color or column layout, and `df` has no human-readable mode. `sort` uses byte order and ASCII case folding, with no locale collation or `-k` field keys. `cut -c` and `tr` operate on bytes, not locale-specific multibyte characters. `test -h` and `test -L` use `lstat`, while normal `stat` follows links with a depth limit. `pwd -L` uses an absolute `$PWD` when it names the same directory, and `pwd -P` uses the physical path returned by `getcwd`. `head` does not accept negative counts, and `echo` does not interpret escapes. `dd` works on files and standard streams; there are no `/dev/zero`, `/dev/null`, `/dev/urandom` or raw block-device nodes, and no per-file `fsync` conversion. The [POSIX compatibility baseline](compatibility.md) makes no claim about these utilities beyond the scenario above.
