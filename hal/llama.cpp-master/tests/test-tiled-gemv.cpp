#include "ggml.h"
#include "ggml-alloc.h"
#include "ggml-backend.h"
#include "ggml-cpu.h"
#include "ggml-cpu-tiled-gemv.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static std::vector<float> result(ggml_tensor * t) {
    std::vector<float> values(ggml_nelements(t));
    ggml_backend_tensor_get(t, values.data(), 0, values.size() * sizeof(float));
    return values;
}

static void check(ggml_tensor * t, const std::vector<float> & expected) {
    auto values = result(t);
    GGML_ASSERT(values.size() == expected.size());
    for (size_t i = 0; i < values.size(); ++i) {
        GGML_ASSERT(std::isfinite(values[i]));
        GGML_ASSERT(std::fabs(values[i] - expected[i]) < 0.01f + 0.002f * std::fabs(expected[i]));
    }
}

int main() {
    setenv("GGML_TILED_GEMV", "1", 1);
    setenv("GGML_TILED_GEMV_MOCK", "1", 1);
    setenv("GGML_TILED_GEMV_CALIBRATE", "0", 1);
    setenv("GGML_TILED_GEMV_VALIDATE", "1", 1);
    setenv("GGML_TILED_GEMV_CACHE_MIB", "1", 1);
    unsetenv("GGML_TILED_GEMV_FILTER");

    ggml_context * ctx = ggml_init({4 * 1024 * 1024, nullptr, true});
    GGML_ASSERT(ctx);
    auto * w = ggml_new_tensor_2d(ctx, GGML_TYPE_Q8_0, 96, 17);
    auto * big = ggml_new_tensor_2d(ctx, GGML_TYPE_Q8_0, 96, 12000);
    auto * x = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, 96, 1);
    auto * xb = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, 96, 2);
    auto * y = ggml_mul_mat(ctx, w, x);
    auto * yb = ggml_mul_mat(ctx, w, xb);
    auto * yn = ggml_mul_mat(ctx, big, x);
    ggml_set_name(w, "test.weight");
    ggml_set_name(big, "too_large.weight");
    auto * graph = ggml_new_graph(ctx);
    ggml_build_forward_expand(graph, y);
    ggml_build_forward_expand(graph, yb);
    ggml_build_forward_expand(graph, yn);
    auto backend = ggml_backend_cpu_init();
    GGML_ASSERT(backend);
    ggml_backend_cpu_set_n_threads(backend, 1);
    auto buffer = ggml_backend_alloc_ctx_tensors(ctx, backend);
    GGML_ASSERT(buffer);

    const auto * q8 = ggml_get_type_traits_cpu(GGML_TYPE_Q8_0);
    std::vector<float> row(96);
    std::vector<unsigned char> packed(ggml_row_size(GGML_TYPE_Q8_0, 96));
    for (auto * tensor : {w, big}) {
        for (int64_t r = 0; r < tensor->ne[1]; ++r) {
            for (int i = 0; i < 96; ++i) {
                row[i] = std::sin(float(i + r) * 0.13f);
            }
            q8->from_float(row.data(), packed.data(), 96);
            ggml_backend_tensor_set(tensor, packed.data(), size_t(r) * packed.size(), packed.size());
        }
    }
    std::vector<float> activation(192);
    for (size_t i = 0; i < activation.size(); ++i) {
        activation[i] = std::cos(float(i) * 0.17f);
    }
    ggml_backend_tensor_set(x, activation.data(), 0, 96 * sizeof(float));
    ggml_backend_tensor_set(xb, activation.data(), 0, 192 * sizeof(float));
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    auto expected = result(y);
    auto expected_batch = result(yb);
    auto expected_large = result(yn);

    // Exercise the CPU_Mapped buffer type used by mmap model loading.
    auto mapped = ggml_backend_cpu_buffer_from_ptr(ggml_backend_buffer_get_base(buffer), ggml_backend_buffer_get_size(buffer));
    w->buffer = mapped;
    ggml_tensor * weights[] = {w, big};
    ggml_cpu_tiled_gemv_prepare(ctx, weights, 2);
    auto stats = ggml_cpu_tiled_gemv_get_stats();
    GGML_ASSERT(stats.matrices == 1);
    for (int i = 0; i < 3; ++i) {
        GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
        check(y, expected);
        check(yb, expected_batch);
        check(yn, expected_large);
    }
    stats = ggml_cpu_tiled_gemv_get_stats();
    GGML_ASSERT(stats.hits == 3 && stats.fallbacks == 6 && stats.errors == 0);
    GGML_ASSERT(stats.bytes == ((ggml_nbytes(w) + 63) & ~size_t(63)));

    // New activations must reuse weights without reusing old results.
    for (float & value : activation) {
        value *= -0.5f;
    }
    ggml_backend_tensor_set(x, activation.data(), 0, 96 * sizeof(float));
    ggml_backend_cpu_set_use_ref(backend, true);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    auto next_expected = result(y);
    ggml_backend_cpu_set_use_ref(backend, false);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    check(y, next_expected);
    GGML_ASSERT(ggml_cpu_tiled_gemv_get_stats().hits == 4);

    // A second model cannot steal or release the first model's arena.
    ggml_cpu_tiled_gemv_prepare(backend, weights, 2);
    ggml_cpu_tiled_gemv_release(backend);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    GGML_ASSERT(ggml_cpu_tiled_gemv_get_stats().hits == 5);
    ggml_cpu_tiled_gemv_release(ctx);

    // Reuse the same tensor address with changed weights after release.
    ggml_backend_tensor_memset(w, 0, 0, ggml_nbytes(w));
    ggml_cpu_tiled_gemv_prepare(ctx, weights, 2);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    check(y, std::vector<float>(17, 0));
    GGML_ASSERT(ggml_cpu_tiled_gemv_get_stats().hits == 1);
    ggml_cpu_tiled_gemv_release(ctx);

    setenv("GGML_TILED_GEMV_CACHE_MIB", "0", 1);
    ggml_cpu_tiled_gemv_prepare(ctx, weights, 2);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    check(y, std::vector<float>(17, 0));
    ggml_cpu_tiled_gemv_release(ctx);

    // An unavailable device must leave normal CPU execution usable.
    setenv("GGML_TILED_GEMV_CACHE_MIB", "1", 1);
    setenv("GGML_TILED_GEMV_MOCK", "0", 1);
    setenv("GGML_TILED_GEMV_DEVICE", "/dev/tiled_gemv_nonexistent_test_device", 1);
    ggml_cpu_tiled_gemv_prepare(ctx, weights, 2);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    check(y, std::vector<float>(17, 0));
    ggml_cpu_tiled_gemv_release(ctx);

    // Deliberately violate immutability to exercise validation and disablement.
    setenv("GGML_TILED_GEMV_MOCK", "1", 1);
    ggml_cpu_tiled_gemv_prepare(ctx, weights, 2);
    q8->from_float(activation.data(), packed.data(), 96);
    for (int r = 0; r < 17; ++r) {
        ggml_backend_tensor_set(w, packed.data(), size_t(r) * packed.size(), packed.size());
    }
    ggml_backend_cpu_set_use_ref(backend, true);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    auto changed = result(y);
    ggml_backend_cpu_set_use_ref(backend, false);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    check(y, changed);
    stats = ggml_cpu_tiled_gemv_get_stats();
    GGML_ASSERT(stats.errors == 1 && stats.hits == 0);
    GGML_ASSERT(ggml_backend_graph_compute(backend, graph) == GGML_STATUS_SUCCESS);
    check(y, changed);
    GGML_ASSERT(ggml_cpu_tiled_gemv_get_stats().errors == 1);
    ggml_cpu_tiled_gemv_release(ctx);

    w->buffer = buffer;
    ggml_backend_buffer_free(mapped);
    ggml_backend_buffer_free(buffer);
    ggml_backend_free(backend);
    ggml_free(ctx);
    std::puts("resident tiled GEMV: PASS (mock, not hardware)");
    return 0;
}
