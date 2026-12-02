# Ultra96 Q2_K/Q3_K GEMV

This private-fork integration uses `hal/gemv-q3` and the native page-table accelerator in `hls/gemv-q3/src`. It is opt-in at build time (`GGML_CPU_GEMV_Q3=ON`). In that build, acceleration is enabled by default at runtime, with validation off. Builds without this option retain normal CPU behavior.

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

The hook accelerates normal single-vector `MUL_MAT` with registered immutable native Q2_K/Q3_K CPU weights and F32/Q8_K activations. It retains CPU fallback for other cases. Numerical validation is off by default; use `GGML_Q3_VALIDATE=first` or `all` to enable it. Registration does not convert weights or allocate a model-sized coherent arena. Model storage must not change while registered. Only one model/session uses the device; inference must use one CPU thread.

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
