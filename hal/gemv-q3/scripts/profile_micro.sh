#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 2 ]]; then echo "Usage: $0 /path/q3_test /new/output/directory" >&2; exit 2; fi
app=$(realpath "$1")
out=$(realpath -m "$2")
[[ ! -e "$out" ]] || { echo 'Use a new output directory' >&2; exit 1; }
core=${Q3_CORE:-0}
freq_file="/sys/devices/system/cpu/cpu$core/cpufreq/scaling_cur_freq"
freq=$(cat "$freq_file") || { echo "Cannot read CPU frequency: $freq_file" >&2; exit 1; }
[[ "$freq" == 299999 ]] || { echo "CPU$core reports $freq kHz; profiling requires 299999 kHz (approximately 300 MHz)." >&2; exit 1; }
mkdir -p "$out"
for type in 2 3 6; do
    for shape in '1 256' '128 1024' '1024 1024' '4608 1024' '8192 1024' '8193 256' '9 16384'; do
        read -r rows cols <<< "$shape"
        name="q$type-r$rows-c$cols"
        taskset -c "$core" "$app" "$type" "$rows" "$cols" "${Q3_ITERATIONS:-20}" 0 > "$out/$name.csv" 2> "$out/$name.log"
    done
    # Every byte alignment and an unaligned 4 KiB page crossing.
    for offset in {0..15} 4093 4095; do
        taskset -c "$core" "$app" "$type" 129 1024 2 "$offset" \
            > "$out/q$type-offset$offset.csv" 2> "$out/q$type-offset$offset.log"
    done
done
taskset -c "$core" "$app" 6 65536 1024 "${Q3_ITERATIONS:-20}" 0 > "$out/q6-head.csv" 2> "$out/q6-head.log"
python3 "$(dirname -- "$0")/summarize.py" "$out" > "$out/summary.txt"
cat "$out/summary.txt"
