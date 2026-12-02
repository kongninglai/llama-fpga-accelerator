#!/usr/bin/env python3
"""Add opt-in timing by weight type and batch width to a pt5 scratch checkout."""
import argparse
from pathlib import Path

HELPER = r'''#if defined(GGML_USE_ULTRA96_Q2K)
static struct {
    atomic_uint_least64_t calls, microseconds;
} gemv_profile_matmul[2][GGML_TYPE_COUNT];
static atomic_bool gemv_profile_report_registered;

static void gemv_profile_report(void) {
    for (int phase = 0; phase < 2; ++phase) {
        for (int type = 0; type < GGML_TYPE_COUNT; ++type) {
            uint64_t calls = atomic_load_explicit(&gemv_profile_matmul[phase][type].calls, memory_order_relaxed);
            uint64_t time = atomic_load_explicit(&gemv_profile_matmul[phase][type].microseconds, memory_order_relaxed);
            if (calls != 0) {
                fprintf(stderr, "gemv_matmul phase=%s type=%s calls=%" PRIu64 " us=%" PRIu64 "\n",
                        phase ? "multi-vector" : "single-vector", ggml_type_name((enum ggml_type) type), calls, time);
            }
        }
    }
}
#endif

'''

CALL = r'''#if defined(GGML_USE_ULTRA96_Q2K)
                const char * profile = getenv("GEMV_Q2K_OP_TIMING");
                if (params->nth == 1 && profile && profile[0] == '1') {
                    if (!atomic_exchange_explicit(&gemv_profile_report_registered, true, memory_order_relaxed)) {
                        atexit(gemv_profile_report);
                    }
                    const int phase = tensor->src[1]->ne[1] > 1;
                    const enum ggml_type type = tensor->src[0]->type;
                    const int64_t start = ggml_time_us();
                    ggml_compute_forward_mul_mat(params, tensor);
                    const uint64_t elapsed = (uint64_t) (ggml_time_us() - start);
                    atomic_fetch_add_explicit(&gemv_profile_matmul[phase][type].calls, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&gemv_profile_matmul[phase][type].microseconds, elapsed, memory_order_relaxed);
                    break;
                }
#endif
                ggml_compute_forward_mul_mat(params, tensor);
'''

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scratch_checkout", type=Path)
    args = parser.parse_args()
    path = args.scratch_checkout / "ggml/src/ggml-cpu/ggml-cpu.c"
    content = path.read_text(encoding="utf-8")
    if "gemv_profile_matmul" in content:
        print("Matmul instrumentation is already present.")
        return
    anchor = "void ggml_compute_forward_mul_mat(\n"
    call = "                ggml_compute_forward_mul_mat(params, tensor);\n"
    if "GGML_USE_ULTRA96_Q2K" not in content or content.count(anchor) != 1 or content.count(call) != 1:
        raise SystemExit("Expected a pt5-patched scratch checkout with one matmul dispatch.")
    updated = content.replace(anchor, HELPER + anchor, 1).replace(call, CALL, 1)
    path.write_text(updated, encoding="utf-8")
    print("Set GEMV_Q2K_OP_TIMING=1 to print matmul buckets when the server exits.")

if __name__ == "__main__":
    main()
