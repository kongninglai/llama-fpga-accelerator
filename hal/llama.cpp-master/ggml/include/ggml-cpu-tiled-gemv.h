#pragma once

#include "ggml-backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Weights must remain immutable until release. Only one model owns the arena.
GGML_BACKEND_API void ggml_cpu_tiled_gemv_prepare(const void * owner, struct ggml_tensor * const * tensors, size_t count);
GGML_BACKEND_API void ggml_cpu_tiled_gemv_release(const void * owner);

struct ggml_cpu_tiled_gemv_stats {
    uint64_t matrices, bytes, hits, fallbacks, rejected, errors;
};
GGML_BACKEND_API struct ggml_cpu_tiled_gemv_stats ggml_cpu_tiled_gemv_get_stats(void);

#ifdef __cplusplus
}
#endif
