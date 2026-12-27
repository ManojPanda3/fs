# Memory safety and robustness

`fs` is written in C, so memory safety comes from explicit bounds checks,
fixed-size data structures, clear ownership rules, and narrow concurrency
critical sections rather than a managed runtime. This document describes the
current guarantees and known limits.

## Design goals

1. **Predictable memory in the search hot path** — no per-entry allocation.
2. **Bounded work buffers** — paths, directory reads, output lines, ignore
   rules, and traversal stacks have fixed capacities.
3. **Checked integer arithmetic** — parsed sizes, durations, allocations, and
   offsets are validated before use.
4. **Safe parallelism** — shared mutable state is protected by mutexes or C11
   atomics; thread-local buffers and regex scratch workspaces are not shared.
5. **Safe process execution** — commands are invoked with `execvp`/`_spawnvp`
   argument arrays, not through a shell.

## Fixed-size structures

| Structure | Bound |
|---|---|
| Directory stack | 64 KiB arena, 512 entries, 4096-byte path copy buffer |
| Ignore rules | 1024 rules, pattern max 255 bytes |
| Ignore groups | 256 base directories, base path max 511 bytes |
| Ignore hash table | 512 open-addressed slots |
| Symlink visited table | 8192 `(dev, ino)` slots |
| Worker threads | 64 including the main worker |
| Worker raw directory buffer | 32 KiB |
| Worker output buffer | 32 KiB |
| Worker regex scratch | at most 64 KiB per worker |
| Compiled regex | 4096 AST nodes / 4096 NFA states max |
| `-x` command arguments | 256 |
| Search pattern | 1024 characters |
| Extensions / ignore files | 64 / 32 |

When a fixed table is full:

- Extra directory pushes are silently dropped; the search continues.
- Extra ignore rules or ignore groups are ignored.
- If the visited table fills, unseen directories are skipped to avoid
  unbounded symlink traversal.
- Oversized ignore patterns or base paths are skipped.

These policies avoid overflow and unbounded allocation, at the cost of
dropping excess entries in extreme cases.

## Path and buffer handling

- `join_path()` computes the required length before copying and rejects output
  that does not fit in the destination buffer.
- Relative and absolute path buffers are `PATH_MAX` (4096 bytes on Linux).
  Entries whose full path exceeds the buffer are skipped.
- Output lines are size-checked in `out_line()`:
  - overlong lines are rejected rather than truncated
  - buffered data is flushed before a line that would not fit
  - each worker writes only to its own `struct out_buf`
- Ignore files are read with bounded `fgets()` into a fixed 1024-byte line
  buffer; overlong lines are naturally split and parsed as separate lines.
- Directory reads use a fixed 32 KiB buffer and validate `d_reclen` against
  zero before advancing. `getdents64()` errors are reported and stop that
  directory.
- String copies in ignore-rule loading, color parsing, and option handling
  check destination capacities before copying.
- `snprintf()` is used for paths and ANSI code formatting.

## Integer and allocation checks

- Size parsing uses `strtoull` with `errno` checks and verifies
  `value <= ULLONG_MAX / multiplier` before multiplying.
- Duration parsing uses `strtoll` and verifies
  `n <= LLONG_MAX / multiplier` before multiplying.
- Fixed capacities are checked before indexing (`extensions`,
  `ignore_files`, ignore rules/groups, visited table, directory stack).
- Atomic result counting uses unsigned `size_t` and prevents output beyond
  `--max-results`.
- `-X` batch allocation checks for addition and multiplication overflow before
  sizing the argument pointer array, and checks every `malloc`/`realloc`
  result.
- `run_command_batch()` frees its temporary argument array on both success and
  failure paths.

## Heap ownership

Heap allocations are limited to:

- Compiled regex AST/NFA (allocated at startup, freed by `free_regex()`) and
  per-worker regex scratch (allocated at worker start, freed at teardown)
- Worker thread resources managed by pthreads or the Windows API
- `-X` collected paths and command argument array
- Temporary ignore-file stream buffers managed by libc `fopen`/`fdopen`

All allocated resources are released on normal exit paths:

- Worker scratch is freed when each worker exits
- Compiled regex and scratch are freed in `free_regex()` / worker teardown
- Batch paths are freed after the batch command runs
- File descriptors are closed on error and success paths
- Queue and ignore mutexes/condition variables are destroyed after joins

## Concurrency safety

### Queue and traversal

- The directory stack, `busy`/`stop` flags, worker list, visited table, and
  batch path list are protected by the queue mutex (pthread mutex or Windows
  critical section).
- Condition-variable waits always hold the mutex; signal/broadcast occurs
  after state changes.
- A fixed `visited_set` is checked and updated under the same queue lock when
  `-L` is enabled.

### Workers

- Each worker has its own output buffer and raw directory-read buffer.
- Each worker allocates its own regex scratch for the shared read-only compiled
  NFA. Scratch workspaces are never shared between threads, and regex matching
  performs no heap allocation.
- Result counting and early stop use C11 atomics (`result_count`,
  `abort_search`) with acquire/release ordering.

### Ignore store

- Rules are appended by writers while holding `ignore_mutex` (or the Windows
  critical section).
- Groups and rules are published using release stores and read with acquire
  loads:
  - hash table slots are atomic group indices
  - rule lists use atomic `head` and `next` links
  - rule fields are fully initialized before the link/index is published
- Rule lists are append-only; readers only traverse published nodes.
- Each directory computes its applicable ancestor ignore groups once before
  enumerating entries, reducing repeated lookups and race surface.

## Process execution

- `-x` and `-X` build `argv` arrays directly and call `execvp()` (POSIX) or
  `_spawnvp()` (Windows).
- Paths are passed as single arguments, so spaces, semicolons, and quotes in
  filenames are not interpreted by a shell.
- If a command is user-supplied, running it is intentional; `fs` does not
  sandbox child processes.

## Platform-specific checks

- **Linux/macOS**: `fstatat`, `fstat`, `openat`, and `fopen` return values are
  checked throughout. Errors opening traversed directories are reported to
  stderr without affecting other workers.
- **Windows**: `FindFirstFileA` handles `INVALID_HANDLE_VALUE` and closes
  handles through `FindClose`; `CreateThread` failures stop worker spawning
  safely; critical sections and condition variables are initialized and
  cleaned up in `read_batch()`.
- Symlink loops are broken by `(dev, ino)` detection under `-L`.

## Known limits and testing recommendations

`fs` is not formally verified and does not use a memory-safe language for its
own traversal code. Memory safety depends on the checks described above and on
the correctness of the C standard library. The built-in regex parser and NFA
simulator use fixed-capacity state arrays and per-match bounds checks; invalid
or overly complex patterns are rejected before traversal starts.

Recommended verification when changing code:

```bash
# Typical ASan/UBSan build:
cmake -B build-sanitize -S . -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build-sanitize -j
ASAN_OPTIONS=detect_leaks=1 ./build-sanitize/fs '.+' --color never
```

Test at least:

- deeply nested and long paths near `PATH_MAX`
- cyclic symlinks with `-L`
- malformed and large ignore files
- patterns at and beyond the 1024-character limit, malformed regexes, and
  patterns exceeding the NFA limits
- `-X` with many matches and large argument counts
- multiple threads (`-j 1`, default, `-j 64`) with `--max-results`
- invalid options and missing/unreadable directories
