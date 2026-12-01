#!/usr/bin/env bash
# Run on the build server, not automatically from the loader.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")/.." && pwd)
src="$here/../llama.cpp-master"
if [[ $# != 1 ]]; then
    echo "Usage: $0 /absolute/path/to/ultra96_toolchain.cmake" >&2
    exit 2
fi
toolchain=$(realpath "$1")
cmake -S "$src" -B "$src/build-q3" \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain" -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-Release}" \
    -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O3 -g -DNDEBUG -fno-omit-frame-pointer" \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O3 -g -DNDEBUG -fno-omit-frame-pointer" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_SHARED_LIBS=OFF \
    -DGGML_CPU_GEMV_Q3=ON -DGGML_NATIVE=OFF -DGGML_CPU_ARM_ARCH=armv8-a \
    -DGGML_CPU_REPACK=OFF -DGGML_BACKEND_DL=OFF -DGGML_CPU_ALL_VARIANTS=OFF -DGGML_OPENMP=OFF \
    -DGGML_BLAS=OFF -DGGML_LLAMAFILE=OFF \
    -DLLAMA_OPENSSL=OFF -DLLAMA_BUILD_SERVER=OFF -DLLAMA_BUILD_TESTS=ON
cmake --build "$src/build-q3" --target llama-cli llama-bench llama-perplexity test-gemv-q3 -j "${JOBS:-8}"
