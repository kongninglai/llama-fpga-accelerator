#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 3 ]]; then
    echo "Usage: $0 /path/llama-bench /path/model.gguf /new/output/directory" >&2
    exit 2
fi
bench=$(realpath "$1")
model=$(realpath "$2")
out=$(realpath -m "$3")
[[ -x "$bench" && -f "$model" && -c /dev/gemv_q3 ]] || { echo 'Missing binary/model/device' >&2; exit 1; }
[[ ! -e "$out" ]] || { echo 'Use a new output directory' >&2; exit 1; }
mkdir -p "$out"
core=${Q3_CORE:-0}
freq=/sys/devices/system/cpu/cpu$core/cpufreq/scaling_cur_freq
if [[ ! -r "$freq" ]] || [[ $(cat "$freq") != 299999 ]]; then
    echo 'CPU is not reporting 299999 kHz. Set the required project frequency separately; this script does not change it.' >&2
    exit 1
fi
[[ ${Q3_TOKENS:-16} =~ ^[1-9][0-9]*$ && ${Q3_REPEATS:-3} =~ ^[1-9][0-9]*$ ]] || exit 2
snapshot() {
    local dst=$1
    mkdir -p "$dst"
    uname -a > "$dst/uname.txt"
    cat /proc/cmdline > "$dst/cmdline.txt"
    cat /proc/meminfo > "$dst/meminfo.txt"
    cat /proc/cpuinfo > "$dst/cpuinfo.txt"
    cat /proc/modules > "$dst/modules.txt"
    for file in /sys/module/q3_drv/parameters/*; do
        if [[ -f "$file" ]]; then printf '%s: ' "$file"; cat "$file"; fi
    done > "$dst/q3-driver-parameters.txt"
    cat /proc/interrupts > "$dst/interrupts.txt"
    dmesg > "$dst/dmesg.txt" 2>&1 || true
    for file in /sys/devices/system/cpu/cpufreq/policy*/scaling_* /sys/class/thermal/thermal_zone*/temp; do
        if [[ -f "$file" ]]; then printf '%s: ' "$file"; cat "$file"; fi
    done > "$dst/clocks-temperature.txt"
    cat /sys/kernel/debug/clk/clk_summary > "$dst/pl-clocks.txt" 2>&1 || true
}
snapshot "$out/before"
sha256sum "$bench" "$model" > "$out/sha256.txt"
"$bench" --version > "$out/version.txt" 2>&1
"$bench" --help > "$out/bench-help.txt" 2>&1
printf 'core=%s\nfrequency_khz=299999\ntokens=%s\nrepeats=%s\n' "$core" "${Q3_TOKENS:-16}" "${Q3_REPEATS:-3}" > "$out/settings.txt"
export GGML_Q3_DIRECT_OUTPUT=${GGML_Q3_DIRECT_OUTPUT:-1}
printf 'direct_output=%s\n' "$GGML_Q3_DIRECT_OUTPUT" >> "$out/settings.txt"
export OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1
unset GGML_Q3_Q6 GGML_TILED_GEMV GGML_FPGA GGML_Q3_PROFILE GGML_Q3_VALIDATE GGML_GEMV_Q3
common=(-m "$model" -ngl 0 -t 1 -p 0 -b 1 -ub 1 -o json --progress)
run() {
    local name=$1 enable=$2 validate=$3 tokens=$4 repeats=$5 profile=$6 q6=${7:-1}
    mkdir -p "$out/$name"
    local -a envs=("GGML_Q3_DIRECT_OUTPUT=$GGML_Q3_DIRECT_OUTPUT" "GGML_GEMV_Q3=$enable" "GGML_Q3_VALIDATE=$validate" "GGML_Q3_Q6=$q6")
    if [[ "$profile" == 1 ]]; then envs+=("GGML_Q3_PROFILE=$out/$name/q3"); fi
    printf '%q ' taskset -c "$core" env "${envs[@]}" "$bench" "${common[@]}" -n "$tokens" -r "$repeats" > "$out/$name/command.txt"
    printf '\n' >> "$out/$name/command.txt"
    taskset -c "$core" env "${envs[@]}" "$bench" "${common[@]}" -n "$tokens" -r "$repeats" \
        > "$out/$name/bench.json" 2> "$out/$name/stderr.txt"
    if [[ "$enable" == 1 ]]; then
        if ! grep -Eq 'GEMV Q3: calls=[1-9][0-9]*' "$out/$name/stderr.txt" || grep -Eq 'validation FAIL|stopped=1' "$out/$name/stderr.txt"; then
            echo "No confirmed FPGA run, or FPGA stopped: inspect $out/$name/stderr.txt" >&2
            exit 1
        fi
    fi
}
# Correctness first. Validation work is intentionally excluded from the clean speed runs.
run validation 1 all 4 1 1
run cpu-speed 0 0 "${Q3_TOKENS:-16}" "${Q3_REPEATS:-3}" 0
run q23-speed 1 0 "${Q3_TOKENS:-16}" "${Q3_REPEATS:-3}" 0 0
run fpga-speed 1 0 "${Q3_TOKENS:-16}" "${Q3_REPEATS:-3}" 0
run cpu-profile 0 0 8 1 1
run q23-profile 1 0 8 1 1 0
run fpga-profile 1 0 8 1 1
# A successful Q3 run must not hide a missing Q6 dispatch.
python3 - "$out/fpga-profile" <<'PYCHECK'
import csv, pathlib, sys
rows = [r for p in pathlib.Path(sys.argv[1]).glob('*tensors.csv') for r in csv.DictReader(p.open())]
q6 = [r for r in rows if r.get('type', '').lower() == 'q6_k']
if not q6 or not any(int(r.get('completed', 0)) > 0 for r in q6):
    raise SystemExit('No completed Q6 matrix: inspect tensor registration/fallback logs; this suite requires a Q6 model.')
print('Confirmed Q6 completed matrices:', sum(int(r['completed']) for r in q6))
PYCHECK
if [[ ${Q3_PERF:-0} == 1 ]]; then
    if command -v perf >/dev/null; then
        for enable in 0 1; do
            # Failures are recorded; do not change kernel perf restrictions automatically.
            taskset -c "$core" perf stat -x, -o "$out/perf-$enable.csv" \
                -e task-clock,cycles,instructions,cache-references,cache-misses,context-switches,page-faults \
                env GGML_GEMV_Q3="$enable" GGML_Q3_VALIDATE=0 "$bench" "${common[@]}" -n 8 -r 1 \
                > "$out/perf-$enable.stdout" 2> "$out/perf-$enable.stderr" || true
            taskset -c "$core" perf record -F 99 -g -o "$out/perf-$enable.data" -- \
                env GGML_GEMV_Q3="$enable" GGML_Q3_VALIDATE=0 "$bench" "${common[@]}" -n 8 -r 1 \
                > "$out/record-$enable.stdout" 2> "$out/record-$enable.stderr" || true
            perf report -i "$out/perf-$enable.data" --stdio > "$out/perf-$enable-report.txt" 2>&1 || true
        done
    else
        echo 'perf unavailable; skipped optional PMU/sampling runs' > "$out/perf-unavailable.txt"
    fi
fi
snapshot "$out/after"
python3 "$(dirname -- "$0")/summarize.py" "$out" > "$out/summary.txt"
cat "$out/summary.txt"
