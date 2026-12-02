#!/bin/sh
set -eu

if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    echo "Usage: sh build_llama.sh SCRATCH_LLAMA_SOURCE OUT_BUILD_DIR [CMAKE_TOOLCHAIN_FILE]" >&2
    exit 2
fi
here=$(CDPATH='' cd "$(dirname "$0")" && pwd)
source_dir=$(CDPATH='' cd "$1" && pwd)
build_dir=$2
toolchain=${3:-}

if [ -z "$toolchain" ] && [ "$(uname -m)" != aarch64 ]; then
    echo 'Use an AArch64 Linux host or pass your AArch64 toolchain file.' >&2
    exit 2
fi
# Keep configure and build together so two invocations cannot regenerate
# Makefiles or dependency paths in the same directory at the same time.
mkdir -p -- "$build_dir"
exec 9>"$build_dir/.ultra96-build.lock"
if ! flock -n 9; then
    echo "Cannot lock $build_dir. Use a fresh build directory if a build is already running." >&2
    exit 2
fi

cpu_source="$source_dir/ggml/src/ggml-cpu/ggml-cpu.c"
if grep -qw 'gemv_q3k_u96_run' "$cpu_source"; then
    python3 "$here/apply_llama_patch.py" "$source_dir" --refresh-hal
elif grep -qw 'gemv_q2k_u96_run' "$cpu_source"; then
    python3 "$here/apply_llama_patch.py" "$source_dir" --upgrade-q3
else
    python3 "$here/apply_llama_patch.py" "$source_dir"
fi
if grep -q 'gemv_q2k_u96_available())' "$cpu_source"; then
    python3 "$here/apply_partitions.py" "$source_dir"
fi
set -- -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF -DLLAMA_BUILD_COMMON=ON \
    -DLLAMA_BUILD_TOOLS=ON -DLLAMA_BUILD_SERVER=ON -DLLAMA_BUILD_APP=OFF \
    -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF -DLLAMA_BUILD_UI=OFF \
    -DLLAMA_USE_PREBUILT_UI=OFF -DLLAMA_OPENSSL=OFF \
    -DGGML_NATIVE=OFF -DGGML_OPENMP=OFF -DGGML_CCACHE=OFF -DGGML_CPU_ARM_ARCH=armv8-a
if [ -n "$toolchain" ]; then
    set -- "$@" "-DCMAKE_TOOLCHAIN_FILE=$toolchain"
fi
cmake "$@"
cmake --build "$build_dir" --target llama-server llama-cli --parallel "${BUILD_JOBS:-1}"
