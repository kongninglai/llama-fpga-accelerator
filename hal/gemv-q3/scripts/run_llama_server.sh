#!/usr/bin/env bash
# Pass this executable to the course benchmark's --llama-server argument.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")/.." && pwd)
server=${Q3_LLAMA_SERVER:-$here/llama-bins/llama-server}
core=${Q3_CORE:-0}
[[ -x "$server" ]] || { echo "Missing executable: $server" >&2; exit 1; }
freq=$(cat "/sys/devices/system/cpu/cpu$core/cpufreq/scaling_cur_freq")
[[ "$freq" == 299999 ]] || { echo "CPU$core must report 299999 kHz; got $freq" >&2; exit 1; }
export GGML_GEMV_Q3=${GGML_GEMV_Q3:-1}
export GGML_Q3_Q6=${GGML_Q3_Q6:-1}
export GGML_Q3_VALIDATE=${GGML_Q3_VALIDATE:-0}
export OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1
# Preserve benchmark arguments, then enforce the project's single-core setting.
# A one-token physical microbatch enables the current single-vector backend.
exec taskset -c "$core" "$server" "$@" -t 1 -tb 1 -np 1 -ngl 0 -ub 1
