#!/usr/bin/env python3
"""Patch llama.cpp commit 6a1a922d2 for Q2_K and opt-in Q3_K Ultra96 offload."""
from pathlib import Path
import argparse
import shutil
import tempfile
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("checkout", type=Path)
mode = parser.add_mutually_exclusive_group()
mode.add_argument("--upgrade-q3", action="store_true")
mode.add_argument("--refresh-hal", action="store_true",
                  help="Replace the HAL and UAPI while preserving installed ggml hooks.")
args = parser.parse_args()
root=args.checkout.resolve(); cpu=root/'ggml/src/ggml-cpu'; src=cpu/'ggml-cpu.c'; cmake=cpu/'CMakeLists.txt'
if not src.exists() or not cmake.exists():raise SystemExit("expected ggml/src/ggml-cpu checkout")
t=src.read_text()
cm=cmake.read_text()
here=Path(__file__).parent
hal_files = ('gemv_q2k_hal.c', 'gemv_q2k_hal.h', 'gemv_q3k_repack.h')
sources = [*(here/'hal'/name for name in hal_files), here/'driver/gemv_q2k_uapi.h']
for p in sources:
    if not p.is_file():raise SystemExit(f"missing package file {p}; no changes made")


def refresh_hal():
    for source in sources:
        target = cpu / source.name
        data = source.read_bytes()
        if target.is_file() and target.read_bytes() == data:
            continue
        # A compiler must never see a partially written header.
        with tempfile.TemporaryDirectory(prefix=".ultra96-hal-", dir=cpu) as temp:
            replacement = Path(temp) / source.name
            replacement.write_bytes(data)
            replacement.replace(target)


if args.refresh_hal:
    if ('gemv_q3k_u96_run' not in t or '#include "gemv_q2k_hal.h"' not in t
            or 'gemv_q2k_hal.c' not in cm):
        raise SystemExit("--refresh-hal requires an installed Q3 hook and its CMake wiring")
    refresh_hal()
    print("Refreshed the Ultra96 Q2_K/Q3_K HAL and UAPI.")
    raise SystemExit(0)

installed = 'gemv_q2k_u96_run' in t
if installed and not args.upgrade_q3:
    raise SystemExit("Ultra96 patch already installed. Use --refresh-hal for Q3, or --upgrade-q3 for a Q2-only hook.")
anchor='    // IQ panel gemm (see iqp.h) - must come after the barrier above, it consumes the q8_K rows\n'
at=t.find(anchor)
if at<0 or 'void ggml_compute_forward_mul_mat(' not in t:raise SystemExit("unrecognised ggml-cpu.c; no changes made")
marker='        ggml-cpu/ggml-cpu.c\n'
if marker not in cm:raise SystemExit("unrecognised CPU CMake source list; no changes made")
hook='''#if defined(GGML_USE_ULTRA96_Q2K)
    if (nth == 1 && !params->use_ref &&
        src0->buffer && ggml_backend_buffer_get_usage(src0->buffer) == GGML_BACKEND_BUFFER_USAGE_WEIGHTS &&
        (src0->type == GGML_TYPE_Q2_K || src0->type == GGML_TYPE_Q3_K) &&
        src1->type == GGML_TYPE_F32 && vec_dot_type == GGML_TYPE_Q8_K &&
        ne11 == 1 && ne12 == 1 && ne13 == 1 && ne02 == 1 && ne03 == 1 &&
        ne00 > 0 && ne00 % 256 == 0 && ne00 / 256 <= 64 && ne01 > 0 && ne01 <= UINT32_MAX &&
        nb01 == (size_t) (ne00 / 256) * nb00 &&
        nb10 == sizeof(float) && nb0 == sizeof(float)) {
        const uint32_t blocks = (uint32_t) (ne00 / 256);
        const uint32_t rows = (uint32_t) ne01;
        if (src0->type == GGML_TYPE_Q2_K && nb00 == 84 &&
            gemv_q2k_u96_run(src0->data, params->wdata, (float *) dst->data, blocks, rows)) {
            return;
        }
        if (src0->type == GGML_TYPE_Q3_K && nb00 == 110 &&
            gemv_q3k_u96_run(src0->data, params->wdata, (float *) dst->data, blocks, rows)) {
            return;
        }
    }
    // If a job failed after writing earlier rows, the CPU path rewrites all rows.
#endif

'''
cm_anchor='    target_compile_features(${GGML_CPU_NAME} PRIVATE c_std_11 cxx_std_17)'
if cm.count(cm_anchor) != 1:
    raise SystemExit('unrecognised CPU target; no changes made')
cm_hook='''    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND GGML_SYSTEM_ARCH STREQUAL "ARM")
        list(APPEND GGML_CPU_SOURCES ggml-cpu/gemv_q2k_hal.c)
        target_compile_definitions(${GGML_CPU_NAME} PRIVATE GGML_USE_ULTRA96_Q2K)
    endif()

'''
if installed:
    start = t.rfind('#if defined(GGML_USE_ULTRA96_Q2K)\n', 0, at)
    if start < 0 or "gemv_q2k_u96_run" not in t[start:at] or "gemv_q2k_hal.c" not in cm:
        raise SystemExit("unrecognised existing Ultra96 patch; no changes made")
    src.write_text(t[:start] + hook + t[at:])
else:
    shutil.copy2(src,src.with_suffix('.c.pre-ultra96-q2k'))
    shutil.copy2(cmake,cmake.with_suffix('.txt.pre-ultra96-q2k'))
    inc='#if defined(GGML_USE_ULTRA96_Q2K)\n#include "gemv_q2k_hal.h"\n#endif\n'
    t=t[:at]+hook+t[at:]
    src.write_text(t.replace('#include "ggml-backend.h"\n', '#include "ggml-backend.h"\n'+inc, 1))
    cmake.write_text(cm.replace(cm_anchor, cm_hook+cm_anchor, 1))
refresh_hal()
print('Installed Ultra96 patch. Native Q3_K is automatic on compatible hardware.')
