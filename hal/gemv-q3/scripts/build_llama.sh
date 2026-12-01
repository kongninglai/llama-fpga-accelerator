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
src=$(realpath "$src")
if [[ ! -f "$src/CMakeLists.txt" || ! -f "$toolchain" ]]; then
    echo 'Missing llama CMakeLists.txt or toolchain file' >&2
    exit 1
fi
# The course server can have an older cmake ahead of /usr/bin in PATH.
if [[ -z ${CMAKE_BIN:-} ]]; then
    if [[ -x /usr/bin/cmake ]]; then CMAKE_BIN=/usr/bin/cmake; else CMAKE_BIN=cmake; fi
fi
version=$("$CMAKE_BIN" --version)
version=${version%%$'\n'*}
echo "Using $CMAKE_BIN: $version"
if [[ ! $version =~ ([0-9]+)\.([0-9]+)\.([0-9]+) ]]; then
    echo 'Cannot determine CMake version; set CMAKE_BIN to a CMake executable.' >&2
    exit 1
fi
major=${BASH_REMATCH[1]}
minor=${BASH_REMATCH[2]}
if (( major < 3 || (major == 3 && minor < 14) )); then
    echo 'This llama source requires CMake >= 3.14. Set CMAKE_BIN=/path/to/newer/cmake.' >&2
    exit 1
fi
mkdir -p "$src/build-q3"
cd "$src/build-q3"
"$CMAKE_BIN" "$src" \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain" -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-Release}" \
    -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O3 -g -DNDEBUG -fno-omit-frame-pointer" \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O3 -g -DNDEBUG -fno-omit-frame-pointer" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_SHARED_LIBS=OFF \
    -DGGML_CPU_GEMV_Q3=ON -DGGML_NATIVE=OFF -DGGML_CPU_ARM_ARCH=armv8-a \
    -DGGML_CPU_REPACK=OFF -DGGML_BACKEND_DL=OFF -DGGML_CPU_ALL_VARIANTS=OFF -DGGML_OPENMP=OFF \
    -DGGML_BLAS=OFF -DGGML_LLAMAFILE=OFF \
    -DLLAMA_OPENSSL=OFF -DLLAMA_BUILD_SERVER=OFF -DLLAMA_BUILD_TESTS=ON
# One target per invocation also works with CMake 3.14.
for target in llama-cli llama-bench llama-perplexity test-gemv-q3; do
    "$CMAKE_BIN" --build . --target "$target" --parallel "${JOBS:-8}"
done
