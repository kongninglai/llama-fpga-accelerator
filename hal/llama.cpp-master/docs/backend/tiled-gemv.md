# Resident tiled GEMV for Ultra96

This experimental CPU-backend extension uses the existing `hal/tiled-gemv` driver and `hls/tiled-gemv` accelerator. It requires no kernel image, CMA, boot configuration, device tree, or bitstream changes beyond the already working tiled GEMV setup. It is disabled by default at build time and runtime.

## Behavior

- After model weights are loaded, select contiguous Q8_0 matrices stored in normal CPU or CPU_Mapped buffers. Preload whole matrices once into the driver arena. Smallest matrices are considered first, with stable model order for ties. This is a capacity heuristic, not a measured benefit-per-byte ranking.
- Use the arena size reported by the driver, not the requested size. Reserve only 128 bytes for the shared runtime's required staging slots. Never execute a partially resident matrix or stage weights during inference.
- Offload only single-thread `MUL_MAT` with a single F32 or Q8_0 activation vector and contiguous F32 output. Use the normal CPU implementation for batches, other types/layouts, unregistered weights, reference mode, or multiple compute threads. `MUL_MAT_ID` is unchanged.
- On first eligible use, run the normal CPU operation and FPGA operation three times each. Compare their results and keep FPGA dispatch only when measured FPGA time is at least 5% lower. FPGA timing includes activation quantization, DMA-buffer copies, submission, waiting, and copying the result to the tensor. Preloading is excluded. This short calibration is noisy and not a substitute for repeated end-to-end measurements.
- Always validate the first eligible result, even when calibration is disabled. Optional continuous validation runs a CPU reference on every accelerated call. Validation uses `abs(error) <= 0.01 + 0.002 * abs(CPU result)`; this is a smoke check, not a perplexity guarantee.
- If opening the device fails, use CPU. On execution error or validation failure, disable acceleration for the rest of the process and compute/retain CPU results. Do not reuse DMA buffers after uncertain completion. The existing driver quarantines allocations on close if DMA completion is uncertain.
- Release registrations and close the device when the owning model is destroyed. A second simultaneously loaded model uses CPU. Registered base weights must remain immutable; release before modifying weights through custom code. LoRA matmuls that do not use registered base tensors stay on CPU.

Matrices rejected by calibration retain their arena allocation until model release. The first version does not compact/repack or refill the arena after calibration. Use the tensor-name filter and startup logs to refine selection in a new process. Preloading unused matrices is also possible because registration occurs before execution graphs are available.

## Build on the server

Keep `hal/llama.cpp-master`, `hal/tiled-gemv`, and `hls/tiled-gemv` in their current relative locations. The build compiles the existing HAL runtime sources rather than duplicating the driver ABI.

For a Linux server with an ARM64 Linux cross-compiler on PATH:

```sh
cd hal/llama.cpp-master
cmake -S . -B build-tiled-arm64 \
  -DCMAKE_SYSTEM_NAME=Linux \
  -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=OFF \
  -DGGML_CPU_TILED_GEMV=ON \
  -DGGML_BACKEND_DL=OFF \
  -DGGML_NATIVE=OFF \
  -DGGML_CPU_ARM_ARCH=armv8-a \
  -DGGML_CPU_REPACK=OFF \
  -DGGML_CPU_KLEIDIAI=OFF \
  -DGGML_BLAS=OFF \
  -DGGML_OPENMP=OFF \
  -DLLAMA_OPENSSL=OFF \
  -DLLAMA_BUILD_MTMD=OFF \
  -DLLAMA_BUILD_TESTS=ON
cmake --build build-tiled-arm64 --target llama-cli llama-bench test-tiled-gemv -j8
```

Use the actual installed toolchain prefix and matching board sysroot. For a native board build, omit the system/compiler settings and use `-DGGML_NATIVE=ON` instead. Repack and KleidiAI are disabled above to keep model weights in the standard Q8_0 layout. No additional inference thread is introduced.

Copy the binaries from `build-tiled-arm64/bin/` to the board. Static project libraries do not remove the executable's libc/libstdc++ compatibility requirements.

## Test and run on the board

First run the mock integration test. It does not open `/dev/tiled_gemv` or require the overlay:

```sh
taskset -c 0 ./test-tiled-gemv
```

It covers resident reuse, CPU_Mapped weights, prompt-batch fallback, capacity fallback, model ownership/reload, missing-device fallback, and validation failure. Mock timing is not hardware performance. The test sets its own mock environment inside its process.

Then load the current overlay/driver using `hal/tiled-gemv/load.py` as before. Do not run the standalone GEMV application concurrently: the device has an exclusive owner.

```sh
# First check: CPU validation on every accelerated call (slow).
taskset -c 0 env GGML_TILED_GEMV=1 GGML_TILED_GEMV_VALIDATE=1 \
  ./llama-cli -m /path/to/model-q8_0.gguf \
  -ngl 0 -t 1 -tb 1 -c 128 -b 128 -ub 128 -p "Hello" -n 16

# CPU baseline using the identical binary and model.
taskset -c 0 env GGML_TILED_GEMV=0 \
  ./llama-bench -m /path/to/model-q8_0.gguf -ngl 0 -t 1 -p 0 -n 64 -r 5

# Resident FPGA plus CPU fallback, normal validation cost only on first use.
taskset -c 0 env GGML_TILED_GEMV=1 GGML_TILED_GEMV_VALIDATE=0 GGML_TILED_GEMV_MOCK=0 \
  ./llama-bench -m /path/to/model-q8_0.gguf -ngl 0 -t 1 -p 0 -n 64 -r 5
```

Use a normal prompt batch size; do not return to `-b 1 -ub 1`. The hook handles single-vector calls independently of the configured maximum batch size. First-use calibration can occur during warmup or the first decode; inspect logs when interpreting short runs. Run a separate baseline with the original optimized CPU configuration as well if you normally enable other CPU acceleration libraries.

## Environment controls

| Variable | Default | Meaning |
| --- | --- | --- |
| `GGML_TILED_GEMV` | off | Set to `1` to register model weights and enable offload |
| `GGML_TILED_GEMV_DEVICE` | `/dev/tiled_gemv` | Device path |
| `GGML_TILED_GEMV_CACHE_MIB` | available arena minus 128 bytes | Cap residency; integer 0 disables registration |
| `GGML_TILED_GEMV_FILTER` | unset | Only preload tensor names containing this substring, e.g. `attn_v.weight` |
| `GGML_TILED_GEMV_CALIBRATE` | on for hardware | Set to `0` to force eligible resident matrices onto FPGA after first-result validation |
| `GGML_TILED_GEMV_VALIDATE` | off | Set to `1` for continuous CPU comparison |
| `GGML_TILED_GEMV_MOCK` | off | Set to `1` for host-only numerical emulation; never use for performance claims |

Startup logs list resident tensors and used bytes. First-use logs report CPU/FPGA timings and dispatch decisions. Model release logs report FPGA hits, fallback calls, calibration rejections, errors, preload time, and streamed bytes (must be zero). The fallback counter counts single-thread calls that reach this hook, not every model operation.

## Verification status

Source review and tests are provided. No completed local build or execution of the new integration has been performed; local builds were stopped at the user's request. Run the server build and integration test before hardware inference. Board numerical checks, achieved speedup, calibration stability, and model-level accuracy remain to be measured.
