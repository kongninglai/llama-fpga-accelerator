#!/usr/bin/env bash
# Supply the SAME evaluation command that produced the reported accuracy.
set -euo pipefail
if [[ $# -lt 4 || "$3" != -- ]]; then
    echo "Usage: $0 /new/results /path/model.gguf -- evaluator [arguments...]" >&2
    exit 2
fi
out=$(realpath -m "$1")
model=$(realpath "$2")
shift 3
[[ ! -e "$out" ]] || { echo 'Use a new output directory' >&2; exit 1; }
mkdir -p "$out"
core=${Q3_CORE:-0}
[[ $(cat "/sys/devices/system/cpu/cpu$core/cpufreq/scaling_cur_freq") == 299999 ]] || { echo 'CPU must report 299999 kHz (approximately 300 MHz)' >&2; exit 1; }
sha256sum "$model" > "$out/model.sha256"
printf '%q ' "$@" > "$out/command.txt"
printf '\n' >> "$out/command.txt"
export OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1
unset GGML_Q3_PROFILE GGML_TILED_GEMV GGML_FPGA
for enable in 0 1; do
    # The evaluator must use this modified llama library/binary, -t 1, and a fixed seed/dataset.
    taskset -c "$core" env GGML_GEMV_Q3="$enable" GGML_Q3_VALIDATE=all "$@" \
        > "$out/accuracy-$enable.stdout" 2> "$out/accuracy-$enable.stderr"
done
if ! grep -Eq 'GEMV Q3: calls=[1-9][0-9]*' "$out/accuracy-1.stderr" || grep -Eq 'validation FAIL|stopped=1' "$out/accuracy-1.stderr"; then
    echo 'Evaluator did not confirm FPGA use, or validation failed. Inspect its logs/backend linkage.' >&2
    exit 1
fi
