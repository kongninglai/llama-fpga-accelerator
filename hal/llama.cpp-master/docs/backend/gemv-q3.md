# Ultra96 Q2_K/Q3_K/Q6_K GEMV

This private-fork integration uses `hal/gemv-q3` and the native page-table accelerator in `hls/gemv-q3/src`. A fresh Linux ARM64 build enables `GGML_CPU_GEMV_Q3` by default. Acceleration is enabled at runtime, with validation and profiling off. Other target platforms default to normal CPU behavior.

See the [HAL instructions](../../../gemv-q3/README.md) for the driver, DT overlay, loader, manual cross-compilation, hardware correctness tests, profiling scripts and measurement limitations.

From `hal/gemv-q3`, on the server:

```sh
bash scripts/build_llama.sh /path/to/ultra96_toolchain.cmake
```

On the board, after loading the matching accelerator/driver and setting the project CPU frequency:

```sh
taskset -c 0 env GGML_GEMV_Q3=1 GGML_Q3_VALIDATE=first \
    ./llama-cli -m /path/model.gguf -ngl 0 -t 1 -tb 1 \
    -b 128 -ub 1 -c 512 -p 'Hello' -n 32
```

The hook accelerates normal single-vector `MUL_MAT` with registered immutable native Q2_K/Q3_K/Q6_K CPU weights and F32/Q8_K activations. It retains CPU fallback for other cases. Numerical validation is off by default; use `GGML_Q3_VALIDATE=first` or `all` to enable it. Registration does not convert weights or allocate a model-sized coherent arena. Model storage must not change while registered. Only one model/session uses the device; inference must use one CPU thread.

`GGML_Q3_PROFILE=/existing/directory/prefix` writes per-session tensor, job, fallback and operation CSVs. Operator timing also works with `GGML_GEMV_Q3=0`. Use the HAL `profile_board.sh` script for matched CPU/FPGA runs and keep validation/profiling out of reported throughput runs. Hardware-only `test-gemv-q3` is built with tests enabled but is not automatically run by CTest.

### Native Q6 extension

The backend now accepts native Q6_K when the driver advertises hardware support.
Rebuild both the HAL module and llama; use Q6-capable IP version 1.1.
`GGML_Q3_Q6=0` retains Q2/Q3 acceleration but leaves Q6 on the CPU for comparisons.
An older driver or bitstream also retains CPU fallback for Q6. The existing device,
CMake option and environment-variable names remain unchanged.
See `hal/gemv-q3/README.md` for capability negotiation, tests and profiling commands.

### Output and profiling overhead

With validation off, completed FPGA tiles are copied directly into the graph
output. A failed operation is fully recomputed on CPU before returning. Validation
uses a temporary buffer; `GGML_Q3_DIRECT_OUTPUT=0` also requests buffering for
performance comparisons. Stage timing is disabled during normal inference and
reenabled by `GGML_Q3_PROFILE`. Rebuild the HAL driver as well as llama to obtain
the cacheable output and optional kernel timing improvements. See the HAL README
for board tests and comparisons; the bitstream and model need no changes.

## Standalone autograder source submission

Submit the complete `llama.cpp-master` source directory, including
`ggml/cmake/gemv-q3-defaults.cmake` and the three ordinary files under
`ggml/src/ggml-cpu/gemv-q3-hal/`. No sibling `hal/gemv-q3` directory, symlink,
custom build script, or `-DGGML_CPU_GEMV_Q3=ON` argument is required for a fresh
Linux AArch64/ARM64 configuration. The toolchain must identify the target using
`CMAKE_SYSTEM_NAME=Linux` and `CMAKE_SYSTEM_PROCESSOR=aarch64` (or `arm64`).
Other targets default to no FPGA backend. An explicit `GGML_CPU_GEMV_Q3=OFF`
still selects a CPU-only build.

The Linux ARM64 defaults enable the backend and the existing board runtime
settings: FPGA/Q6 enabled, validation and profiling off, one compute/batch
thread, one server slot, microbatch size 1, GPU layers 0 and single-core server
affinity. Build defaults use ARMv8-A, static project libraries, no runtime CPU
backend loading, no weight repacking/OpenMP/BLAS/llamafile, and no UI/app/OpenSSL
build. Explicit CMake options override these defaults. Missing hardware still
produces a logged CPU fallback at runtime.

On the course build server, a normal fresh build is sufficient:

```bash
cmake -S /path/to/submitted/llama.cpp-master -B /path/to/new-build \
  -DCMAKE_TOOLCHAIN_FILE=/home/projects/gerstl/ece382m/ultra96_toolchain.cmake
cmake --build /path/to/new-build --target llama-cli llama-server --parallel 8
```

Use the course's supported CMake/compiler toolchain (CLI asset helpers require
CMake >= 3.18). No host compiler, sysroot, kernel headers or kernel driver is
bundled into llama. The accelerator bitstream/DTBO and matching driver must still
be installed separately on the board. Static project libraries do not imply a
fully static libc/libstdc++ executable.

Do not submit previous build directories or `CMakeCache.txt`: a cached OFF value
is an explicit setting and is not automatically changed. Confirm the configure
log contains `GEMV Q3: compiled in, bundled HAL` and the new cache contains
`GGML_CPU_GEMV_Q3:BOOL=ON`. At runtime check registration counts, `enabled=1`,
`validate=off`, and completed FPGA calls rather than relying only on a successful
server launch. CPU-only builds print `GEMV Q3: not compiled` during configuration.

The bundled `q3_hal.c`, `q3_hal.h` and `q3_abi.h` are copies of `hal/gemv-q3`'s
userspace HAL and ABI. When changing the driver ABI or HAL later, update both
copies together. The bundled files are the ones used by every llama build,
including builds launched by `scripts/build_llama.sh`.

See [the submission review](gemv-q3-submission.md) for packaging, no-flag driver installation and the remaining board checks. `llama-bench` now also defaults to one thread, microbatch size 1 and GPU layers 0 in this build.
