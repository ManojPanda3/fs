# Architecture

`fs` is organized into small C modules with a shared header directory.

```text
include/
  args.h        CLI option struct and parse entry points
  dir_stack.h   fixed-size depth-aware directory stack
  output.h      buffered line writer
  regex.h       fuzzy/regex/glob matching entry points
  search.h      search entry point
src/
  args.c        argument parsing and help
  dir_stack.c   stack push/pop implementation
  main.c        program startup
  output.c      buffered stdout writer
  regex.c       built-in regex compiler/NFA matcher, fuzzy and glob matchers
  search.c      traversal, ignore engine, threading, filters, exec, color
```

## High-level flow

```text
main
 ├─ get_args()             parse CLI into struct arg_processed
 ├─ process_args()         print help if requested
 ├─ compile_regex()        pick fuzzy/regex/glob; compile regex NFA
 ├─ reg_search()
 │    ├─ initialize shared state, ignore store, queue, locks
 │    ├─ load global/custom ignore files
 │    ├─ push root directory
 │    ├─ worker_run() on the main thread
 │    │    ├─ pop directory
 │    │    ├─ enumerate entries
 │    │    ├─ process each entry (ignore/filter/match/output/exec)
 │    │    └─ push matching child directories
 │    ├─ join worker threads
 │    └─ run -X batch command if needed
 └─ free_regex()
```

## Worker and queue model

Traversal uses a shared work queue containing a fixed-size `struct dir_stack`
and a mutex/condition-variable pair:

- The main thread starts as a worker and pushes the root directory.
- When a worker pushes a child directory and there are more pending tasks than
  idle workers, it lazily creates another worker using `pthread_create` on
  POSIX or `CreateThread` on Windows.
- The number of workers is bounded by `-j/--threads` and by
  `MAX_THREADS_LIMIT` (64).
- Workers pop directories until the stack is empty and no workers are busy,
  then signal completion.
- The directory stack is fixed-size (64 KiB arena, 512 entries). A full stack
  silently drops new directory pushes without failing the search.

Each worker owns:

- A 32 KiB output buffer (`struct out_buf`)
- A 32 KiB raw directory-read buffer
- A per-thread regex scratch workspace allocated once from the shared,
  read-only compiled NFA

Scratch workspace is not shared between workers, so regex matching allocates
nothing and has no cross-thread mutable state.

## Traversal backends

### Linux

- Opens directories with `open(..., O_DIRECTORY | O_CLOEXEC)`.
- Reads entries in bulk with `getdents64(2)`.
- Uses `d_type` from the directory entry when available.
- Calls `fstatat` only when metadata is required:
  - `DT_UNKNOWN`
  - executable or empty type filters
  - color is enabled for regular files
  - size or time filters are active
- Loads per-directory ignore files relative to the open directory fd with
  `openat`/`fdopen` only when `--read-ignore-files` is enabled. By default no
  per-directory ignore probes are issued and no Git-work-tree detection is
  performed.

### macOS

- Uses `opendir`/`readdir` and `fstatat` with the same lazy metadata policy.
- Uses pthread workers.

### Windows

- Uses `FindFirstFileA`/`FindNextFileA` for traversal.
- Uses `CreateThread`, `CRITICAL_SECTION`, and `CONDITION_VARIABLE` for the
  work queue.
- Uses `_spawnvp` for `-x`/`-X`.
- Reads file size and modification time from `WIN32_FIND_DATAA`.

## Matching

### Fuzzy

`fuzzy_match()` performs an ASCII subsequence scan. It optionally folds case
with `tolower`. It is used when the pattern has no regex metacharacters and
`-g` is not set.

### Built-in regex engine

`compile_regex()` parses the pattern into an AST, compiles it to a compact
Thompson NFA instruction array, and shares the resulting immutable program
across workers. The parser supports the common PCRE-style subset needed for
file-name and path matching: literals, `.`, anchors, groups, alternation,
character/POSIX classes, escapes, and bounded or unbounded quantifiers.

Matching simulates the NFA with a per-worker scratch workspace:

- linear time in text length times active NFA states; no backtracking
- 256-bit character-class bitsets for classes and case folding
- a scan-anywhere prefix loop only for unanchored patterns; patterns starting
  with `^` match only from offset zero
- fixed limits of 4096 AST nodes and 4096 NFA states, with static byte limits
- matching is byte-oriented and DOTALL-style (`.` includes newline)

No regex library is linked, which keeps the stripped binary around 63 KiB on
Linux x86-64 while still handling short file names and paths efficiently.

### Glob

`fs_glob_match()` implements `*`, `?`, `**`, `**/`, character classes, and
escapes. It is used for `-g` patterns and for ignore rules that require
wildcard matching. Ignore rules also classify patterns into fast literal,
suffix, prefix, and contains forms.

## Ignore engine

Ignore support is designed for low overhead and fixed memory:

- `struct ignore_store` is a static fixed-budget store:
  - 1024 rules
  - 256 rule groups keyed by the ignore file's base directory
  - a 512-slot open-addressed hash table for base-directory lookup
  - each rule is 256-byte pattern storage plus metadata
- Rules are grouped by the directory containing the ignore file.
- The matching code computes the applicable ancestor groups once per directory
  during traversal, then checks only those groups for each entry.
- Rule lists are published using C11 atomics (`memory_order_release` /
  `memory_order_acquire`) and writer-side mutex protection, allowing workers
  to read safely while other directories are being processed.
- Each group preserves insertion order; ancestor groups run before descendant
  groups, so negation follows normal parent→child precedence.
- Rules are classified at load time:
  - literal compare
  - suffix compare (`*.ext`)
  - prefix compare (`prefix*`)
  - substring compare (`*mid*`)
  - full recursive glob fallback

The first pass adds default hidden filtering and the built-in ignored
directory list. Ignore files are only loaded when `--no-ignore` is not set.
Per-directory `.gitignore`, `.ignore`, and `.fdignore` files (and global Git
ignore files) additionally require `--read-ignore-files`; custom
`--ignore-file` inputs are loaded whenever `--no-ignore` is not set.

## Symlink cycle detection

With `-L`, workers add each opened directory's `(st_dev, st_ino)` to a shared
fixed-size open-addressed visited table (8192 slots) protected by the queue
lock. Directories already present are skipped. If the table fills, new
directories are skipped to avoid unbounded traversal.

## Output and color

- Output is buffered per worker in 32 KiB chunks.
- Lines are emitted with a configurable terminator (`\n` or `\0`).
- ANSI color codes are selected by entry kind and, for regular files, a
  built-in palette of common extensions and filenames (fixed tables of 128
  extension rules and 32 name rules).
- `LS_COLORS` parsing supports two-character type keys, reset (`rs`), and
  `*.ext` extension color rules, overriding matching built-in colors.
- Color auto-detection honors `NO_COLOR` and `isatty(STDOUT_FILENO)`.

## Command execution

- `-x` builds a fixed argument array (up to 256 arguments) and runs the command
  for each result synchronously from the worker.
- `-X` appends copies of matched paths to a dynamic shared list under the queue
  lock. After workers join, the command is spawned once with all paths.
- `{}` placeholders are replaced in both modes; if none exists, paths are
  appended.

## Memory model

Traversal and filtering use fixed storage for predictable memory behavior:

| Structure | Capacity |
|---|---|
| Directory stack arena | 64 KiB / 512 entries |
| Ignore rules | 1024 |
| Ignore groups | 256 |
| Ignore group hash table | 512 |
| Symlink visited table | 8192 entries |
| Worker output buffer | 32 KiB per worker |
| Directory read buffer | 32 KiB per worker |
| Worker threads | 64 max |
| `-x` command arguments | 256 max |

Heap allocations occur for the compiled regex and per-worker regex scratch,
per-worker thread stacks (managed by the OS/pthreads), and `-X` result paths.
There are no per-entry heap allocations in the normal traversal/output path.
