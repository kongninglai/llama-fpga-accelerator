# Native Q2_K/Q3_K/Q6_K Ultra96 HAL

This is the software counterpart of `hls/gemv-q3/src/gemv_q2k_u96.cpp`. Fresh Linux ARM64 llama builds enable this backend by default. It is not a reproduction of the original software that produced 9.59 tok/s. Board correctness and throughput still need to be established. No local compilation or board testing was performed during implementation.

The driver pins immutable model pages once, creates a 64-bit page table of DMA addresses, and retains the mappings until the session closes. Weights stay in their native Q2_K/Q3_K layouts; they are not copied into a large coherent arena. Activations and page tables use coherent allocations. Output uses cacheable streaming DMA with explicit ownership synchronization, falling back to coherent allocation if necessary. A large CMA boot reservation is therefore not required by this design. Long-term pins still consume RAM and can fail; llama falls back for matrices it cannot register.

If long-term pinning returns a short count (including zero), `ENOMEM`, or `EFAULT`, the driver now defaults to a one-time copy into ordinary, noncontiguous driver-owned pages (`copy_fallback=1`). These pages use the same DMA page table and remain resident until close; there are no per-GEMV weight copies. This avoids relying on the failing user-page pin path without dropping the long-term-pin protection. It costs an extra weight-sized RAM allocation and startup copy. The ioctl ABI is unchanged, so only the module needs rebuilding. `dmesg` identifies each copied registration. Existing userspace fields labelled `pinned`/`pages` and the `max_pin_mb` budget count both pinned and copied resident pages; registration timing includes the copy. Set `copy_fallback=0` when inserting the module to diagnose the pin-only path. If either registration method fails, llama still falls back to CPU for that matrix. The original ENOMEM copy path has passed board tests; the extension for partial pins and EFAULT still needs board verification.

## Hardware/software contract

- Linux ARM64, little endian, 4 KiB pages; driver targets the board's 5.15 kernel API.
- One accelerator, one process/session, single-thread inference. Device is `/dev/gemv_q3`, mode 0600. Driver module is `q3_drv.ko`.
- AXI-Lite CTRL at `0xA0000000`, range `0x40000`. All four masters (`gmem0`, `gmem3`, `gmem2`, `gmem1`) must reach low DDR `[0, 0x80000000)` in the same DMA address domain. `gmem0`/`gmem3` are the weight readers; `gmem2` reads page tables; `gmem1` handles activations/output. This differs from the old two-engine tiled accelerator.
- The supplied DT overlay assumes noncoherent HP connections and PL0 clock (`zynqmp_clk` 71). Do not add `dma-coherent` for these ports. If your design uses another PL clock, change the DT clock and verify the actual hardware wiring.
- Weight pointer registers `0x90`/`0xA0` are programmed to **zero**: the page table already contains absolute DMA addresses. Probe signatures must be `0x51334B31` and `0x444D4132`.
- Each job supports 1..64 blocks of 256 columns and 1..8192 rows. Q2_K uses 84 bytes/block; Q3_K 110; Q8_K activation 292. Larger row counts are tiled in userspace.
- Completion is polled in the kernel. No IRQ is required. Job timeout is 2 seconds in the supplied clients; the ABI permits 1..20000 ms. A timeout retains pins and coherent memory and prevents module unloading, because DMA completion is unconfirmed. Reboot before reprogramming after a timeout.
- Registered memory and the backing model file must remain immutable until close; no in-place model updates, training, file replacement/truncation, or reprogramming while a session is open. CPU read-only access is retained for fallback. The caller must own the weights for the session lifetime.
- Up to 512 registrations, with a default 1024 MiB pin budget, including page rounding and overlapping pages. This is a cap, not an allocation request. `max_pin_mb=` changes it when loading the module.

The implementation follows the Linux [DMA pinning API](https://www.kernel.org/doc/html/v5.15/core-api/pin_user_pages.html) and [DMA mapping API](https://www.kernel.org/doc/html/v5.15/core-api/dma-api-howto.html). Registration performs initial DMA mapping/cache maintenance; it is excluded from steady-state GEMV timings.

## 1. Build manually on the server or board

Standalone test, on a server with the course toolchain in PATH:

```sh
cd llama-fpga-accelerator/hal/gemv-q3
command -v aarch64-linux-gnu-gcc
make app CROSS_COMPILE=aarch64-linux-gnu-
make overlay
```

If the compiler has a different prefix, supply that prefix or `APP_CC=/absolute/path/to/compiler`. The toolchain must target the board's userspace/sysroot. The loader does not compile anything.

Build the kernel module against the **running board kernel**, not the Vitis version:

```sh
# On the board, using its prepared matching kernel build tree:
make module KDIR=/lib/modules/$(uname -r)/build ARCH=arm64 CROSS_COMPILE=

# Alternatively on the server, with the board's exact prepared kernel tree:
make module KDIR=/home/projects/gerstl/ece382m/linux-xlnx \
    ARCH=arm64 CROSS_COMPILE=/path/to/toolchain/bin/aarch64-linux-gnu-
```

The kernel tree must contain its generated ARM64 headers, matching `.config`, `Module.symvers`, kernel release, and usable host tools. `modules_prepare` alone does not generate symbol versions. Do not edit vermagic or force-load a v2022.2 module on the v2022.1 kernel. Compare `modinfo -F vermagic q3_drv.ko` with board `uname -r`.

Build llama on the server with your course toolchain file:

Use CMake 3.18 or newer (the CLI asset helper requires it). The script prefers `/usr/bin/cmake`; override it with `CMAKE_BIN=/path/to/cmake`. This llama revision defines `llama-cli` only when `LLAMA_BUILD_SERVER=ON`, because the CLI reuses server libraries. The script enables that option while disabling web UI builds/downloads and the unified app. It builds the listed targets and their libraries; it does not run a server.

```sh
# From hal/gemv-q3. The clean llama tree currently has no toolchain file checked in.
bash scripts/build_llama.sh /home/projects/gerstl/ece382m/ultra96_toolchain.cmake
```

Output: `../llama.cpp-master/build-q3/bin/{llama-cli,llama-bench,llama-perplexity,test-gemv-q3}`. The script enables `GGML_CPU_GEMV_Q3`, disables backend DLL loading/repacking/OpenMP, uses ARMv8-A, and builds only these targets. `BUILD_SHARED_LIBS=OFF` links project libraries statically; the executable can still depend on target libc/libstdc++. Copy these binaries, `build/q3_test`, `q3_drv.ko`, `build/gemv-q3.dtbo`, and the HAL scripts to the board. For profiling call stacks, invoke the build script with `BUILD_TYPE=RelWithDebInfo`; this keeps `-O3`, adds debug symbols and preserves frame pointers. Keep CPU/FPGA comparisons on that same binary.

## 2. Verify and load the matching hardware

First check the **exported IP** register header (not just the source header):

```sh
python3 scripts/check_registers.py /path/to/exported/drivers/gemv_q2k_u96_v1_0/src/xgemv_q2k_u96_hw.h
```

Use the bitstream and same-build `.hwh` with the same basename. Start from the original PYNQ base tree, with accelerator autoload disabled, no old accelerator driver, no active FPGA/UIO users, and no applied overlay. This loader deliberately does not remove existing overlays or drivers. The supplied DTBO disables the original `/fabric@A0000000` generic-uio node and creates the new device under `amba`. It requires base symbols `amba` and `zynqmp_clk`.

```sh
cd /opt/llama-fpga-accelerator/hal/gemv-q3
# Enter a root Bash shell first if not already root: sudo -i
source /etc/profile.d/pynq_venv.sh
source /etc/profile.d/xrt_setup.sh
/usr/local/share/pynq-venv/bin/python3 load.py \
    --bitstream /opt/llama-fpga-accelerator/hls/gemv-q3/impl/Ultra96_Design_wrapper.bit \
    --ip gemv_q2k_u96_0
ls -l /dev/gemv_q3
dmesg | tail -40
```

Set `--ip` to the actual HWH instance name if different. The loader checks HWH control addressing and kernel release, programs through PYNQ, applies the DTBO, and inserts the driver. PL clock configuration comes from the HWH; the driver logs the kernel-reported rate. Inspect Vivado reports to verify it matches the intended PL clock. It does not edit `/boot`, `uEnv.txt`, bootargs, CPU frequency, or CMA configuration.

Calling the venv's Python executable alone does not source XRT. Source both environment scripts in the root shell that runs the loader, without another `sudo` that may discard the environment. If `xrt_setup.sh` is absent, check for the installed XRT setup script at `/opt/xilinx/xrt/setup.sh`. Before loading, device discovery can be checked with `/usr/local/share/pynq-venv/bin/python3 -c 'from pynq import Device; print(Device.devices)'`. An empty list needs environment/FPGA-manager investigation; it does not establish a bad accelerator bitstream.

## 3. Correctness before performance

Run as root, with the project-required 299999 kHz (approximately 300 MHz) CPU setting established separately:

```sh
taskset -c 0 ./build/q3_test 3 4608 1024 20 0
taskset -c 0 ./build/q3_test 2 129 1024 2 4093
taskset -c 0 /path/to/test-gemv-q3
bash scripts/profile_micro.sh ./build/q3_test /tmp/q3-micro-01
```

The standalone test uses an independent scalar decoder, randomized packed blocks (including signed scales and activation -128), first/final correctness checks, changed activations, an invalid-descriptor rejection, arbitrary byte offsets, and page boundaries. It emits per-job CSV and excludes its first warmup from CSV. The script sweeps row sizes, all 16 byte alignments, page crossings, maximum columns, and the 8192-row tile boundary. Add the model's observed shapes from `*.tensors.csv` to the sweep for representative performance.

`test-gemv-q3` uses **llama's actual quantizer and CPU graph**, checks Q2_K/Q3_K, maximum columns, multiple tiles, changed activations with reused registrations, and multi-vector CPU fallback. It fails if an expected FPGA call silently falls back. It is a hardware-only executable, intentionally excluded from ordinary CTest. Numerical tolerance is `0.01 + 0.002 * abs(cpu)`; record maximum errors as well as pass/fail.

## 4. Run llama

```sh
taskset -c 0 env GGML_GEMV_Q3=1 GGML_Q3_VALIDATE=0 \
    /path/to/llama-cli -m /path/LFM2.5-350M.i1-Q3_K_S.gguf \
    -ngl 0 -t 1 -tb 1 -b 128 -ub 1 -c 512 -p 'Hello' -n 32
```

Use `GGML_GEMV_Q3=0` for CPU-only. A startup line reports registrations, pin footprint and PL frequency. The exit line reports attempted and successfully completed accelerated matrix calls, jobs, observed fallbacks, validations and whether acceleration stopped. With profiling disabled, normal fallback counts are not collected to avoid map updates on the CPU path.

Environment variables:

| Variable | Meaning |
|---|---|
| `GGML_GEMV_Q3=1` | Enable this implementation; default on in accelerator builds (`0` disables) |
| `GGML_Q3_DEVICE=/dev/gemv_q3` | Optional device override |
| `GGML_Q3_VALIDATE=first` | Opt in: compare first call per matrix against CPU |
| `GGML_Q3_VALIDATE=all` | Compare every accelerated call; correctness runs only |
| `GGML_Q3_VALIDATE=0` | Disable numerical comparison (default) |
| `GGML_Q3_PROFILE=/tmp/run/q3` | File prefix; parent directory must exist |

Only contiguous native Q2_K/Q3_K/Q6_K 2D weights, a single F32/Q8_K vector, and contiguous F32 output are accelerated. Other quantization types, batched matmul, attention, convolution, unsupported shapes, repacked buffers and registration failures remain on CPU. One loaded model/session is supported at a time; additional models fall back. Registration is at model load and cleanup precedes weight storage destruction. With validation off, each completed tile is copied directly into the graph output. If any tile fails, the entire result is recomputed on CPU before the operation returns. Validation uses a separate buffer and commits only after all tiles pass. A runtime error or validation mismatch disables acceleration for the session and computes/retains a complete CPU result.

No new quantization is applied to model weights. The reported **41% accuracy must be compared with CPU using the same GGUF, evaluation dataset and scoring settings**; numerical matmul tests alone do not establish task accuracy.

## 5. Capture the profiling package

```sh
# Default: validation tg4, CPU/FPGA speed tg16 r3, CPU/FPGA profiles tg8 r1.
# Each llama-bench run also has its own warmup.
sudo env Q3_PERF=1 bash scripts/profile_board.sh \
    /path/to/llama-bench /path/LFM2.5-350M.i1-Q3_K_S.gguf /tmp/q3-profile-01

# Shorter first pass:
sudo env Q3_TOKENS=8 Q3_REPEATS=1 bash scripts/profile_board.sh \
    /path/to/llama-bench /path/model.gguf /tmp/q3-profile-short
```

The script requires 299999 kHz on the selected CPU (`Q3_CORE=0` default), pins the inference process and inherited threads to that CPU, and sets llama to one thread. It records clock settings before/after; if a governor changes frequency mid-run, repeat under the fixed project frequency. It makes no system-setting changes. Optional perf collection needs the existing `perf` tool/permissions; failures are retained in logs. Use uninstrumented `cpu-speed`/`fpga-speed` for throughput, not validation or profile runs.

Outputs:

| Data | Artifact / interpretation |
|---|---|
| Model/binary identity and exact settings | `sha256.txt`, `version.txt`, each `command.txt`, benchmark JSON |
| CPU, PL clocks, memory/CMA, kernel, temperature | `before/`, `after/`; inaccessible debugfs data is recorded as an error, not guessed |
| Real decode throughput and variance | `cpu-speed/bench.json`, `fpga-speed/bench.json` |
| Registration coverage/cost and unsupported tensor types | `*.tensors.csv`: native bytes, pin pages, reason, registration ns, completed calls |
| Activation quantization overhead | `quant_ns` in tensors CSV, once per matrix call |
| Per-tile host and kernel timing | `*.jobs.csv`: tensor/call/row range, bytes, ioctl wall, input copy, register programming, polling wait, output copy, kernel total, status/error |
| CPU fallback reasons | `*.fallback.csv`; collected for observed normal matmul hooks, not every graph operation |
| Per-matrix total wall time | `op_calls` / `op_ns` in tensors CSV for matched CPU/FPGA profile comparison; `commit_ns` measures final userspace output copy |
| Remaining CPU work | `*.ops.csv`: single-thread wall time grouped by op/type; `+fused` includes the entire fused group |
| Linux CPU hotspots / cache behavior | optional `perf-*-report.txt`, `perf-*.data`, `perf-*.csv`; includes startup and warmup |
| Quick interpretation | `summary.txt`; regenerate with `python3 scripts/summarize.py RESULTS` |

Profile filenames include PID and session number to avoid model reload overwrites. CSVs cover warmup **and** measured calls; they are not divided by token count automatically. Tensors with no matmul calls can still be registered (e.g. embeddings); inspect inventory before optimizing registration policy. Operator time includes CPU reference validation, hardware wait, and CSV overhead. `run_ns`/ioctl wall includes nested kernel times, so do not sum them. `wait_ns` is a host polling interval, **not** a hardware cycle/AXI counter. Payload bytes / wall time is effective throughput, not physical DDR traffic; page-table reads, padding and other masters add traffic.

If tokens/s is unchanged and calls=0, inspect registration and fallback logs before tuning HLS. If copying/staging had been the bottleneck, this design removes per-call weight copies. If wait dominates, inspect the hardware pipeline below. If CPU operators dominate after offload, use `ops.csv`/`perf` to identify them rather than increasing DMA lanes blindly.

## 6. Accuracy and hardware profiling

To repeat the exact evaluation that produced 41%, supply its original command (dataset/harness was not provided):

```sh
bash scripts/profile_accuracy.sh /tmp/q3-accuracy-01 /path/model.gguf -- \
    /path/to/your-evaluator SAME_DATASET_AND_SEED_ARGUMENTS
```

The evaluator must load this modified llama binary/library, use one inference thread, inherit the Q3 environment, and expose its stderr. The wrapper runs CPU and FPGA with the same command and captures outputs; it cannot infer or change the harness's dataset, prompt template, metric, seed or model path. Keep those fixed and save the dataset version/hash and scoring results. The wrapper requires observed FPGA calls and no validation failure. Validation is enabled for correctness and must not be used for speed claims. For an additional language-model check, run `llama-perplexity` with identical text/context/seed, `-t 1 -tb 1 -ub 1`, once per mode; perplexity is not the original accuracy metric.

On the HLS server:

```sh
vitis_hls -f /path/to/hal/gemv-q3/scripts/profile_hls.tcl
# To match a 150 MHz target (only if that is the tested design's target):
Q3_HLS_CLOCK_NS=6.666667 vitis_hls -f /path/to/hal/gemv-q3/scripts/profile_hls.tcl
```

Results are in `hls/gemv-q3/build/profile/q3_profile/solution1/`. Save `syn/report`, `sim/report`, `sim/verilog`, tool logs and the exact source revision. Inspect actual loop II/latency, inferred memory/burst behavior, resource use and Dataflow Viewer read/write blocking/FIFO occupancy for `fetch_weights`, `merge_weight_pages`, `collect_frames`, `slice_frames`, `dot_blocks` and accumulation/output. The [2022.2 Dataflow Viewer](https://docs.amd.com/r/2022.2-English/ug1399-vitis-hls/Dataflow-Viewer) needs co-simulation profiling and multiple top-level calls; the supplied script enables it and the existing testbench has multiple calls. This small testbench checks framing and arithmetic; it does **not** simulate full-model DDR contention or long-row steady state. Enlarging it also requires increasing HLS co-simulation pointer depths, not just loop counts.

In Vivado, open the implementation used to produce the tested bitstream, open its block design as needed, then:

```tcl
open_run impl_1
source /path/to/hal/gemv-q3/scripts/profile_vivado.tcl
```

Save `q3-vivado-reports/`, the matching `.bit/.hwh`, exported HLS register header, and their hashes. Timing closure at the actual clock is essential. The power report is a tool estimate unless backed by activity data; it is not board power measurement.

For **actual per-port AXI traffic/stalls**, the present HLS ABI has no counters. Add AXI Performance Monitor or ILA in a separate diagnostic bitstream on both weight masters and the activation/page-table paths. Capture, per GEMV interval, read beats/bytes, transactions/burst lengths, AR stall cycles, R stall cycles, latency and simultaneous activity on both weight ports. Use the same shapes/clocks and compare diagnostic timing against the uninstrumented bitstream. Export monitor configuration plus counter units/clock/window so the data is interpretable. An ILA trace can show `ARVALID/ARREADY/ARLEN`, `RVALID/RREADY/RLAST` and job start/done; its limited capture depth is not a whole-run bandwidth measurement. There is no honest software-only substitute for these missing hardware observations.

The existing merge emits at most one 128-bit beat/cycle, even though two weight readers exist. Compare achieved payload bandwidth to this **16 bytes/cycle frontend limit**, then use stall data to decide whether page fetch, AXI, framing, arithmetic or output is limiting. Do not assume two ports guarantee twice the end-to-end bandwidth.

## Q6-capable hardware (IP 1.1)

Rebuild the driver, application and llama binaries after updating these sources.
Existing ioctl layouts remain ABI version 1; the new CAPS ioctl (0x73) returns
version 1 and a format bitmask (bits 2, 3 and 6). New software on an older driver
uses Q2/Q3 only. The new driver probes Q6 hardware before accepting type 6; an
unsupported signature retains Q2/Q3, while a probe timeout fails device probing.
Q6 registration, DMA ownership and timeout quarantine follow the existing rules.

On the board, using the prepared headers for the **running** kernel:

```bash
cd /opt/llama-fpga-accelerator/hal/gemv-q3
make app
make module
```

On the server, rebuild llama with the existing toolchain:

```bash
CMAKE_BIN=/usr/bin/cmake bash scripts/build_llama.sh /home/projects/gerstl/ece382m/ultra96_toolchain.cmake
```

Deploy the new module/binaries and matching Q6 bit/HWH. Stop applications before
normal module unloading; never force unload a quarantined timed-out driver.
Use the existing loader procedure. The DTBO/register addresses do not change.
Driver logs should show `supported formats mask=0x4c (Q6=1)`.

Run on one core at the required 299999 kHz CPU setting:

```bash
taskset -c 0 ./build/q3_test 6 128 1024 2 0
taskset -c 0 ./build/q3_test 6 8193 1024 2 4095
taskset -c 0 ./build/q3_test 6 65536 1024 2 0
# Path depends on where the rebuilt llama binaries were deployed:
taskset -c 0 ./llama-bins/test-gemv-q3
Q3_ITERATIONS=2 bash scripts/profile_micro.sh ./build/q3_test /tmp/q236-micro-01
Q3_TOKENS=8 Q3_REPEATS=1 bash scripts/profile_board.sh \
  ./llama-bins/llama-bench /path/LFM2.5-350M.i1-Q3_K_S.gguf /tmp/q236-board-01
```

The application accepts exactly types 2, 3, 6 and up to 65536 rows, splitting at
8192 rows. Scalar references decode native Q6 and compare first/last iterations.
Unknown formats and out-of-range descriptors are checked without launching DMA.
The llama integration test now requires Q6 hardware and checks CPU/FPGA numerical
agreement, tile boundaries, activation changes, registration reuse and batch fallback.

`GGML_Q3_Q6=0` disables Q6 registration/offload for comparison; default enables it
when supported. Existing `GGML_GEMV_Q3`, device and validation variables retain
names and behavior. Native Q6 uses Q8_K activations and no model requantization.
Unsupported hardware/registration/layouts fall back to CPU; failed direct-output
operations are fully overwritten by CPU computation before returning. Tied tensors still share a registration.

The board profiling script now includes `q23-speed`/`q23-profile` (Q6 disabled)
and `fpga-speed`/`fpga-profile` (Q6 enabled), plus CPU and all-operation validation.
It requires a model with observed Q6 operations and checks completed Q6 matrices,
so an old driver or failed registration cannot silently pass the comparison.
Per-job CSVs identify type 6 and include bytes and copy/program/wait/output times;
per-tensor CSVs include registration time, fallback reason and complete matrix counts.
Warmup is included in profile CSVs, but startup registration is recorded separately.
For the 65536x1024 head: 52.5 MiB resident weights and eight jobs per invocation.
With one warmup plus eight generation calls, expect nine completed head operations
and 72 head jobs if the model graph remains the same. Check actual PL frequency
alongside throughput; validation runs are not speed measurements.

No local compilation or hardware verification was performed for this extension.
Run the application and integration tests before interpreting performance results.

PYNQ deployment: keep the matching `.bit` and `.hwh` together, but keep the
`.xsa` in a separate directory. Some PYNQ versions detect a same-name XSA and
then incorrectly pass the BIT filename to the XSA metadata parser, raising
`UnknownInputFileExtension`. The Vivado script now keeps the XSA in `reports/`.

## Partial-pin registration fix

A short `pin_user_pages_fast` return used to be converted to EFAULT without
trying the copy path. The driver now releases all partial pins, clears their
count and pointer array, and copies the whole immutable region into owned pages.
It also attempts this for ENOMEM/EFAULT. Other negative errors retain their
original failure behavior, and `copy_fallback=0` still disables all copying.
Copy failures free every allocated page and do not charge the resident budget.
Successful copied registrations log `pin_result` (the original pin return).

Only the kernel module must be rebuilt for the fix; no new HLS, DTBO or llama
binary is required. With no accelerator applications running, unload the old
module normally and insert the new module with your existing parameter values.
Do not reprogram the FPGA or remove the overlay for this driver-only update.

```bash
make module
sudo rmmod q3_drv
sudo insmod ./q3_drv.ko
```

An optional new application regression protects the second page of a two-page
allocation, checks registration fails with EFAULT twice without charging resident
bytes, then runs the normal valid-matrix test. To use it, also rebuild the app:

```bash
make app
taskset -c 0 env Q3_TEST_REGISTRATION_FAULTS=1 ./build/q3_test 6 128 1024 2 0
```

This intentionally produces failed registration diagnostics; run it separately
from performance profiling. It checks unreadable-memory rejection and budget
cleanup, but does not force the kernel to take a particular pinning path.
Then rerun the model profile into a fresh output directory. Expect the previously
failed matrices to register via copies (e.g. `pin_result=30 pages=496`) if their
memory is readable and allocations succeed. Confirm `registration_errno_14`
falls away and FPGA completion counts recover. Copying occurs at registration,
not per GEMV, and its time remains recorded separately.

## Course benchmark.py / llama-server

The build script now also builds `llama-server`. If `build-q3` is already
configured with this backend, build only the missing executable on the server:

```bash
/usr/bin/cmake --build ../llama.cpp-master/build-q3 --target llama-server --parallel 8
```

Copy `../llama.cpp-master/build-q3/bin/llama-server` to the board's
`hal/gemv-q3/llama-bins/llama-server` and make it executable. Load the accelerator
and updated driver first. Run the course suite from its extracted directory:

```bash
python3 benchmark.py \
  --llama-server /opt/llama-fpga-accelerator/hal/gemv-q3/scripts/run-llama-server.sh \
  --model /home/lab1/models/LFM2.5-350M.i1-Q3_K_S.gguf
```

The optional wrapper defaults to `hal/gemv-q3/llama-bins/llama-server` and
forwards all benchmark arguments unchanged. It adds no server flags or environment
settings: accelerator, validation, thread and affinity defaults come from the new
binary described below. The old `run_llama_server.sh` name forwards to this script.
Use `GGML_GEMV_Q3=0 python3 benchmark.py ...` for a deliberate CPU comparison.
The benchmark process must have permission to access the device (default root-only).
`Q3_LLAMA_SERVER` overrides the executable path, for example to
`/opt/llama-fpga-accelerator/hal/gemv-q3/llama-bins-nof/llama-server`.
Configure the CPU to 299999 kHz and load the FPGA/driver before running; this
wrapper neither changes nor checks those settings. Clear stale environment
overrides before measuring default behavior.

The course benchmark source is not present here: its HTTP/API compatibility with
this newer llama-server remains to be verified. Preserve its stderr if startup
or requests fail. Physical microbatch size 1 can reduce prompt-processing speed;
report prompt and generation throughput separately and use identical settings
for paired CPU/FPGA runs.

## Autograder: direct llama-server, no extra runtime flags

For builds made with `scripts/build_llama.sh` (`GGML_CPU_GEMV_Q3=ON`), the
accelerator is now enabled by default, Q6 is enabled when supported, validation
is off, and profiling remains off unless requested. Common tool defaults are one
compute thread, one batch thread, microbatch size 1, and GPU layers 0. The server
uses one slot by default and pins itself before creating threads to the first CPU
in its existing allowed affinity mask (normally core 0). This includes HTTP
threads. Explicit tool options/environment overrides remain available.
Builds without `GGML_CPU_GEMV_Q3` retain upstream defaults.

Rebuild and deploy the actual binary, not the optional wrapper:

```bash
# Build server, from hal/gemv-q3:
CMAKE_BIN=/usr/bin/cmake bash scripts/build_llama.sh /home/projects/gerstl/ece382m/ultra96_toolchain.cmake
# Copy ../llama.cpp-master/build-q3/bin/llama-server to the board.
# Board, from the course benchmark directory:
python3 benchmark.py \
  --llama-server /opt/llama-fpga-accelerator/hal/gemv-q3/llama-bins/llama-server \
  --model /home/lab1/models/LFM2.5-350M.i1-Q3_K_S.gguf
```

No `GGML_*` environment variables, `taskset`, wrapper or extra server flags are
needed. The FPGA/DTBO/driver must already be loaded and the process must have
permission to open `/dev/gemv_q3`. CPU frequency must still be configured to the
required 299999 kHz by the board environment; the executable does not change it.
Check startup for `enabled=1`, `validate=off`, successful registrations and the
single-core affinity message. Unavailable hardware retains logged CPU fallback.
Clear old exported overrides if they disable acceleration or enable validation.
For deliberate comparisons, `GGML_GEMV_Q3=0` still disables FPGA use;
`GGML_Q3_Q6=0` disables only Q6; `GGML_Q3_VALIDATE=all` enables numerical checks.

## Throughput changes based on the original Q2/Q3 implementation

These software changes work with the existing Q2/Q3/Q6 bitstream:

- `cache_output=1` (driver default) uses a cacheable streaming DMA output buffer,
  synchronizes it for CPU reads after completion, then returns ownership to DMA.
  This targets the slow output copy observed with coherent memory. Allocation or
  mapping failure falls back to coherent memory. Probe logs report the actual mode.
- llama sends output tiles directly into the graph result when validation is off,
  avoiding a second userspace copy. `GGML_Q3_DIRECT_OUTPUT=0` restores buffering
  for comparison. Validation always uses buffering. Any job error disables FPGA
  use for the session and recomputes the full output on CPU.
- llama disables kernel stage timestamps and hot-path userspace timestamps unless
  `GGML_Q3_PROFILE` is set. The optional `Q3_IOC_PROFILE` ioctl preserves existing
  ABI layouts; old drivers still work but retain their timing overhead. New opens
  default to timing enabled for existing applications; `q3_test` explicitly enables
  timing. Completion is still polled every loop; deadline checks occur every 64
  polls, with the existing scheduler yield and timeout quarantine retained.

Rebuild the driver, application and llama using the earlier build instructions;
no HLS/Vivado rebuild or DTBO change is required. Replace the module only after
all clients exit. If the driver is quarantined after a timeout, reboot rather than
forcing its removal. After installing the binaries and module, run:

```sh
# Checks both validated/buffered and unvalidated/direct graph output paths.
taskset -c 0 ./llama-bins/test-gemv-q3
Q3_ITERATIONS=2 bash scripts/profile_micro.sh ./build/q3_test /tmp/q3-micro-new
Q3_TOKENS=8 Q3_REPEATS=3 bash scripts/profile_board.sh     ./llama-bins/llama-bench /path/model.gguf /tmp/q3-throughput-new
```

Use `fpga-speed` for throughput; profiling/validation runs include instrumentation.
Compare the same model, CPU frequency, PL clock and binary build settings. To
isolate the extra userspace copy, repeat into a new directory with
`GGML_Q3_DIRECT_OUTPUT=0`. To isolate output caching, stop all clients, unload
`q3_drv` normally, and reload with `insmod q3_drv.ko cache_output=0`, then repeat.
Restore the default afterward. The board profiling snapshot records module
parameters and direct-output mode. These are hypotheses for improved throughput;
board measurements are needed to quantify the gains. No weight formats or model
arithmetic change, so this does not itself address a benchmark accuracy difference.

## Driver installation without module arguments

The autograder can install the module using only:

```bash
sudo insmod ./q3_drv.ko
```

Compiled defaults are `max_pin_mb=1024`, `copy_fallback=1`, and `cache_output=1`.
No module arguments, environment settings or modprobe configuration are required.
The 1024 MiB value is a registration budget, not a contiguous allocation or CMA
requirement. The matching FPGA and device-tree overlay must already be loaded
for the driver to bind and create `/dev/gemv_q3`. `load.py` also uses plain insmod
unless an explicit `--max-pin-mb` override is supplied. Optional module parameters
remain available for diagnostic comparisons.

### Verify the MMCM reference during loading

`load.py` reads PL0 divisors and its expected reference frequency directly from
its matching HWH. It prints PYNQ's parsed clock dictionary for diagnosis, replaces
the PL0 entry with the HWH divisors, sets the reference before programming, and
checks register-derived frequency before and after download/DTBO application.
A mismatch stops loading before driver insertion. For the 200 MHz MMCM build,
expect PL0 approximately 100 MHz (divisors 15/1), not 200 MHz. This checks the PS
reference, not MMCM lock or a measured accelerator clock. Matching file hashes
alone do not prove the runtime clock was configured correctly. No bitstream or
module rebuild is needed for this loader fix.

## Bottleneck study on the 200 MHz build

Load the known 200 MHz bit/HWH pair with the updated loader, stop other FPGA/UIO
clients, and set the required CPU frequency to 299999 kHz. Use the same binaries,
model, driver and CPU affinity for every hardware comparison. First run
`taskset -c 0 ./llama-bins/test-gemv-q3` to validate the loaded hardware. No new
C/C++ test program or driver rebuild is required if these profiling-capable
binaries are already installed.

From `hal/gemv-q3` on the board, run the short profiling package:

```bash
# In a root Bash shell; source these again if sudo cleared the XRT environment.
source /etc/profile.d/pynq_venv.sh
source /etc/profile.d/xrt_setup.sh
env Q3_ITERATIONS=10 Q3_TOKENS=8 Q3_REPEATS=2 Q3_PROMPT_TOKENS=32 \
  bash scripts/profile_bottlenecks.sh \
  ./build/q3_test ./llama-bins/llama-bench \
  /home/lab1/models/LFM2.5-350M.i1-Q3_K_S.gguf \
  /opt/llama-fpga-accelerator/hls/gemv-q3/impl/Ultra96_Design_wrapper.hwh \
  /tmp/q3-200mhz-profile-01
```

If using `llama-bins-nof`, substitute that binary path. The suite requires
`llama-bench`, not the separate course `benchmark.py` harness. If necessary build
`llama-bench` on the server using the same build directory/toolchain as the server
binary; do not compare differently configured llama builds. This suite contains
multiple model loads, CPU runs and validation, so allow time for it to finish.
`Q3_PERF=1` also enables the existing optional perf sampling/statistics collection.
It requires an installed working perf tool; collection failures are saved in logs.
No CPU clock, module parameter, kernel configuration, overlay or bitstream is
changed by the profiling scripts.

The workflow does the following:

1. Checks CPU frequency and reads the PS reference via PYNQ. Reads MMCM parameters
   from the supplied HWH and requires approximately 200 MHz calculated output.
   This assumes the HWH matches the loaded bitstream; it is not a live MMCM-output
   measurement. Records input hashes and repeats the clock check at the end.
2. Runs Q2/Q3/Q6 microbenchmarks with warmup excluded from CSVs. Small shapes expose
   fixed per-job overhead; 8193-row shapes exercise tiling. The 4608x1024 and
   1152x4096 cases have identical weight byte counts per format but different
   output sizes and activation lengths. Their differences are diagnostic, not a
   perfectly isolated measurement of one stage. Scalar validation remains enabled.
3. Runs CPU-only, Q2/Q3-only and Q2/Q3/Q6 decode comparisons, plus separate
   instrumented and validation runs using the existing board profiler.
4. Runs CPU/FPGA prompt-processing tests separately (pp32 by default), with
   microbatch 1 and one CPU thread. Both clean speed and instrumented results
   are saved. This is synthetic prompt throughput, not the course quality score.
5. Writes `summary.txt` and `bottlenecks.txt` with stage fractions, microbenchmark
   mean/median/max ioctl time per GEMV, effective payload bandwidth, slow FPGA
   matrices and matched CPU/FPGA time per matrix call.

Inspect these files first:

| File | What it answers |
|---|---|
| `bottlenecks.txt` | Which shapes/matrices and stages consume time? |
| `summary.txt` | Which graph operations and fallback reasons dominate? |
| `llama/*-speed/bench.json` | Clean decode throughput; compare CPU, Q23 and Q236 |
| `prompt-*-speed/bench.json` | Clean prompt throughput |
| `llama/fpga-profile/*.tensors.csv` | Registration, quantization, completed calls and total matrix time |
| `llama/fpga-profile/*.jobs.csv` | Input/output copies, programming, wait and ioctl wall per tile |
| `llama/before/q3-driver-parameters.txt` | Confirm cache_output and registration settings |
| `clock-*.json`, `artifacts.sha256` | Clock assumptions and artifact identity |

High wait time requires further HLS analysis: it includes compute, DDR/page-table
stalls, AXI backpressure and CPU polling overhead. It is not an AXI cycle counter.
High output-copy time suggests testing cacheable output and reducing rows/jobs;
high quantization/input-copy time suggests activation reuse across related jobs.
Low offload coverage means registration/fallback should be addressed first.
Use existing operation CSVs or optional perf to identify attention/convolution
CPU costs. Instrumented times include profiling overhead and llama warmup; only
`*-speed` results should be quoted as throughput. Stage totals are nested; never
add kernel_total or ioctl wall on top of their component times.

For HLS analysis, prefer the **exact preserved 200 MHz project** corresponding to
the deployed artifact. Collect `solution1/syn/report`, `solution1/sim/report`, the
HLS log and Dataflow Viewer profiling from its co-simulation. Inspect `sum_rows`,
`scale_blocks`, `dot_blocks`, fetch/merge and frame processing for final II,
latency and FIFO stalls. Match the Vivado post-route timing/utilization reports.
The optional `scripts/profile_hls.tcl` now defaults to 5 ns and the correct
`xczu3eg-sbva484-1-i` part; it resynthesizes current source and is therefore a
separate experiment, not automatically the hardware currently on the board.

For 200/250 MHz A/B comparisons, reload each matching bit/HWH pair between suites
and use new output directories (`Q3_EXPECT_MHZ=250` for the 250 MHz check). Repeat
in 200-250-200 order with the same binaries/model. Passing timing or a higher
clock does not imply better throughput; compare HLS II and measured wait time.
Send the entire result directory plus exact-build HLS/Vivado reports for analysis.

## Classroom submission review

See [the submission review](../llama.cpp-master/docs/backend/gemv-q3-submission.md)
for no-flag defaults, the selected 250 MHz hardware, kernel requirements and
remaining board checks. Plain native `make` now builds the module, test program
and DTBO; `make app`, `make module` and `make overlay` remain available separately.
Use prepared headers for the running kernel. Cross compilation still needs a
kernel tree/compiler (or the normal llama CMake toolchain); it needs no additional
accelerator-specific options.

Stage a new standalone llama submission from the development repository root:

```sh
python3 hal/gemv-q3/scripts/stage_submission.py ../submission-gemv-q3
```

The script defaults to `200hls-at-250mhz-v31-retry` and the profiled LFM2.5 Q3_K_S
model. It copies existing binaries, hashes them, and writes the course example's
`submission.json` structure. It never compiles or pushes. The supplied kernel
binary still needs to match the grader's running kernel. Validate the generated
JSON against the official schema before submitting.

## Local autograder rehearsal ZIP

The two scripts below test default build/runtime behavior. They do not add
`-DGGML_*`, `-DLLAMA_*`, server acceleration flags, `--server-args`, module
parameters, or runtime `GGML_*` overrides. They clear inherited feature overrides
in child processes so a previous profiling shell cannot change the test.

Copy `build_autograder_zip.py` anywhere on the course build server (including
inside the submission folder). It takes an existing standalone submission;
no development repository, Git checkout or `stage_submission.py` is required:

```sh
python3 build_autograder_zip.py \
  /misc/scratch/kl38888/submission-gemv-q3 \
  /home/projects/gerstl/ece382m/ultra96_toolchain.cmake \
  /misc/scratch/kl38888/q3-rehearsal-01.zip
```

This requires Python 3 and CMake >= 3.18 (`/usr/bin/cmake` by default;
`--cmake` selects another executable). It creates a fresh source snapshot and
out-of-tree build in `/tmp`, configures with only the normal toolchain argument,
and builds `llama-cli` and `llama-server`. It checks the CMake cache for the
expected defaults and the binaries for ARM64 ELF. `--jobs` controls build
parallelism, default 8. Temporary build/source trees are removed after the run;
configure/build logs remain beside the ZIP in `q3-rehearsal-01.logs/`.
Use a new ZIP/log name outside the submission folder for each build.
The original submission is unchanged. Old build directories, caches and root
`bin/` are excluded; CLI/server are freshly built. Artifacts listed in
`submission.json` are preserved even if they live under `build/`.

The ZIP contains the standalone llama source, `bin/llama-cli`, `bin/llama-server`,
the bitstream/HWH/module/DTBO listed in the input `submission.json`, source
files present in that submission, build logs, and a package checksum inventory.
All four artifact hashes are checked against `submission.json` before building.
The onboard test helper is copied if found beside the build script or inside
the submission; otherwise use the separately supplied onboard script. The
submission must contain `accelerator/hal/gemv-q3/load.py` for that deployment
script to work (the staged submission already includes it).
This script does not rebuild HLS,
Vivado, the kernel module or DTBO. The model and course benchmark suite remain
separate board inputs; the model hash must match `submission.json`.

Copy the ZIP and `hal/gemv-q3/scripts/test_autograder_onboard.py` to the board.
On a clean original PYNQ boot, with no old accelerator module/overlay loaded,
one CPU online, and its frequency already set to 299999 kHz:

```sh
sudo /usr/local/share/pynq-venv/bin/python3 ./test_autograder_onboard.py \
  /home/xilinx/q3-rehearsal-01.zip \
  /home/lab1/models/LFM2.5-350M.i1-Q3_K_S.gguf \
  /home/lab1/llama-bench/benchmark.py \
  /opt/q3-rehearsal-01
```

Use the real uploaded ZIP/script locations. The destination must not exist.
The PYNQ virtual environment must also have the benchmark's Python dependencies;
the existing benchmark directory must contain its data files.

The board script checks paths/checksums/model/CPU settings before deployment,
sources the installed PYNQ/XRT setup for the loader subprocess, programs the
bit/HWH, applies the DTBO, and installs the driver with plain `insmod <path>`.
It verifies the loaded module defaults. It uses the existing `load.py` deployment
path; the private autograder's implementation of FPGA loading is not available
here, so this is a rehearsal of the documented contract, not an identical copy
of that infrastructure. CPU/boot settings are not changed automatically.

The actual benchmark invocation is exactly:

```sh
python3 /home/lab1/llama-bench/benchmark.py \
  --llama-server /opt/q3-rehearsal-01/bin/llama-server \
  --model /home/lab1/models/LFM2.5-350M.i1-Q3_K_S.gguf
```

The unmodified harness supplies its own normal server arguments. Its default
thread count comes from `os.cpu_count()`, which is why a board with extra online
CPUs is rejected instead of masking the problem with `--threads` or `taskset`.
The CLI is packaged for manual use; the suite tests the actual server binary.

Results are in `/opt/q3-rehearsal-01/test-results/`: `benchmark.log`, preserved
`llama-server-*.log`, loader output, driver defaults, CPU snapshots, elapsed time
and dmesg. Temporary server logs are preserved without modifying benchmark.py.
No validation/profile variables are enabled. Check the scores and server logs
for nonzero registrations/completions, `validate=off`, `profile=off`, and
`stopped=0`; a zero harness exit status alone does not establish correctness.

The benchmark is interrupted after 1800 seconds. Ctrl-C also stops the harness;
cleanup targets only the server executable from this new extraction directory.
The module and overlay remain loaded for inspection. Do not rerun deployment
over an active accelerator; return to a clean boot for the next deployment.
After source changes, update the submission folder and create a new ZIP.
The script builds exactly the supplied submission snapshot; changes only in
the development repository will not be included automatically.
