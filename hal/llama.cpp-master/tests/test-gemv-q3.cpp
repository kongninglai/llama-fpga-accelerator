#include "ggml.h"
#include "ggml-cpu-gemv-q3.h"
#include "ggml-alloc.h"
#include "ggml-backend.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static void require(bool ok, const char * message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static void compute(ggml_cgraph * g) {
    auto plan = ggml_graph_plan(g, 1, nullptr);
    std::vector<uint8_t> work(plan.work_size);
    plan.work_data = work.data();
    require(ggml_graph_compute(g, &plan) == GGML_STATUS_SUCCESS, "graph compute");
}
static void check(ggml_type type, int rows, int cols, int batch) {
    auto * wc = ggml_init({1024 * 1024, nullptr, true});
    auto * ctx = ggml_init({1024 * 1024, nullptr, true});
    require(wc && ctx, "contexts");
    auto * w = ggml_new_tensor_2d(wc, type, cols, rows);
    ggml_set_name(w, "test.weight");
    auto * x = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, cols, batch);
    auto * out = ggml_mul_mat(ctx, w, x);
    auto * g = ggml_new_graph(ctx);
    ggml_build_forward_expand(g, out);
    auto wb = ggml_backend_alloc_ctx_tensors_from_buft(wc, ggml_backend_cpu_buffer_type());
    auto ab = ggml_backend_alloc_ctx_tensors_from_buft(ctx, ggml_backend_cpu_buffer_type());
    require(wb && ab, "buffers");
    std::vector<float> values(size_t(rows) * cols);
    for (size_t i = 0; i < values.size(); ++i) values[i] = std::sin(float(i % 1009) * 0.17f);
    require(ggml_quantize_chunk(type, values.data(), w->data, 0, rows, cols, nullptr) == ggml_nbytes(w), "quantization size");
    std::vector<float> inputs[2], expected[2];
    for (int repetition = 0; repetition < 2; ++repetition) {
        inputs[repetition].resize(size_t(cols) * batch);
        expected[repetition].resize(size_t(rows) * batch);
        for (int i = 0; i < cols * batch; ++i) inputs[repetition][i] = std::cos(float(i + repetition * 17) * 0.03f);
        std::memcpy(x->data, inputs[repetition].data(), ggml_nbytes(x));
        compute(g);
        std::memcpy(expected[repetition].data(), out->data, ggml_nbytes(out));
    }
    ggml_cpu_q3_prepare(wc, &w, 1);
    for (int repetition = 0; repetition < 2; ++repetition) {
        // Change the activation while retaining exactly the same weight mapping.
        std::memcpy(x->data, inputs[repetition].data(), ggml_nbytes(x));
        uint64_t before = ggml_cpu_q3_completed_calls();
        compute(g);
        uint64_t after = ggml_cpu_q3_completed_calls();
        require(batch == 1 ? after == before + 1 : after == before, "expected FPGA dispatch or batch fallback");
        double max_error = 0;
        for (size_t i = 0; i < expected[repetition].size(); ++i) {
            double actual = static_cast<float *>(out->data)[i];
            double error = std::fabs(actual - expected[repetition][i]);
            max_error = std::fmax(max_error, error);
            require(std::isfinite(actual) && error <= 0.01 + 0.002 * std::fabs(expected[repetition][i]), "CPU/FPGA numerical comparison");
        }
        // A second call exercises mapping reuse, not just first-call validation.
        compute(g);
        require(ggml_cpu_q3_completed_calls() == after + (batch == 1), "mapping reuse");
        std::fprintf(stderr, "PASS %s rows=%d cols=%d batch=%d repetition=%d max_error=%g\n",
            ggml_type_name(type), rows, cols, batch, repetition, max_error);
    }
    ggml_cpu_q3_release(wc);
    ggml_backend_buffer_free(ab); ggml_backend_buffer_free(wb);
    ggml_free(ctx); ggml_free(wc);
}
int main() {
    unsetenv("GGML_GEMV_Q3"); // Exercise default-on dispatch.
    setenv("GGML_Q3_DIRECT_OUTPUT", "1", 1);
    setenv("GGML_Q3_Q6", "1", 1);
    ggml_cpu_init();
    for (const char * validation : {"all", "0"}) {
        setenv("GGML_Q3_VALIDATE", validation, 1);
        std::fprintf(stderr, "Testing validation=%s\n", validation);
        for (auto type : {GGML_TYPE_Q2_K, GGML_TYPE_Q3_K, GGML_TYPE_Q6_K}) {
            check(type, 129, 1024, 1);
            check(type, 8193, 256, 1);
            check(type, 9, 16384, 1);
            check(type, 33, 256, 2);
        }
    }
    return 0;
}
