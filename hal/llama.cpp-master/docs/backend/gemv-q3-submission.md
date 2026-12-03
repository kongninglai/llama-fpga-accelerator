# GEMV Q3/Q6 submission review

The submission root must be the contents of `llama.cpp-master`, with its
`CMakeLists.txt`, `ggml/`, `src/`, and `tools/` directly at the root. Submitting
the development repository with llama nested under `hal/` is a different layout.

## Default build and run behavior

A fresh configuration targeting Linux AArch64/ARM64 enables `GGML_CPU_GEMV_Q3`.
The userspace HAL is included as ordinary source files under
`ggml/src/ggml-cpu/gemv-q3-hal`; it does not depend on a sibling HAL directory.
No custom compile script or accelerator-specific CMake option is required.

```sh
# Course server: the normal cross toolchain is still required.
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE=/home/projects/gerstl/ece382m/ultra96_toolchain.cmake
cmake --build build --target llama-cli llama-server llama-bench --parallel 8
```

Use CMake >= 3.18 and the course ARM64 sysroot/compiler. The toolchain must set
`CMAKE_SYSTEM_NAME=Linux` and `CMAKE_SYSTEM_PROCESSOR=aarch64` (or `arm64`).
Native ARM64 board builds omit the toolchain argument. Do not reuse or submit
old build directories: a cached `GGML_CPU_GEMV_Q3=OFF` overrides the default.
The configure log must contain `GEMV Q3: compiled in, bundled HAL`.

Default runtime behavior:

- FPGA enabled, including native Q6 when advertised by the driver.
- Validation and profiling off; direct output enabled.
- One compute thread, one batch thread, microbatch size 1, GPU layers 0.
- One server slot; server and inherited threads pinned to one allowed CPU.
- `llama-bench` also defaults to one thread, microbatch 1, GPU layers 0.
- Unsupported operations retain CPU fallback; no weight requantization is added.

Explicit command-line/environment options still override these defaults.
The model path and normal benchmark host/port arguments are still required by
their respective tools. No wrapper, `GGML_*` variables, or extra acceleration
flags are required:

```sh
python3 benchmark.py --llama-server /path/to/build/bin/llama-server \
  --model /path/to/LFM2.5-350M.i1-Q3_K_S.gguf
```

## Kernel and device-tree contract

The module's compiled defaults are `max_pin_mb=1024`, `copy_fallback=1`, and
`cache_output=1`. The pin budget is not a 1 GiB contiguous DMA allocation.
Llama disables the driver's optional stage timers on opening the device.

```sh
# Native board, in the HAL source directory, with prepared matching headers:
make
# Or build only the module:
make module

# After programming the FPGA and applying the matching device-tree overlay:
sudo insmod ./q3_drv.ko
```

Plain `make` builds the module, test application and DTBO. It requires native
GCC, make, dtc, and `/lib/modules/$(uname -r)/build`. A server cross build still
needs the board's prepared kernel tree and compiler, for example:

```sh
make module KDIR=/path/to/prepared/board-kernel \
  CROSS_COMPILE=/path/to/aarch64-linux-gnu-
```

`ARCH=arm64` is already the Makefile default. No design-specific `KCFLAGS` or
module parameters are required by this source. Kernel headers, generated files,
symbol versions and compiler support must match the board kernel; this review
does not establish that an arbitrary kernel-header installation is usable.
Do not edit vermagic or force an incompatible module to load.

The grader's JSON describes the compiled module and DTBO; merely including
driver source does not provide those artifacts. The supplied module reports
`5.15.19-xilinx-v2022.1 SMP mod_unload aarch64`. The DTBO binds
`ece382m,gemv-q3-1.0` at `0xA0000000`/256 KiB and disables the stock
`/fabric@A0000000` UIO node. It requires the original PYNQ base tree and its
`amba`/`zynqmp_clk` symbols. Loading a module alone does not program the FPGA or
create that DT node.

`/dev/gemv_q3` is root-only (0600). The user confirmed the grader runs the server
as root. The grading environment must set the allowed CPU frequency (299999 kHz)
and load the matching bitstream/HWH, DTBO and module before launching the server.
The executable does not change CPU frequency or boot configuration.

## Selected deployment and packaging

Selected hardware: `hls/gemv-q3/impl-q6/200hls-at-250mhz-v31-retry` from the
development repository. It uses the preserved 5 ns HLS schedule with a 250 MHz
Vivado implementation, IP version 3.1. PL0 is a 100 MHz reference; the Clocking
Wizard generates the accelerator clock. A driver log reporting PL0 does not
measure the generated clock. Keep the bitstream and HWH from this same build.

The model is [LFM2.5-350M.i1-Q3_K_S.gguf](https://huggingface.co/mradermacher/LFM2.5-350M-i1-GGUF/blob/3d5f8efdcd4bf36dd08689f3cfc9f47c40fdb78f/LFM2.5-350M.i1-Q3_K_S.gguf).
The pinned URL's advertised SHA-256 matches the board profiling manifest:
`49e2e16e74ae6d69bbfda11badf9ed20c133d8b719351bb0a68afd3fdc6f4bb9`.

From the development repository, stage into a new directory outside it:

```sh
python3 hal/gemv-q3/scripts/stage_submission.py ../submission-gemv-q3
```

This copies source (including current edits), the existing `.ko`/`.dtbo`, the
selected bit/HWH, HLS source, Tcl and implementation reports. It generates
`submission.json` using the supplied course example and hashes the copied
artifacts. It does not build, download the model, load hardware, commit or push.
Use `--module` and `--dtbo` to select newly compiled artifacts if needed.
The destination must not already exist. Source staging uses this development
repository's Git file list; ignored build outputs/caches are excluded.

In the staged tree, the HAL source is `accelerator/hal/gemv-q3/`, HLS source is
`accelerator/hls/gemv-q3/`, and Vivado reports/BD Tcl are in
`accelerator/hardware/`. Deployment binaries and `submission.json` are at root.
Development build/profiling scripts are included for reference; compile llama
from the submission root using the commands above.

Validate the JSON against the official `submission.schema.json` on the course
server. The example establishes the fields used here, but is not a substitute
for that schema. Copy the staged contents into the Classroom repository root;
preserve its `.git` directory. Verify deployment files are tracked before a
deliberate push to `main`, which triggers grading.

## Verification limits

This review checked sources, bundled HAL equality, compiled module defaults and
vermagic, DTBO contents, HLS register offsets, selected hardware metadata, and
submission file hashes. It did not compile llama/the kernel/HLS/Vivado locally
or run the board suite. The selected hardware's performance and the 30-minute
benchmark limit require a full board run with the newly built server.

At startup expect `enabled=1`, nonzero registrations, `validate=off`, and
`profile=off`. At exit expect completed FPGA calls, `stopped=0`, and zero
validations. `device unavailable`, zero registrations, or `stopped=1` means
successful server startup alone is insufficient to claim FPGA acceleration.
