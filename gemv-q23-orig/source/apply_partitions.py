#!/usr/bin/env python3
"""Add runtime partition selection and graph op timing to the Classroom fast-start tree."""
import argparse
from pathlib import Path


def insert_once(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise SystemExit(f"Expected one copy of llama.cpp anchor {anchor!r}. No changes made.")
    return source.replace(anchor, replacement, 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path)
    args = parser.parse_args()
    path = args.checkout / "ggml/src/ggml-cpu/ggml-cpu.c"
    source = path.read_text()
    if "static bool ultra96_prefill_enabled" in source:
        return
    source = insert_once(
        source, "static void gemv_profile_report(void) {",
        """static struct {
    atomic_uint_fast64_t count;
    atomic_uint_fast64_t us;
} ultra96_graph_profile[GGML_OP_COUNT];

static bool ultra96_prefill_enabled(int64_t columns, enum ggml_type type) {
    if (columns == 1) {
        return true;
    }
    const char * mode = getenv("GEMV_Q2K_PREFILL");
    if (!mode || strcmp(mode, "all") == 0) {
        return true;
    }
    return (type == GGML_TYPE_Q2_K && strcmp(mode, "q2") == 0) ||
           (type == GGML_TYPE_Q3_K && strcmp(mode, "q3") == 0);
}

static void gemv_profile_report(void) {
    for (int op = 0; op < GGML_OP_COUNT; ++op) {
        const uint64_t calls = atomic_load_explicit(&ultra96_graph_profile[op].count, memory_order_relaxed);
        const uint64_t elapsed = atomic_load_explicit(&ultra96_graph_profile[op].us, memory_order_relaxed);
        if (calls) {
            fprintf(stderr, "ultra96_graph op=%s calls=%llu us=%llu\\n", ggml_op_name(op),
                    (unsigned long long) calls, (unsigned long long) elapsed);
        }
    }""",
    )
    source = insert_once(
        source, "        gemv_q2k_u96_available()) {",
        "        ultra96_prefill_enabled(ne11, src0->type) && gemv_q2k_u96_available()) {",
    )
    source = insert_once(
        source, "            ggml_compute_forward(&params, node);",
        """#if defined(GGML_USE_ULTRA96_Q2K)
            const char * graph_profile = params.nth == 1 ? getenv("GEMV_Q2K_GRAPH_TIMING") : NULL;
            if (graph_profile && graph_profile[0] == '1') {
                if (!atomic_exchange_explicit(&gemv_profile_report_registered, true, memory_order_relaxed)) {
                    atexit(gemv_profile_report);
                }
                const int64_t start = ggml_time_us();
                ggml_compute_forward(&params, node);
                const uint64_t elapsed = (uint64_t) (ggml_time_us() - start);
                atomic_fetch_add_explicit(&ultra96_graph_profile[node->op].count, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&ultra96_graph_profile[node->op].us, elapsed, memory_order_relaxed);
            } else
#endif
            {
                ggml_compute_forward(&params, node);
            }""",
    )
    path.write_text(source)


if __name__ == "__main__":
    main()

