# CLI reference

```text
fs [PATTERN] [OPTIONS]
```

`PATTERN` is the first argument when present and may be at most 1024
characters. If `PATTERN` is omitted or empty (`fs` or `fs ""`), every entry
matches. Searching starts in the current working directory.

## Matching modes

### Fuzzy matching (default for plain patterns)

If `PATTERN` contains none of `. ^ $ * + ? ( ) [ ] { } | \`, `fs` treats it
as a fuzzy subsequence pattern. Every character in the pattern must appear in
the searched text in the same order, but not necessarily contiguously.

```bash
fs rdme    # matches README.md
fs cmak    # matches CMakeLists.txt
```

Smart case applies: lowercase-only patterns are case-insensitive; patterns
containing uppercase are case-sensitive.

### Regex matching

If `PATTERN` contains regex metacharacters, `fs` compiles it with its built-in
linear-time Thompson NFA engine and matches each candidate entry. Matching is
against the basename by default, or the relative path with `-p`.

```bash
fs '^src/.*\.c$' -p
fs 'test_[0-9]+\.c$'
```

Supported syntax includes `.`, `^`, `$`, `*`, `+`, `?`, `{m,n}`, `(...)`
and `(?:...)`, alternation `|`, character classes `[...]` and POSIX classes
such as `[[:digit:]]`, escapes `\d`, `\w`, `\s`, `\b`, `\xHH`, and
`\Q...\E`. Lazy quantifiers are accepted. Matching is byte-oriented and `.`
matches newline (DOTALL-style). Smart case makes lowercase-only patterns
case-insensitive. Patterns that can match the empty string are allowed, so
`fs '.*'` behaves like `fs ""`.

Look-around, backreferences, and possessive quantifiers are not supported and
produce an invalid-regex error. Patterns are limited to 1024 characters and
4096 compiled NFA states.

### Glob matching

`-g` / `--glob` treats `PATTERN` as a glob instead of fuzzy/regex.

Supported syntax:

- `*` — any characters except path separators
- `**` — any characters including path separators
- `**/` — zero or more directories
- `?` — one character except a path separator
- `[...]` / `[!...]` / `[^...]` — character classes and ranges
- `\` — escape the next character

If a glob pattern contains `/`, it automatically matches against the relative
path. Otherwise it matches the basename. Smart case still applies.

```bash
fs '*.c' -g
fs 'src/**/*.c' -g
fs '*.{c,h}' -g       # braces are literal in the glob matcher
```

## Options

### Type and pattern filters

| Option | Description |
|---|---|
| `-t, --type <TYPE>` | Filter by entry type. Repeatable or comma-separated. |
| `-e, --extension <EXT>` | Filter by extension, case-insensitive. Repeatable. |
| `-g, --glob` | Interpret the pattern as a glob. |
| `-p, --full-path` | Match against the relative path instead of basename. |
| `-s, --case-sensitive` | Force case-sensitive matching. |
| `-i, --ignore-case` | Force case-insensitive matching. |

Type values:

- `f`, `file` — regular file
- `d`, `dir`, `directory` — directory (and with `-L`, symlinks to directories)
- `l`, `symlink` — symbolic link
- `x`, `executable` — executable
- `e`, `empty` — empty file or empty directory
- `s`, `socket` — socket
- `p`, `pipe`, `fifo` — pipe/FIFO
- `b`, `block`, `block-device` — block device
- `c`, `char`, `char-device` — character device

`-e` strips leading dots from the supplied extension and matches the suffix
after the final `.` case-insensitively. Multiple values are allowed:

```bash
fs '.*' --type file -e c -e h
fs '.' -t d,l
```

### Traversal

| Option | Default | Description |
|---|---|---|
| `-d, --max-depth <N>` | unlimited | Maximum traversal depth; depth 1 is the current directory. |
| `-j, --threads <N>` | CPU count | Worker thread limit, clamped to 1–64. |
| `-L, --follow` | off | Follow symlinked directories with cycle detection. |

### Entry filters

| Option | Description |
|---|---|
| `-S, --size <SPEC>` | Size filter: `[+-]<N>[b|k|m|g|t]`. |
| `--changed-within <D>` | Entries modified within duration `D`. |
| `--changed-before <D>` | Entries older than duration `D`. |

Size units are binary: `b` = 1, `k` = 1024, `m` = 1024², `g` = 1024³,
`t` = 1024⁴. A leading `+` means minimum size, `-` means maximum size, and no
prefix means exact size.

Durations accept `s`, `min`/`m`, `h`, `d`, `w`, `M`/`month` (30 days), and
`y`/`year` (365 days). A number without a unit is seconds.

```bash
fs '.' --size +10m
fs '.' --size -1k --changed-before 30d
fs '.' --changed-within 2h
```

### Hidden and ignore handling

| Option | Description |
|---|---|
| `-H, --hidden` | Include hidden entries (names starting with `.`). |
| `-I, --no-ignore` | Disable built-in ignored directories and ignore files. |
| `--read-ignore-files` | Read per-directory `.gitignore`, `.ignore`, and `.fdignore` files, plus global Git ignore files. |
| `-u, --unrestricted` | Alias for `--hidden --no-ignore`. |
| `--ignore-file <PATH>` | Load an extra ignore file (repeatable, up to 32). |

Default ignore sources:

1. Built-in directory names:
   `.git`, `node_modules`, `vendor`, `tmp`, `coverage`, `target`, `build`,
   `dist`, `venv`, `__pycache__`
2. Files from `--ignore-file` (always loaded unless `--no-ignore` is set)
3. With `--read-ignore-files` only:
   - `.gitignore`, `.ignore`, and `.fdignore` in every traversed directory
   - Global Git ignore files:
     - `$XDG_CONFIG_HOME/git/ignore`
     - otherwise `$HOME/.config/git/ignore`
     - `$HOME/.gitignore_global`
     - `.git/info/exclude` under the current working directory

Without `--read-ignore-files`, `fs` does not probe for per-directory ignore
files. `--no-ignore` disables all ignore-file loading, including custom
`--ignore-file` inputs.

Ignore files use Git-ignore-style syntax:

- blank lines and lines starting with `#` are ignored
- `!pattern` negates an earlier match
- a trailing `/` limits the rule to directories
- a leading `/` anchors the rule to the ignore file's directory
- patterns without `/` match the entry basename
- patterns with `/` match the relative path from the ignore file's directory
- `*`, `?`, `**`, and `[...]` are supported

Directory ignore rules apply only within their directory subtree. A negative
rule cannot re-include a file inside an already-ignored directory.

The ignore engine has fixed capacities: 1024 rules and 256 distinct base
directories. Additional rules or groups beyond these limits are silently
ignored.

### Output

| Option | Description |
|---|---|
| `-a, --absolute-path` | Print absolute paths. |
| `-0, --print0` | Terminate each result with NUL instead of newline. |
| `--max-results <N>` | Stop once `N` matching entries have been emitted. |
| `-c, --color <WHEN>` | `auto`, `always`, or `never`; `--color=WHEN` is also accepted. |

Color behavior:

- `auto` enables color only when stdout is a TTY and `NO_COLOR` is unset
- `always` forces color
- `never` disables color
- A built-in palette colors directories, links, executables, common source
  and document extensions, and common filenames even when `LS_COLORS` is unset
  (for example in fish)
- `LS_COLORS` overrides built-in colors for `di`, `ln`, `ex`, `pi`, `so`, `bd`,
  `cd`, `fi`, `rs`, and `*.ext=...` rules
- Output uses ANSI escape codes and the configured reset code

Output order is not guaranteed when multiple workers are active.

### Command execution

| Option | Description |
|---|---|
| `-x, --exec <CMD...>` | Run `CMD` once per match. |
| `-X, --exec-batch <CMD...>` | Run `CMD` once with all matched paths. |

`-x` and `-X` consume all remaining arguments as the command. `{}` is replaced
by the path (or by each path in batch mode). If no `{}` appears, `{}` is
appended. On POSIX, commands are run with `fork`/`execvp`; on Windows,
`_spawnvp` is used.

Limits:

- `-x` allows at most 256 command arguments and runs synchronously per match.
- `-X` stores matched paths in a dynamically grown list and executes after
  traversal completes. It is not run if there are no matches.

### Help

| Option | Description |
|---|---|
| `-h, --help` | Print help and exit. |

## Exit status

- `0` — search completed successfully (including zero matches)
- `1` — invalid arguments, compile error, traversal/error failure, or failed
  exec command

## Limits and defaults

- Maximum pattern length: 1024 characters
- Default threads: online CPU count, clamped to 64
- Maximum extensions: 64
- Maximum ignore files: 32
- Directory stack: at most 512 queued directories; deeper pushes are dropped
  silently
- Visited symlink table: 8192 slots
