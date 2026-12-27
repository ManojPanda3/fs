# Benchmarks

These numbers are indicative and depend heavily on hardware, kernel state,
storage, the directory tree, and the ignore rules in that tree. Results shown
below were collected on a warm page cache.

## Environment

- OS: Linux 7.3.8-1-cachyos x86_64
- CPU: AMD Ryzen 3 3250U, 4 logical CPUs
- Compiler: GCC 16.2.1
- CMake: 4.5.1
- Tools compared:
  - `fs` built from this repository (`build/fs`)
  - `fd` 10.5.2
  - `fdf` 0.9.8

## Methodology

- Search pattern: `.+` (match every entry) in all tools.
- Output redirected to `/dev/null`.
- Three warm-up runs followed by seven measured runs.
- Each timeout measured wall-clock time around the process execution.
- Time includes process startup, traversal, ignore processing, matching, and
  writing output to `/dev/null`.
- Values below are the sorted measured runs in milliseconds; medians are noted
  in the discussion.

### Reproduce

Use the bundled script (runs warm-ups, repeated measurements, result counts,
min/median/mean/max, and command legends):

```bash
./benchmark.sh --dir /tmp/opencode/bench
./benchmark.sh --dir /home/manoj/Projects --runs 7 --warmups 3
./benchmark.sh --dir . --tools fs,fd --format csv > results.csv
```

Or run the commands manually:

```bash
F=/home/manoj/Projects/fs/build/fs

# Dataset A: 10,200-entry synthetic tree
cd /tmp/opencode/bench
$F '.+' --color never >/dev/null
$F '.+' -j 1 --color never >/dev/null
fd '.+' >/dev/null
fdf '.+' >/dev/null

# Dataset B: user project tree
cd /home/manoj/Projects
$F '.+' --color never >/dev/null
$F '.+' -j 1 --color never >/dev/null
fd '.+' >/dev/null
fdf '.+' >/dev/null
```

The benchmark trees are not part of the repository and are not shipped with
it. Use any large tree for your own comparison, and compare result counts
because ignore policies differ between tools.

## Dataset A: synthetic tree

Tree size: 10,200 entries. All tools returned 10,200 results.

| Tool | Command | Measured runs (ms) | Median |
|---|---|---:|---:|
| `fs` (auto threads) | `fs '.+' --color never` | 8, 8, 8, 8, 8, 8, 9 | **8 ms** |
| `fs` (`-j 1`) | `fs '.+' -j 1 --color never` | 12, 12, 12, 13, 15, 17, 18 | **13 ms** |
| `fd` | `fd '.+'` | 17, 18, 18, 19, 19, 19, 20 | **19 ms** |
| `fdf` | `fdf '.+'` | 9, 9, 9, 9, 9, 9, 10 | **9 ms** |

On this small warm tree, `fs` with auto threads is comparable to `fdf` and
about 2× faster than `fd` in this setup. Multithreading improves `fs` from a
median of ~13 ms single-threaded to ~8 ms auto-threaded.

## Dataset B: project tree

Tree under `/home/manoj/Projects` with mixed source repositories, ignore files,
hidden directories, and build trees. Result counts differ because each tool
has different default ignore behavior:

| Tool | Results |
|---|---:|
| `fs` | 52,168 |
| `fd` | 52,879 |
| `fdf` | 52,867 |

| Tool | Command | Measured runs (ms) | Median |
|---|---|---:|---:|
| `fs` (auto threads) | `fs '.+' --color never` | 66, 68, 68, 68, 68, 68, 73 | **68 ms** |
| `fs` (`-j 1`) | `fs '.+' -j 1 --color never` | 174, 176, 178, 182, 182, 190, 195 | **182 ms** |
| `fd` | `fd '.+'` | 74, 74, 75, 77, 77, 79, 119 | **77 ms** |
| `fdf` | `fdf '.+'` | 62, 62, 62, 62, 62, 63, 64 | **62 ms** |

After optimizing the ignore engine, `fs` is in the same range as `fdf` and
`fd` on this larger tree, while retaining its fixed-memory design and default
ignore behavior. The earlier flat ignore-rule scan took roughly 210–340 ms on
this tree; grouping rules by base directory and adding literal/suffix/prefix/
substring fast paths removed that bottleneck.

## Startup latency

Measured in an empty directory with the same output redirection, five runs:

| Tool | Command | Measured runs (ms) |
|---|---|---:|
| `fs` | `fs '.+' --color never` | 7, 7, 7, 7, 6 |
| `fd` | `fd '.+'` | 14, 13, 13, 13, 13 |
| `fdf` | `fdf '.+'` | 7, 9, 9, 7, 8 |

`fs` startup is dominated by process startup and directory setup. Regex
patterns are compiled to a small in-process NFA without loading an external
regex library, and plain fuzzy/glob patterns skip regex compilation entirely.

## Notes

- Absolute times vary by machine and tree; relative ordering on the synthetic
  tree has been stable across repeated runs on this machine.
- Ignore files change both result sets and traversal cost. In particular, `fs`
  ignores a built-in list of noise directories even without `.gitignore` files.
- Running under heavy background load can produce outliers (for example, the
  119 ms run above).
- For a fair comparison on a specific project, run both tools with equivalent
  hidden/ignore flags and verify that result counts match.
