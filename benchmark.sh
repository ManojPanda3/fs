#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FS_BIN="${FS_BIN:-$ROOT/build/fs}"
TARGET_DIR=""
PATTERN=".+"
RUNS=7
WARMUPS=3
TOOLS="fs,fs-j1,fd,fdf"
FORMAT="markdown"

usage() {
  cat <<'EOF'
Usage: ./benchmark.sh [OPTIONS] [DIRECTORY]

Benchmark fs against fd and fdf on a directory tree. Output goes to stdout;
results are written only to /dev/null during timing.

Options:
  --dir <PATH>        Directory to search (default: current directory)
  --pattern <REGEX>   Pattern passed to every tool (default: .+)
  --runs <N>          Measured runs per tool (default: 7)
  --warmups <N>       Warm-up runs per tool (default: 3)
  --tools <LIST>      Comma-separated tools: fs,fs-j1,fd,fdf
                      (default: fs,fs-j1,fd,fdf)
  --fs-bin <PATH>     Path to fs binary (default: <repo>/build/fs)
  --format <TYPE>     markdown or csv (default: markdown)
  -h, --help          Show this help and exit

Environment:
  FS_BIN              Default fs binary path
  BENCH_DIR           Default target directory
  BENCH_TOOLS         Default tools list

Examples:
  ./benchmark.sh --dir /path/to/project
  ./benchmark.sh --dir /path/to/project --runs 10 --warmups 3
  ./benchmark.sh --dir . --format csv > results.csv
EOF
}

die() {
  printf 'benchmark.sh: %s\n' "$*" >&2
  exit 1
}

is_uint() {
  [[ "$1" =~ ^[0-9]+$ ]]
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dir)
      [[ $# -ge 2 ]] || die "--dir requires a path"
      TARGET_DIR="$2"
      shift 2
      ;;
    --pattern)
      [[ $# -ge 2 ]] || die "--pattern requires a value"
      PATTERN="$2"
      shift 2
      ;;
    --runs)
      [[ $# -ge 2 ]] || die "--runs requires a number"
      RUNS="$2"
      shift 2
      ;;
    --warmups)
      [[ $# -ge 2 ]] || die "--warmups requires a number"
      WARMUPS="$2"
      shift 2
      ;;
    --tools)
      [[ $# -ge 2 ]] || die "--tools requires a list"
      TOOLS="$2"
      shift 2
      ;;
    --fs-bin)
      [[ $# -ge 2 ]] || die "--fs-bin requires a path"
      FS_BIN="$2"
      shift 2
      ;;
    --format)
      [[ $# -ge 2 ]] || die "--format requires a value"
      FORMAT="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    --)
      shift
      break
      ;;
    -*)
      die "unknown option: $1"
      ;;
    *)
      [[ -z "$TARGET_DIR" ]] || die "unexpected argument: $1"
      TARGET_DIR="$1"
      shift
      ;;
  esac
done

if [[ $# -gt 0 ]]; then
  [[ -z "$TARGET_DIR" && $# -eq 1 ]] || die "unexpected extra arguments"
  TARGET_DIR="$1"
fi

if [[ -z "$TARGET_DIR" ]]; then
  TARGET_DIR="${BENCH_DIR:-.}"
fi

is_uint "$RUNS" && [[ "$RUNS" -ge 1 ]] || die "--runs must be a positive integer"
is_uint "$WARMUPS" || die "--warmups must be a non-negative integer"
[[ -n "$PATTERN" ]] || die "--pattern cannot be empty"
[[ "$FORMAT" == "markdown" || "$FORMAT" == "csv" ]] ||
  die "--format must be markdown or csv"
[[ -d "$TARGET_DIR" ]] || die "directory not found: $TARGET_DIR"
TARGET_DIR="$(cd "$TARGET_DIR" && pwd)"

case "$FS_BIN" in
  /*) ;;
  *) FS_BIN="$PWD/$FS_BIN" ;;
esac

IFS=',' read -r -a TOOL_LIST <<< "$TOOLS"
[[ ${#TOOL_LIST[@]} -gt 0 ]] || die "no tools specified"

validate_tool() {
  case "$1" in
    fs|fs-j1)
      [[ -x "$FS_BIN" ]] ||
        die "fs binary not found or not executable: $FS_BIN (build with: cmake --build build)"
      ;;
    fd)
      command -v fd >/dev/null 2>&1 || die "fd not found in PATH"
      ;;
    fdf)
      command -v fdf >/dev/null 2>&1 || die "fdf not found in PATH"
      ;;
    *)
      die "unknown tool '$1' (expected fs, fs-j1, fd, or fdf)"
      ;;
  esac
}

for tool in "${TOOL_LIST[@]}"; do
  tool="${tool//[[:space:]]/}"
  [[ -n "$tool" ]] || die "empty tool name in --tools"
  validate_tool "$tool"
done

# Normalize tool list after validation.
for i in "${!TOOL_LIST[@]}"; do
  TOOL_LIST[$i]="${TOOL_LIST[$i]//[[:space:]]/}"
done

now_us() {
  if [[ -n "${EPOCHREALTIME:-}" ]]; then
    local value="${EPOCHREALTIME/,/.}"
    local sec="${value%.*}"
    local frac="${value#*.}"
    frac="${frac}000000"
    frac="${frac:0:6}"
    NOW_US=$((10#$sec * 1000000 + 10#$frac))
  else
    local ns
    ns="$(date +%s%N 2>/dev/null)" || die "no microsecond clock available"
    [[ "$ns" =~ ^[0-9]+$ ]] || die "date does not support nanosecond timestamps"
    NOW_US=$((ns / 1000))
  fi
}

run_tool() {
  local tool="$1"
  case "$tool" in
    fs)
      "$FS_BIN" "$PATTERN" --color never
      ;;
    fs-j1)
      "$FS_BIN" "$PATTERN" -j 1 --color never
      ;;
    fd)
      fd "$PATTERN"
      ;;
    fdf)
      fdf "$PATTERN"
      ;;
  esac
}

count_results() {
  local tool="$1"
  local count
  count="$(run_tool "$tool" 2>/dev/null | wc -l | tr -d ' ')"
  printf '%s\n' "$count"
}

print_header() {
  local host cpu_count cpu_model
  host="$(uname -srm)"
  cpu_count="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo unknown)"
  cpu_model="$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | sed 's/^[^:]*:[[:space:]]*//' || true)"
  [[ -n "$cpu_model" ]] || cpu_model="unknown"

  if [[ "$FORMAT" == "csv" ]]; then
    printf '# host=%s, cpus=%s, cpu=%s, dir=%s, pattern=%s, runs=%s, warmups=%s\n' \
      "$host" "$cpu_count" "$cpu_model" "$TARGET_DIR" "$PATTERN" "$RUNS" "$WARMUPS" >&2
    printf 'tool,results,min_ms,median_ms,mean_ms,max_ms\n'
  else
    printf '# fs benchmark\n\n'
    printf -- '- Host: `%s`\n' "$host"
    printf -- '- CPUs: `%s`\n' "$cpu_count"
    printf -- '- CPU model: `%s`\n' "$cpu_model"
    printf -- '- Directory: `%s`\n' "$TARGET_DIR"
    printf -- '- Pattern: `%s`\n' "$PATTERN"
    printf -- '- Measured runs: `%s` (warm-ups: `%s`)\n\n' "$RUNS" "$WARMUPS"
    printf '| Tool | Results | Min (ms) | Median (ms) | Mean (ms) | Max (ms) |\n'
    printf '|---|---:|---:|---:|---:|---:|\n'
  fi
}

print_commands() {
  if [[ "$FORMAT" == "csv" ]]; then
    return
  fi
  printf '\nCommands:\n'
  printf -- '- `fs`: `%s "%s" --color never`\n' "$FS_BIN" "$PATTERN"
  printf -- '- `fs-j1`: `%s "%s" -j 1 --color never`\n' "$FS_BIN" "$PATTERN"
  printf -- '- `fd`: `fd "%s"`\n' "$PATTERN"
  printf -- '- `fdf`: `fdf "%s"`\n' "$PATTERN"
}

print_header

for tool in "${TOOL_LIST[@]}"; do
  printf 'Running %s: %s warm-up(s), %s measured run(s)...\n' \
    "$tool" "$WARMUPS" "$RUNS" >&2

  for ((i = 0; i < WARMUPS; i++)); do
    run_tool "$tool" >/dev/null 2>&1 || die "$tool failed during warm-up"
  done

  results="$(count_results "$tool")"

  times_us=()
  for ((i = 0; i < RUNS; i++)); do
    now_us
    start_us="$NOW_US"
    run_tool "$tool" >/dev/null 2>&1 || die "$tool failed during benchmark"
    now_us
    end_us="$NOW_US"

    elapsed_us=$((end_us - start_us))
    if [[ "$elapsed_us" -lt 0 ]]; then
      elapsed_us=0
    fi
    times_us+=("$elapsed_us")
  done

  read -r min_ms median_ms mean_ms max_ms < <(
    printf '%s\n' "${times_us[@]}" | sort -n | awk -v runs="$RUNS" '
      { values[NR] = $1; total += $1 }
      END {
        if (runs % 2 == 1) {
          median = values[(runs + 1) / 2]
        } else {
          median = (values[runs / 2] + values[runs / 2 + 1]) / 2
        }
        printf "%.2f %.2f %.2f %.2f\n",
          values[1] / 1000,
          median / 1000,
          total / runs / 1000,
          values[runs] / 1000
      }
    '
  )

  if [[ "$FORMAT" == "csv" ]]; then
    printf '%s,%s,%s,%s,%s,%s\n' \
      "$tool" "$results" "$min_ms" "$median_ms" "$mean_ms" "$max_ms"
  else
    printf '| `%s` | %s | %s | %s | %s | %s |\n' \
      "$tool" "$results" "$min_ms" "$median_ms" "$mean_ms" "$max_ms"
  fi
done

print_commands
