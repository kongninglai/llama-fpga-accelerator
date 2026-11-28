#include "tiled-gemv.h"
#include "ggml-cpu-tiled-gemv.h"
#include "ggml-cpu.h"
#include "ggml-cpu-impl.h"
#include "ggml-impl.h"
#include "ops.h"

extern "C" {
#include "tg_backend.h"
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {
struct resident_matrix {
    tg_plan plan;
    const void * data;
    bool checked = false;
    bool enabled = true;
};

struct resident_state {
    std::mutex mutex;
    const void * owner = nullptr;
    tg_io io = {};
    tg_runtime runtime = {};
    ggml_cpu_tiled_gemv_stats stats = {};
    std::unordered_map<const ggml_tensor *, resident_matrix> matrices;
    std::vector<unsigned char> activation;
    std::vector<float> output;
    std::vector<float> reference;
    std::atomic<bool> active{false};
    bool poisoned = false;
    bool calibrate = true;
    bool validate = false;
    bool mock = false;
};

resident_state & state() {
    static resident_state s;
    return s;
}

thread_local bool cpu_reference = false;

bool env_enabled(const char * name) {
    const char * value = std::getenv(name);
    return value && std::strcmp(value, "1") == 0;
}

size_t cache_limit(size_t available) {
    const char * value = std::getenv("GGML_TILED_GEMV_CACHE_MIB");
    if (!value) {
        return available;
    }
    char * end = nullptr;
    unsigned long mib = std::strtoul(value, &end, 10);
    if (!*value || *end || *value == '-' || mib > 1024) {
        GGML_LOG_ERROR("Tiled GEMV: invalid GGML_TILED_GEMV_CACHE_MIB; disabled\n");
        return 0;
    }
    return std::min(available, size_t(mib) * 1024 * 1024);
}

bool weight_supported(const ggml_tensor * w) {
    // Extra CPU buffer types may store repacked bytes despite the tensor type.
    return w && w->data && w->buffer && ggml_backend_buffer_is_host(w->buffer) &&
        (ggml_backend_buffer_get_type(w->buffer) == ggml_backend_cpu_buffer_type() ||
         std::strcmp(ggml_backend_buffer_name(w->buffer), "CPU_Mapped") == 0) &&
        w->type == GGML_TYPE_Q8_0 && w->ne[0] > 0 && w->ne[0] % 32 == 0 &&
        w->ne[0] / 32 <= TG_MAX_BLOCKS && w->ne[1] > 0 && w->ne[1] <= TG_MAX_ROWS &&
        w->ne[2] == 1 && w->ne[3] == 1 && ggml_is_contiguous(w) &&
        ggml_type_size(GGML_TYPE_Q8_0) == TG_BLOCK_BYTES;
}

void cpu_compute(const ggml_compute_params * params, ggml_tensor * dst) {
    cpu_reference = true;
    ggml_compute_forward_mul_mat(params, dst);
    cpu_reference = false;
}

int fpga_compute(resident_state & s, resident_matrix & matrix, ggml_tensor * dst) {
    const ggml_tensor * x = dst->src[1];
    const void * activation = x->data;
    if (x->type == GGML_TYPE_F32) {
        ggml_get_type_traits_cpu(GGML_TYPE_Q8_0)->from_float(
            static_cast<const float *>(x->data), s.activation.data(), x->ne[0]);
        activation = s.activation.data();
    }
    return tg_execute(&s.runtime, &matrix.plan, activation, s.output.data(), 0);
}

bool matches_cpu(const resident_state & s, const ggml_tensor * dst) {
    const float * expected = s.reference.data();
    for (int64_t i = 0; i < dst->ne[0]; ++i) {
        if (!std::isfinite(s.output[i]) || !std::isfinite(expected[i]) ||
            std::fabs(s.output[i] - expected[i]) > 0.01f + 0.002f * std::fabs(expected[i])) {
            return false;
        }
    }
    return true;
}
} // namespace

static void prepare_model(const void * owner, ggml_tensor * const * tensors, size_t count) {
    if (!owner || !env_enabled("GGML_TILED_GEMV")) {
        return;
    }
    auto & s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.owner || s.poisoned) {
        GGML_LOG_WARN("Tiled GEMV: device already owned or failed; this model uses CPU\n");
        return;
    }
    s.mock = env_enabled("GGML_TILED_GEMV_MOCK");
    const char * device = std::getenv("GGML_TILED_GEMV_DEVICE");
    int rc = tg_backend_open(&s.io, device ? device : TG_DEVICE, s.mock, 80 * 1024 * 1024);
    if (rc) {
        GGML_LOG_WARN("Tiled GEMV: open failed (%d); CPU fallback\n", rc);
        return;
    }
    // The shared runtime requires two staging slots; reserve only 128 bytes.
    size_t available = s.io.info.arena_bytes >= 128 ? (size_t(s.io.info.arena_bytes) - 128) & ~size_t(63) : 0;
    size_t cache = cache_limit(available);
    if (!cache || tg_runtime_init(&s.runtime, &s.io, cache, 64)) {
        tg_backend_close(&s.io);
        return;
    }
    s.owner = owner;
    s.stats = {};
    s.calibrate = !s.mock;
    const char * calibrate = std::getenv("GGML_TILED_GEMV_CALIBRATE");
    if (calibrate) {
        s.calibrate = std::strcmp(calibrate, "0") != 0;
    }
    s.validate = env_enabled("GGML_TILED_GEMV_VALIDATE");
    s.activation.resize(TG_MAX_BLOCKS * TG_BLOCK_BYTES);
    s.output.resize(TG_MAX_ROWS);
    s.reference.resize(TG_MAX_ROWS);
    const char * filter = std::getenv("GGML_TILED_GEMV_FILTER");
    std::vector<ggml_tensor *> candidates;
    for (size_t i = 0; i < count; ++i) {
        ggml_tensor * w = tensors[i];
        if (weight_supported(w) && (!filter || std::strstr(w->name, filter))) {
            candidates.push_back(w);
        }
    }
    // Small matrices admit more complete operations. This is not a speed ranking.
    std::stable_sort(candidates.begin(), candidates.end(), [](const ggml_tensor * a, const ggml_tensor * b) {
        return ggml_nbytes(a) < ggml_nbytes(b);
    });
    for (auto * w : candidates) {
        if (s.matrices.count(w)) {
            continue;
        }
        size_t bytes = (ggml_nbytes(w) + 63) & ~size_t(63);
        if (bytes > cache - s.runtime.used) {
            continue;
        }
        resident_matrix matrix = {};
        matrix.data = w->data;
        rc = tg_plan_prepare(&s.runtime, &matrix.plan, w->data, w->ne[0] / 32, w->ne[1]);
        if (rc || matrix.plan.resident_rows != matrix.plan.rows) {
            continue;
        }
        s.matrices.emplace(w, matrix);
        GGML_LOG_INFO("Tiled GEMV: resident %s [%lld x %lld]\n", w->name,
            (long long) w->ne[1], (long long) w->ne[0]);
    }
    s.stats.matrices = s.matrices.size();
    s.stats.bytes = s.runtime.used;
    s.active = true;
    GGML_LOG_INFO("Tiled GEMV: %s%llu matrices, %.2f/%.2f MiB, calibration=%d validation=%d; no weight streaming\n",
        s.mock ? "MOCK (not hardware), " : "", (unsigned long long) s.stats.matrices,
        s.stats.bytes / 1048576.0, cache / 1048576.0, s.calibrate, s.validate);
}

void ggml_cpu_tiled_gemv_prepare(const void * owner, ggml_tensor * const * tensors, size_t count) {
    try {
        prepare_model(owner, tensors, count);
    } catch (const std::exception & error) {
        GGML_LOG_WARN("Tiled GEMV: preparation failed (%s); CPU fallback\n", error.what());
        ggml_cpu_tiled_gemv_release(owner);
    }
}

bool ggml_cpu_tiled_gemv_compute(const ggml_compute_params * params, ggml_tensor * dst) {
    if (cpu_reference || params->use_ref || params->nth != 1 || params->ith != 0) {
        return false;
    }
    auto & s = state();
    if (!s.active) {
        return false;
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.owner) {
        return false;
    }
    auto found = s.matrices.find(dst->src[0]);
    const ggml_tensor * x = dst->src[1];
    if (s.poisoned || found == s.matrices.end() || !found->second.enabled ||
        !weight_supported(dst->src[0]) || dst->src[0]->data != found->second.data ||
        dst->src[0]->ne[0] != int64_t(found->second.plan.nb) * 32 ||
        dst->src[0]->ne[1] != found->second.plan.rows ||
        !x || !x->data || (x->type != GGML_TYPE_F32 && x->type != GGML_TYPE_Q8_0) ||
        x->ne[0] != dst->src[0]->ne[0] || x->ne[1] != 1 || x->ne[2] != 1 || x->ne[3] != 1 ||
        !ggml_is_contiguous(x) || dst->type != GGML_TYPE_F32 || !dst->data ||
        dst->ne[0] != dst->src[0]->ne[1] || dst->ne[1] != 1 || dst->ne[2] != 1 || dst->ne[3] != 1 ||
        !ggml_is_contiguous(dst)) {
        s.stats.fallbacks++;
        return false;
    }
    auto & matrix = found->second;
    bool check = !matrix.checked || s.validate;
    double cpu_time = 0, fpga_time = 0;
    int repeats = !matrix.checked && s.calibrate ? 3 : 1;
    if (check) {
        for (int i = 0; i < repeats; ++i) {
            double start = tg_seconds();
            cpu_compute(params, dst);
            cpu_time += tg_seconds() - start;
        }
        std::memcpy(s.reference.data(), dst->data, matrix.plan.rows * sizeof(float));
    }
    for (int i = 0; i < repeats; ++i) {
        double start = tg_seconds();
        int rc = fpga_compute(s, matrix, dst);
        // Include the final host output copy in the speed decision.
        if (!rc) {
            std::memcpy(dst->data, s.output.data(), matrix.plan.rows * sizeof(float));
        }
        fpga_time += tg_seconds() - start;
        if (rc) {
            s.poisoned = true;
            s.stats.errors++;
            s.stats.fallbacks++;
            GGML_LOG_ERROR("Tiled GEMV: execution failed (%d); DMA buffers frozen, CPU fallback for process lifetime\n", rc);
            if (check) {
                std::memcpy(dst->data, s.reference.data(), matrix.plan.rows * sizeof(float));
            }
            return check;
        }
    }
    if (check && !matches_cpu(s, dst)) {
        s.poisoned = true;
        s.stats.errors++;
        s.stats.fallbacks++;
        GGML_LOG_ERROR("Tiled GEMV: validation failed for %s; CPU result retained, accelerator disabled\n", dst->src[0]->name);
        std::memcpy(dst->data, s.reference.data(), matrix.plan.rows * sizeof(float));
        return true;
    }
    if (!matrix.checked) {
        matrix.checked = true;
        matrix.enabled = !s.calibrate || fpga_time < cpu_time * 0.95;
        GGML_LOG_INFO("Tiled GEMV: %s CPU %.3f ms FPGA %.3f ms -> %s\n", dst->src[0]->name,
            cpu_time * 1000 / repeats, fpga_time * 1000 / repeats, matrix.enabled ? "FPGA" : "CPU");
        if (!matrix.enabled) {
            s.stats.rejected++;
        }
    }
    if (!matrix.enabled) {
        s.stats.fallbacks++;
        std::memcpy(dst->data, s.reference.data(), matrix.plan.rows * sizeof(float));
        return true;
    }
    s.stats.hits++;
    return true;
}

void ggml_cpu_tiled_gemv_release(const void * owner) {
    auto & s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!owner || s.owner != owner) {
        return;
    }
    GGML_LOG_INFO("Tiled GEMV: hits=%llu fallback=%llu rejected=%llu errors=%llu preload=%.3f s streamed=%llu bytes\n",
        (unsigned long long) s.stats.hits, (unsigned long long) s.stats.fallbacks,
        (unsigned long long) s.stats.rejected, (unsigned long long) s.stats.errors,
        s.runtime.stats.preload_s, (unsigned long long) s.runtime.stats.staged_bytes);
    s.matrices.clear();
    s.active = false;
    s.owner = nullptr;
    // On uncertain completion the driver quarantines allocations when closed.
    tg_backend_close(&s.io);
}

ggml_cpu_tiled_gemv_stats ggml_cpu_tiled_gemv_get_stats(void) {
    auto & s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.stats;
}
