#!/usr/bin/env bash
# Runs every performance check in one go and writes a Markdown report.
#
#   scripts/run_benchmarks.sh [EVENTS]     (can be started from any directory)
#
# Compares executables built from the same engine:
#   matching_engine           the deliverable (optimised book, huge-page advice on)
#   matching_engine_nothp     the same program with the huge-page advice compiled out (A/B)
#   matching_engine_baseline  the reference build (baseline book; also the run-to-run control)
#
# Steps:
#   1. Release build of the executables (unless SKIP_BUILD=1)
#   2. Generate datasets once per profile (fixed seed, cached in bench_data/)
#   3. Correctness: every executable must exit with status 0 and give the
#      baseline's stdout+stderr; otherwise the script stops before any timing
#   4. Startup cost: median time to run each executable on empty input
#   5. Timing: median, min and max wall time over RUNS runs, per executable and profile
#   6. perf stat counters (median over RUNS runs) if perf is available
#   7. Per-message latency percentiles of the three books (bench_latency)
# Report: bench_results/report.md (in the repository root)
#
# Optional environment variables: RUNS (5), SEED (1), BUILD_DIR, BIN, NOTHP_BIN,
# BASELINE_BIN, LATENCY_BIN, SKIP_BUILD, CPU (core to pin to; default: picked automatically,
# CPU=none disables pinning).
set -euo pipefail

# Always work from the repository root (the parent of this script's directory).
REPO_ROOT="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
cd "$REPO_ROOT"

EVENTS="${1:-1000000}"
RUNS="${RUNS:-5}"
SEED="${SEED:-1}"
CPU="${CPU:-auto}"
BUILD_DIR="${BUILD_DIR:-build-release}"
BIN="${BIN:-$BUILD_DIR/matching_engine}"
NOTHP_BIN="${NOTHP_BIN:-$BUILD_DIR/matching_engine_nothp}"
BASELINE_BIN="${BASELINE_BIN:-$BUILD_DIR/matching_engine_baseline}"
LATENCY_BIN="${LATENCY_BIN:-$BUILD_DIR/bench_latency}"
DATA_DIR="bench_data"
OUT_DIR="bench_results"
REPORT="$OUT_DIR/report.md"
TIMING_PROFILES=(realistic deep wide)
ALL_PROFILES=(realistic deep wide robustness)
BOOKS=(optimised optimised_nothp baseline)
PERF_EVENTS=task-clock,cycles,instructions,branch-misses,L1-dcache-load-misses,page-faults

bin_for() {
  case "$1" in
    baseline)        echo "$BASELINE_BIN" ;;
    optimised_nothp) echo "$NOTHP_BIN" ;;
    *)               echo "$BIN" ;;
  esac
}

# --- CPU pinning ----------------------------------------------------------------
# Pick the fastest core: highest max clock (P-core / Zen 5 rather than E-core /
# Zen 5c), first hardware thread of its core, and not CPU 0 (which handles most
# interrupts). If lscpu reports no clock speeds (common in VMs), any core other
# than CPU 0 is used.
pick_cpu() {
  lscpu -p=CPU,CORE,MAXMHZ,ONLINE 2>/dev/null | awk -F, '
    /^#/ || $4 == "N" { next }
    { mhz = ($3 == "" ? 0 : $3) + 0; last = $1 }
    !($2 in seen) {
      seen[$2] = 1
      if ($1 != 0 && (pick == "" || mhz > best)) { best = mhz; pick = $1 }
    }
    END { print (pick != "" ? pick : last) }'
}

PIN=""
if [[ "$CPU" == auto ]]; then CPU="$(pick_cpu)"; fi
if [[ "$CPU" != none && -n "$CPU" ]] && command -v taskset >/dev/null; then
  if taskset -c "$CPU" true 2>/dev/null; then
    PIN="taskset -c $CPU"
  else
    echo "warning: cannot pin to CPU $CPU, running unpinned" >&2
  fi
fi
[[ -n "$PIN" ]] || CPU=none
echo "[cpu] ${PIN:-unpinned}"

# --- 1. Build -------------------------------------------------------------------
if [[ "${SKIP_BUILD:-0}" != 1 ]]; then
  echo "[build] Release -> $REPO_ROOT/$BUILD_DIR"
  cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$BUILD_DIR" -j --target matching_engine matching_engine_nothp matching_engine_baseline bench_latency >/dev/null
fi
for b in "$BIN" "$BASELINE_BIN"; do
  [[ -x "$b" ]] || { echo "error: $b not found" >&2; exit 1; }
done
if [[ ! -x "$NOTHP_BIN" ]]; then
  echo "warning: $NOTHP_BIN not found, huge-page A/B skipped" >&2
  BOOKS=(optimised baseline)
fi

# --- 2. Datasets ----------------------------------------------------------------
mkdir -p "$DATA_DIR" "$OUT_DIR"
data_file() { echo "$DATA_DIR/${1}_${EVENTS}_s${SEED}.txt"; }
for p in "${ALL_PROFILES[@]}"; do
  f="$(data_file "$p")"
  if [[ ! -f "$f" ]]; then
    python3 scripts/generate_benchmark.py --profile "$p" -n "$EVENTS" --seed "$SEED" -o "$f"
  fi
done

# --- 3. Correctness -------------------------------------------------------------
echo "[check] ${BOOKS[*]}: exit status 0 and identical output"
for p in "${ALL_PROFILES[@]}"; do
  f="$(data_file "$p")"
  status=0
  "$BASELINE_BIN" < "$f" > "$OUT_DIR/base.out" 2> "$OUT_DIR/base.err" || status=$?
  if ((status != 0)); then
    echo "  FAIL $p/baseline: exit status $status, timing aborted" >&2
    exit 1
  fi
  for b in "${BOOKS[@]}"; do
    [[ "$b" == baseline ]] && continue
    status=0
    "$(bin_for "$b")" < "$f" > "$OUT_DIR/opt.out" 2> "$OUT_DIR/opt.err" || status=$?
    if ((status != 0)); then
      echo "  FAIL $p/$b: exit status $status, timing aborted" >&2
      exit 1
    elif cmp -s "$OUT_DIR/opt.out" "$OUT_DIR/base.out" && cmp -s "$OUT_DIR/opt.err" "$OUT_DIR/base.err"; then
      echo "  PASS $p/$b ($(wc -l < "$OUT_DIR/opt.out") output lines, $(wc -l < "$OUT_DIR/opt.err") error lines)"
    else
      echo "  FAIL $p/$b: outputs differ from the baseline, timing aborted" >&2
      exit 1
    fi
  done
done
rm -f "$OUT_DIR"/{opt,base}.{out,err}

# --- Timing helpers -------------------------------------------------------------
median() { sort -n | awk '{a[NR]=$1} END {print (NR%2) ? a[(NR+1)/2] : (a[NR/2]+a[NR/2+1])/2}'; }

# time_runs EXE INPUT -> prints RUNS wall times in ms, one per line (after a warm-up).
# Every run opens INPUT again, so every run reads the whole file.
time_runs() {
  local exe="$1" input="$2" t0 t1
  $PIN "$exe" < "$input" > /dev/null 2>&1 || true
  for ((i = 0; i < RUNS; i++)); do
    t0=$EPOCHREALTIME
    $PIN "$exe" < "$input" > /dev/null 2>&1 || true
    t1=$EPOCHREALTIME
    awk -v a="$t0" -v b="$t1" 'BEGIN {printf "%.3f\n", (b - a) * 1000}'
  done
}

# perf_runs EXE INPUT TAG -> RUNS separate 'perf stat' runs, CSV files $OUT_DIR/perf_TAG_<i>.csv.
# Not 'perf stat -r': with -r all repetitions share one stdin, so only the first
# repetition would read the input and the others would see an empty stream.
perf_runs() {
  local exe="$1" input="$2" tag="$3"
  rm -f "$OUT_DIR/perf_${tag}"_*.csv
  for ((i = 0; i < RUNS; i++)); do
    $PIN perf stat -x, -o "$OUT_DIR/perf_${tag}_$i.csv" -e "$PERF_EVENTS" \
      -- "$exe" < "$input" > /dev/null 2>/dev/null || true
  done
}

# perf_median TAG EVENT -> median value of EVENT over the RUNS CSV files (or n/a)
perf_median() {
  local v
  v=$(awk -F, -v e="$2" '$3 == e || $3 ~ "^"e"(:|$)" {print $1}' "$OUT_DIR/perf_${1}"_*.csv \
      | grep -E '^[0-9.]+$' | median)
  echo "${v:-n/a}"
}

# thp_backing_kib EXE -> AnonHugePages (kB) of EXE once its book is constructed:
# the process is kept alive on an open, empty stdin and its smaps_rollup is read.
thp_backing_kib() {
  local exe="$1" pid kib
  sleep 3 | "$exe" > /dev/null 2>&1 &
  pid=$!
  sleep 0.5
  kib=$(awk '/^AnonHugePages:/ {print $2}' "/proc/$pid/smaps_rollup" 2>/dev/null || true)
  kill "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  echo "${kib:-n/a}"
}

# --- 4. Startup cost ------------------------------------------------------------
declare -A STARTUP
echo "[startup] empty input"
for b in "${BOOKS[@]}"; do
  STARTUP[$b]=$(time_runs "$(bin_for "$b")" /dev/null | median)
  echo "  $b: ${STARTUP[$b]} ms"
done

# --- 5./6. Timing and counters --------------------------------------------------
HAVE_PERF=0
if command -v perf >/dev/null && perf stat -e cycles true >/dev/null 2>&1; then HAVE_PERF=1; fi
# dTLB misses show whether huge pages change the hot path, not only startup.
# Generic event name; if this kernel/CPU does not map it, see 'perf list | grep -i tlb'.
HAVE_DTLB=0
if [[ $HAVE_PERF == 1 ]] && perf stat -e dTLB-load-misses true >/dev/null 2>&1; then
  HAVE_DTLB=1
  PERF_EVENTS="$PERF_EVENTS,dTLB-load-misses"
fi

THP_ENABLED=$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo n/a)
THP_DEFRAG=$(cat /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null || echo n/a)
declare -A THP_KIB
for b in "${BOOKS[@]}"; do THP_KIB[$b]=$(thp_backing_kib "$(bin_for "$b")"); done
COMPILER=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null | head -1 || true)
COMPILER=${COMPILER:-${CXX:-c++}}
STARTUP_LINE=""
THP_LINE=""
for b in "${BOOKS[@]}"; do
  STARTUP_LINE+="${STARTUP_LINE:+, }$b ${STARTUP[$b]} ms"
  THP_LINE+="${THP_LINE:+, }$b ${THP_KIB[$b]} kB"
done

CPU_INFO="not pinned"
if [[ "$CPU" != none ]]; then
  CPU_INFO="CPU $CPU$(lscpu -p=CPU,MAXMHZ 2>/dev/null | awk -F, -v c="$CPU" '$1 == c && $2 != "" {printf ", max %.0f MHz", $2}')"
fi

{
  echo "# Benchmark report"
  echo
  echo "- Date: $(date -u +%Y-%m-%dT%H:%MZ)"
  echo "- Commit: $(git describe --always --dirty 2>/dev/null || echo n/a)"
  echo "- CPU: $(lscpu 2>/dev/null | sed -n 's/^Model name:[[:space:]]*//p' | head -1)"
  echo "- Pinned to: $CPU_INFO"
  echo "- Compiler: $("$COMPILER" --version 2>/dev/null | head -1)"
  echo "- Kernel: $(uname -r); THP enabled: $THP_ENABLED; THP defrag: $THP_DEFRAG"
  echo "- Huge-page backing after startup (AnonHugePages): $THP_LINE"
  echo "- Events per dataset: $EVENTS, seed $SEED; median, min and max of $RUNS runs after 1 warm-up"
  echo "- Wall time is end to end: process start + parse + match + output (written to /dev/null)."
  echo "- Startup (empty input): $STARTUP_LINE."
  echo "  'net ns/msg' subtracts the startup time of the same executable."
  if [[ $HAVE_PERF == 1 ]]; then
    echo "- perf counters: median of $RUNS separate runs, whole process (user + kernel, startup included)."
    echo "  GHz = cycles / task-clock, the average core clock while the process was running."
  fi
  echo
  if [[ $HAVE_PERF == 1 ]]; then
    if [[ $HAVE_DTLB == 1 ]]; then
      echo "| Profile | Book | Median ms | Min-max ms | ns/msg | net ns/msg | GHz | cycles/msg | instr/msg | IPC | branch-miss/msg | L1d-miss/msg | dTLB-miss/msg | page faults |"
      echo "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"
    else
      echo "| Profile | Book | Median ms | Min-max ms | ns/msg | net ns/msg | GHz | cycles/msg | instr/msg | IPC | branch-miss/msg | L1d-miss/msg | page faults |"
      echo "|---|---|---|---|---|---|---|---|---|---|---|---|---|"
    fi
  else
    echo "| Profile | Book | Median ms | Min-max ms | ns/msg | net ns/msg |"
    echo "|---|---|---|---|---|---|"
  fi
} > "$REPORT"

for p in "${TIMING_PROFILES[@]}"; do
  f="$(data_file "$p")"
  msgs=$(wc -l < "$f")
  for b in "${BOOKS[@]}"; do
    exe="$(bin_for "$b")"
    mapfile -t times < <(time_runs "$exe" "$f")
    ms=$(printf '%s\n' "${times[@]}" | median)
    lo=$(printf '%s\n' "${times[@]}" | sort -n | head -1)
    hi=$(printf '%s\n' "${times[@]}" | sort -n | tail -1)
    ns=$(awk -v ms="$ms" -v n="$msgs" 'BEGIN {printf "%.0f", ms * 1e6 / n}')
    net=$(awk -v ms="$ms" -v s="${STARTUP[$b]}" -v n="$msgs" 'BEGIN {printf "%.0f", (ms - s) * 1e6 / n}')
    row="| $p | $b | $ms | $lo-$hi | $ns | $net |"

    if [[ $HAVE_PERF == 1 ]]; then
      tag="${p}_${b}"
      perf_runs "$exe" "$f" "$tag"
      tc=$(perf_median "$tag" task-clock)
      cyc=$(perf_median "$tag" cycles); ins=$(perf_median "$tag" instructions)
      br=$(perf_median "$tag" branch-misses); l1=$(perf_median "$tag" L1-dcache-load-misses)
      pf=$(perf_median "$tag" page-faults)
      tlb=""
      [[ $HAVE_DTLB == 1 ]] && tlb=$(perf_median "$tag" dTLB-load-misses)
      per() { awk -v v="$1" -v n="$msgs" 'BEGIN {if (v ~ /^[0-9.]+$/) printf "%.1f", v / n; else print "n/a"}'; }
      ghz=$(awk -v c="$cyc" -v t="$tc" 'BEGIN {if (c ~ /^[0-9.]+$/ && t ~ /^[0-9.]+$/ && t > 0) printf "%.2f", c / (t * 1e6); else print "n/a"}')
      ipc=$(awk -v c="$cyc" -v i="$ins" 'BEGIN {if (c ~ /^[0-9.]+$/ && c > 0) printf "%.2f", i / c; else print "n/a"}')
      row="$row $ghz | $(per "$cyc") | $(per "$ins") | $ipc | $(per "$br") | $(per "$l1") |"
      [[ $HAVE_DTLB == 1 ]] && row="$row $(per "$tlb") |"
      row="$row ${pf%.*} |"
    fi
    echo "$row" >> "$REPORT"
    echo "  [time] $p/$b: ${ms} ms (${lo}-${hi}), ${ns} ns/msg, net ${net} ns/msg"
  done
done

# --- 7. Per-message latency ------------------------------------------------------
if [[ -x "$LATENCY_BIN" ]]; then
  echo "[latency] per-message percentiles"
  {
    echo
    echo "## Per-message latency"
    echo
    echo "Time of each MatchingEngine::process() call (book + matching only: input is"
    echo "parsed beforehand, output goes to a counting sink), measured with the TSC."
  } >> "$REPORT"
  for p in "${TIMING_PROFILES[@]}"; do
    $PIN "$LATENCY_BIN" "$(data_file "$p")" >> "$REPORT"
  done
else
  echo "warning: $LATENCY_BIN not found, latency section skipped" >&2
fi

echo
echo "Report written to $REPORT"
cat "$REPORT"


