# fs

**Fast, small, predictable file search for the command line.**

`fs` is a recursive file searcher focused on doing the everyday work of
`find` with a modern command-line experience, a small self-contained binary,
and predictable memory and runtime behavior. It combines a parallel directory
walker, smart-case matching, ignore-file support, and a fixed-size search
engine that avoids per-entry allocations.

Plain patterns use fast fuzzy subsequence matching by default. Patterns with
regular-expression syntax use a lightweight built-in linear-time matcher, and
`-g` switches to glob matching.

```console
$ fs readme
src/README.md
docs/README.md

$ fs '*.c' -g --type file
src/args.c
src/dir_stack.c
src/main.c
src/output.c
src/regex.c
src/search.c

$ fs '^src/.*\.c$' -p
src/args.c
src/dir_stack.c
src/main.c
src/output.c
src/regex.c
src/search.c
```

## Project direction

`fs` is being built toward one clear goal:

> **Provide the full feature set of `find`, while staying small, fast, and
> predictable in memory use and safety.**

That means preserving the breadth and scriptable precision of a traditional
Unix search tool without inheriting its rough edges or heavy runtime
dependencies. In practice, the project is guided by four commitments:

1. **Complete search semantics** — traversal, path matching, metadata
   predicates, file-type filters, depth limits, logical expressions, and
   safe command execution should cover what users expect from `find`.
2. **Fast in the common case** — parallel traversal and efficient matching
   should make typical searches feel immediate, including in large source
   trees.
3. **Predictable resource usage** — the search path should use bounded
   buffers, fixed-capacity tables, and no per-entry heap allocations.
4. **Safety by construction** — bounds checks, checked arithmetic, explicit
   ownership, narrow synchronization, and sanitizer-tested code are part of
   the design, not afterthoughts.

`fs` is not a wrapper around `find` or a thin benchmark demo. It is an
independent C implementation intended to become a dependable default for
recursive file discovery, filtering, and batch actions.

### Current status

Implemented today:

- parallel, depth-aware recursive traversal
- fuzzy, regex, and glob matching
- smart case and full-path matching
- `.gitignore` / `.ignore` / `.fdignore` support
- hidden-file, ignore-file, and unrestricted controls
- type, extension, size, and modification-time filters
- symlink following with cycle detection
- absolute paths, NUL output, color output, and result limits
- per-match (`-x`) and batch (`-X`) command execution

Planned direction:

- broader `find`-style predicates (ownership, permissions, newer-than, logical
  combinations, pruning, and related search controls)
- richer output and scriptable formatting
- fuller ignore-file compatibility and configurable defaults
- continued expansion of reproducibility, fuzz, and sanitizer testing

See [CLI reference](docs/CLI.md) for the complete current option set and
[Architecture](docs/ARCHITECTURE.md) for implementation details.

## Why `fs`

- **Small:** no regex-library dependency, no runtime services, and no network
  access during configure or build. A stripped Linux x86-64 release binary is
  approximately 63 KiB.
- **Fast:** parallel directory traversal with lazy worker creation, bulk
  directory reads on Linux, and linear-time matching with no backtracking.
- **Predictable:** fixed work buffers and tables keep memory behavior stable;
  the normal traversal and matching path does not allocate per entry.
- **Safe:** checked paths and integer conversions, bounded copies, explicit
  ownership, per-worker scratch spaces, and atomic/mutex-protected shared
  state.
- **Script-friendly:** paths are emitted as plain lines by default, with
  NUL-separated output, absolute paths, and deterministic command-argument
  handling when needed.

## Features

- **Parallel recursive traversal** — lazy worker threads (up to 64) draining a
  shared depth-aware directory stack.
- **Three matching modes**
  - Fuzzy subsequence matching for plain patterns (`fs rdme` matches `README.md`)
  - Linear-time NFA regex matching when the pattern contains regex syntax
  - Glob matching with `-g` / `--glob`
- **Smart case** by default; override with `-s/--case-sensitive` or
  `-i/--ignore-case`.
- **Full-path matching** with `-p/--full-path` (relative path).
- **Ignore files** — `.gitignore`, `.ignore`, and `.fdignore` per directory
  inside Git work trees, global Git ignore files, and custom `--ignore-file`
  files.
- **Hidden/no-ignore controls** — `-H`, `-I`, and `-u`.
- **Sensible default ignores** — hidden files and common noise directories
  such as `.git`, `node_modules`, `build`, and `target`.
- **Filters** — type, extension, size, modification time, and result limit.
- **Safe symlink traversal** — `-L` follows symlinks with fixed-table cycle
  detection.
- **Output controls** — absolute paths, NUL-separated output, color modes,
  a built-in fd-style color palette for common file types/extensions, and
  `LS_COLORS` overrides.
- **Command execution** — `-x` per match and `-X` in one batch.
- **Predictable memory design** — no per-entry heap allocation in the search
  path; fixed buffers and tables for traversal, ignore rules, and cycle
  detection.

## Install and build

### Requirements

- CMake 3.16 or newer
- A C compiler (GCC, Clang, or MSVC)
- POSIX threads on Linux/macOS (Win32 threads on Windows)

There are no regex-library dependencies and no network access is needed during
configure or build.

### Build

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
strip --strip-all build/fs   # optional: reduce release binary size
```

The binary is written to `build/fs` (or `build/fs.exe` on Windows).

The included `Makefile` wraps the configure and build steps:

```bash
make
```

## Usage

```text
fs [PATTERN] [OPTIONS]
```

The search pattern is the first argument when present; options follow it.
Omitting the pattern (`fs`) or passing an empty one (`fs ""`) matches every
entry.

### Common examples

```bash
# Fuzzy subsequence search (smart case)
fs rdme

# Regex search
fs '^test_.*\.c$'

# Glob search
fs '*.c' -g
fs 'src/**/*.c' -g

# Match against the relative path
fs '^src/.*\.c$' -p

# Filter by type and extension
fs '.' -t l
fs '*.c' -g -e c

# Filter by size and modification time
fs '.' --size +10m --changed-within 7d
fs '.' --size -1k --changed-before 30d

# Include hidden files, ignore files, or everything
fs '.' -H
fs '.' -I
fs '.' -u

# Absolute paths, NUL separators, and result limits
fs '*.log' -g -a
fs '*.log' -g -0
fs '*.c' -g --max-results 10

# Execute commands for matches
fs '*.tmp' -g -x rm -- {}
fs '*.log' -g -X wc -l
```

Run `fs --help` for the compact option summary, or see the
[CLI reference](docs/CLI.md) for complete semantics.

## Matching behavior

| Pattern type | Trigger | Behavior |
|---|---|---|
| Fuzzy | Plain text without regex metacharacters | Characters must appear in order as a subsequence |
| Regex | Pattern contains `. ^ $ * + ? ( ) [ ] { } | \` | Linear-time NFA match on the filename, or relative path with `-p` |
| Glob | `-g` / `--glob` | `*`, `?`, `**`, `[...]`, `[!...]`; patterns containing `/` match the relative path |

Smart case is enabled by default: a pattern with no uppercase characters is
matched case-insensitively; a pattern containing uppercase is matched
case-sensitively. Use `-s` or `-i` to force a mode.

The regex engine supports `.`, `^`, `$`, `*`, `+`, `?`, `{m,n}`, grouping,
alternation, character classes, POSIX classes, and common escapes such as
`\d`, `\w`, `\s`, and `\b`. It is linear-time and does not support
backreferences, look-around, or possessive quantifiers.

## Default ignores

Unless `--no-ignore` (`-I`) is set, `fs` skips:

- Hidden entries (unless `-H` is set)
- Built-in noise directories:
  `.git`, `node_modules`, `vendor`, `tmp`, `coverage`, `target`, `build`,
  `dist`, `venv`, `__pycache__`
- Rules from `.gitignore`, `.ignore`, and `.fdignore` in directories inside a
  Git work tree (a directory containing `.git` is detected while traversing)
- Global Git ignore files and `.git/info/exclude`
- Extra files passed with `--ignore-file <PATH>`

Outside a Git work tree, `fs` skips per-directory ignore-file probing
entirely, avoiding three failed file opens in every directory.

Ignore syntax supports blank lines, `#` comments, `!` negation, trailing `/`
for directories, leading `/` anchoring, `*`, `?`, `**`, and character classes.

## Command execution

- `-x, --exec <CMD...>` runs the command once per match. `{}` is replaced by
  the matched path; if `{}` is omitted, the path is appended. Everything after
  `-x` is treated as the command.
- `-X, --exec-batch <CMD...>` collects all matches and runs the command once.
  Each `{}` is expanded to all matched paths; otherwise all paths are appended.
  The command is not run when there are no matches.

## Documentation

- [Documentation index](docs/README.md)
- [CLI reference](docs/CLI.md)
- [Architecture and implementation notes](docs/ARCHITECTURE.md)
- [Memory safety and robustness](docs/MEMORY_SAFETY.md)
- [Benchmarks](docs/BENCHMARKS.md)

Run the bundled benchmark script on any directory:

```bash
./benchmark.sh --dir /path/to/project
./benchmark.sh --dir . --runs 10 --format csv > results.csv
```

## Platform support

- **Linux** — direct `getdents64(2)` directory reading, pthread workers.
- **macOS** — `readdir(3)` traversal, pthread workers.
- **Windows** — `FindFirstFileA` traversal, Win32 threads and critical
  sections.

The Linux path is the primary development and benchmark target.

## Contributing

Contributions should preserve the project's core constraints: linear-time
matching, bounded search-path memory, explicit error handling, and portable C
with no network-fetched dependencies. Before submitting a change:

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
./build/fs --help
```

For behavior changes, update the relevant document under [`docs/`](docs/) and
add or update benchmark/sanitizer evidence when performance or safety is
affected.

## License

See [LICENSE](LICENSE).
