#!/usr/bin/env bash
# Run after loading and validating the desired bitstream. Changes no system settings.
set -euo pipefail
if [[ $# != 5 ]]; then
    echo 'Usage: bash profile_bottlenecks.sh Q3_TEST LLAMA_BENCH MODEL HWH NEW_OUTPUT_DIR' >&2
    exit 2
fi
here=$(cd -- "$(dirname -- "$0")" && pwd)
app=$(realpath "$1")
bench=$(realpath "$2")
model=$(realpath "$3")
hwh=$(realpath "$4")
out=$(realpath -m "$5")
core=${Q3_CORE:-0}
iterations=${Q3_ITERATIONS:-20}
prompt=${Q3_PROMPT_TOKENS:-32}
pynq_python=${Q3_PYNQ_PYTHON:-/usr/local/share/pynq-venv/bin/python3}
[[ -x "$app" && -x "$bench" && -f "$model" && -f "$hwh" && -c /dev/gemv_q3 ]] || { echo 'Missing input or /dev/gemv_q3' >&2; exit 1; }
[[ "$iterations" =~ ^[1-9][0-9]*$ && "$prompt" =~ ^[1-9][0-9]*$ ]] || exit 2
[[ ! -e "$out" ]] || { echo 'Use a new output directory' >&2; exit 1; }
check_cpu() {
    [[ $(cat "/sys/devices/system/cpu/cpu$core/cpufreq/scaling_cur_freq") == 299999 ]] || {
        echo 'CPU must report 299999 kHz; no frequency changes were made' >&2; exit 1;
    }
}
check_cpu
mkdir -p "$out/micro"
"$pynq_python" "$here/check_profile_clock.py" "$hwh" --mhz "${Q3_EXPECT_MHZ:-200}" > "$out/clock-before.json"
sha256sum "$app" "$bench" "$model" "$hwh" > "$out/artifacts.sha256"
if [[ -f "${hwh%.hwh}.bit" ]]; then sha256sum "${hwh%.hwh}.bit" >> "$out/artifacts.sha256"; fi
cp "$hwh" "$out/design.hwh"
# Isolate this suite from exported settings left by previous experiments.
unset GGML_Q3_PROFILE GGML_Q3_VALIDATE GGML_GEMV_Q3 GGML_Q3_Q6 GGML_Q3_DIRECT_OUTPUT GGML_Q3_DEVICE
unset GGML_TILED_GEMV GGML_FPGA Q3_TEST_REGISTRATION_FAULTS
export OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1
echo 'Running validated microbenchmarks (warmup excluded from CSVs)...'
for type in 2 3 6; do
    # Includes fixed-weight-byte comparisons, small-job overhead and row tiling.
    for shape in '1 256' '128 1024' '1024 1024' '4608 1024' '1152 4096' '8193 256'; do
        check_cpu
        read -r rows cols <<< "$shape"
        taskset -c "$core" "$app" "$type" "$rows" "$cols" "$iterations" 0 \
            > "$out/micro/q$type-r$rows-c$cols.csv" 2> "$out/micro/q$type-r$rows-c$cols.log"
    done
done
echo 'Running CPU / Q2-Q3 / Q2-Q3-Q6 decode speed, validation and instrumented runs...'
bash "$here/profile_board.sh" "$bench" "$model" "$out/llama"
# Prompt processing is measured separately from decode, using board microbatch defaults.
for mode in cpu fpga; do
    enabled=0; [[ "$mode" == fpga ]] && enabled=1
    for profile in speed profile; do
        check_cpu
        dir="$out/prompt-$mode-$profile"
        mkdir -p "$dir"
        envs=("GGML_GEMV_Q3=$enabled" GGML_Q3_VALIDATE=0 GGML_Q3_Q6=1)
        repeats=${Q3_REPEATS:-3}
        if [[ "$profile" == profile ]]; then envs+=("GGML_Q3_PROFILE=$dir/q3"); repeats=1; fi
        cmd=(taskset -c "$core" env "${envs[@]}" "$bench" -m "$model"
             -ngl 0 -t 1 -p "$prompt" -n 0 -b 128 -ub 1 -r "$repeats" -o json --progress)
        printf '%q ' "${cmd[@]}" > "$dir/command.txt"
        printf '\n' >> "$dir/command.txt"
        "${cmd[@]}" > "$dir/bench.json" 2> "$dir/stderr.txt"
        if [[ "$enabled" == 1 ]] && { ! grep -Eq 'completed=[1-9][0-9]*' "$dir/stderr.txt" || grep -Eq 'validation FAIL|stopped=1' "$dir/stderr.txt"; }; then
            echo "FPGA prompt run failed or no offload: $dir/stderr.txt" >&2; exit 1
        fi
    done
done
check_cpu
"$pynq_python" "$here/check_profile_clock.py" "$hwh" --mhz "${Q3_EXPECT_MHZ:-200}" > "$out/clock-after.json"
python3 "$here/summarize.py" "$out" > "$out/summary.txt"
python3 "$here/analyze_bottlenecks.py" "$out" > "$out/bottlenecks.txt"
cat "$out/bottlenecks.txt"
echo "Full results: $out"
