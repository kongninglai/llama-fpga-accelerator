#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 ]]; then
    echo "Usage: bash build_hardware.sh NEW_OUTPUT_DIRECTORY" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
if command -v vitis_hls >/dev/null; then
    hls=(vitis_hls -f)
elif command -v vitis-run >/dev/null; then
    hls=(vitis-run --mode hls --tcl)
else
    echo 'Load Vitis HLS before running this script.' >&2
    exit 2
fi
command -v vivado >/dev/null || { echo 'Load Vivado before running this script.' >&2; exit 2; }

mkdir -- "$1"
out=$(cd "$1" && pwd)
scratch=$(mktemp -d "$out/work.XXXXXX")
mkdir -p "$scratch/tmp"
export TMPDIR="$scratch/tmp" TMP="$scratch/tmp" TEMP="$scratch/tmp"
export U96_PART=${U96_PART:-xczu3eg-sbva484-1-i}
export U96_PL_MHZ=${U96_PL_MHZ:-150}
export U96_CLOCK_NS=${U96_CLOCK_NS:-$(awk -v mhz="$U96_PL_MHZ" 'BEGIN { printf "%.4f", 1000 / mhz }')}
export PT5_HW_OUT="$out"
printf 'Hardware work directory: %s\n' "$scratch"

cd "$scratch"
"${hls[@]}" "$here/hls/run_hls.tcl" 2>&1 | tee "$out/hls.log"
header=$(find ultra96_q2k_pt5/solution1/impl -name 'xgemv_q2k_u96_hw.h' -print -quit)
test -n "$header"
cp "$header" "$out/"
# The kernel driver uses a fixed register ABI. Check the generated IP before
# spending time on implementation.
awk '
    BEGIN {
        split("AP_CTRL PAGE_TABLE_DATA ACTIVATION_DATA OUTPUT_R_DATA WEIGHT_OFFSET_DATA START_BLOCK_DATA NB_DATA ROWS_DATA STATUS_DATA WEIGHT_MEMORY_DATA WEIGHT_MEMORY_ODD_DATA", registers)
        for (i in registers) expected[registers[i]] = sprintf("0x%02x", 16 * (i - 1))
    }
    $1 == "#define" && $2 ~ /^XGEMV_Q2K_U96_CTRL_ADDR_/ {
        name = $2
        sub(/^XGEMV_Q2K_U96_CTRL_ADDR_/, "", name)
        if ((name in expected) && tolower($3) == expected[name]) delete expected[name]
    }
    END {
        for (name in expected) {
            print "Missing or mismatched HLS register " name " at " expected[name] > "/dev/stderr"
            bad = 1
        }
        exit bad
    }
' "$header"
vivado -mode batch -source "$here/hls/build_overlay.tcl" 2>&1 | tee "$out/vivado.log"
printf '%s\n' "$U96_PL_MHZ" > "$out/expected_pl_mhz.txt"
ls -lh "$out"
