#pragma once
#include "ggml-cpu.h"
#ifdef __cplusplus
extern "C" {
#endif
struct ggml_compute_params;
/* Experimental Ultra96 integration. Model storage must remain immutable until release. */
GGML_BACKEND_API void ggml_cpu_q3_prepare(const void * owner, struct ggml_tensor * const * tensors, size_t count);
GGML_BACKEND_API void ggml_cpu_q3_release(const void * owner);
GGML_BACKEND_API uint64_t ggml_cpu_q3_completed_calls(void);
bool ggml_cpu_q3_mul_mat(const struct ggml_compute_params * params, struct ggml_tensor * dst);
uint64_t ggml_cpu_q3_profile_begin(const struct ggml_compute_params * params);
void ggml_cpu_q3_profile_end(uint64_t start, const struct ggml_tensor * node, int fused);
#ifdef __cplusplus
}
#endif
