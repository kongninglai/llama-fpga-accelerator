#include "ggml-cpu-gemv-q3.h"
#include "ggml-cpu-impl.h"
#include "ggml-backend.h"
#include "ops.h"
#include "q3_hal.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <unistd.h>

namespace {
struct matrix {
    std::string name, type, reason;
    int64_t cols = 0, rows = 0;
    size_t bytes = 0;
    q3_registration reg = {};
    uint64_t completed = 0, hits = 0, jobs = 0, quant_ns = 0, run_ns = 0, reference_ns = 0, validations = 0;
    uint64_t op_calls = 0, op_ns = 0, commit_ns = 0;
    double max_error = 0;
    std::map<std::string, uint64_t> fallback;
};
struct operation { uint64_t count = 0, ns = 0; };
struct session {
    const void * owner = nullptr;
    q3_hal hal = {-1, 0, {}};
    bool enabled = false, stopped = false, validate_all = false, validate_first = true, direct_output = true;
    std::vector<matrix> matrices;
    std::map<const void *, size_t> index;
    std::map<std::string, operation> ops;
    std::vector<float> result;
    // Eight-byte alignment suffices for ggml's Q8_K structure.
    std::vector<uint64_t> activation;
    std::string prefix;
    std::ofstream jobs;
};
std::mutex lock;
session s;
std::atomic<bool> profiling{false};
std::atomic<bool> active{false};
thread_local bool reference = false;
unsigned serial = 0;
bool requested(const char * name) { const char * v = std::getenv(name); return !v || std::strcmp(v, "0"); }
std::string csv(const std::string & v) {
    std::string r = "\"";
    for (char c : v) { if (c == '"') r += '"'; r += c == '\n' || c == '\r' ? ' ' : c; }
    return r + '"';
}
bool plain_cpu(const ggml_tensor * t) {
    if (!t->data || !t->buffer) return false;
    auto bt = ggml_backend_buffer_get_type(t->buffer);
    return bt == ggml_backend_cpu_buffer_type() || !std::strcmp(ggml_backend_buft_name(bt), "CPU_Mapped");
}
std::string weight_reason(const ggml_tensor * t) {
    if (t->type != GGML_TYPE_Q2_K && t->type != GGML_TYPE_Q3_K && t->type != GGML_TYPE_Q6_K) return "weight_type";
    if (!plain_cpu(t)) return "buffer_layout";
    if (!ggml_is_contiguous(t) || t->ne[2] != 1 || t->ne[3] != 1 || t->ne[0] < 256 ||
        t->ne[0] > 16384 || t->ne[0] % 256 || t->ne[1] < 1 || t->ne[1] > 1048576) return "weight_shape";
    if (ggml_nbytes(t) > (size_t(1) << 30)) return "weight_size";
    return "eligible";
}
void cpu_reference(const ggml_compute_params * p, ggml_tensor * dst, matrix & m) {
    uint64_t t = q3_now_ns();
    reference = true;
    ggml_compute_forward_mul_mat(p, dst);
    reference = false;
    m.reference_ns += q3_now_ns() - t;
}
}

void ggml_cpu_q3_prepare(const void * owner, ggml_tensor * const * tensors, size_t count) {
    std::lock_guard<std::mutex> guard(lock);
    if (s.owner || (!requested("GGML_GEMV_Q3") && !std::getenv("GGML_Q3_PROFILE"))) return;
    s.owner = owner;
    s.enabled = requested("GGML_GEMV_Q3");
    s.direct_output = requested("GGML_Q3_DIRECT_OUTPUT");
    const char * validate = std::getenv("GGML_Q3_VALIDATE");
    s.validate_first = validate && std::strcmp(validate, "0");
    s.validate_all = validate && !std::strcmp(validate, "all");
    if (const char * prefix = std::getenv("GGML_Q3_PROFILE")) {
        s.prefix = std::string(prefix) + "." + std::to_string(getpid()) + "." + std::to_string(++serial);
        s.jobs.open(s.prefix + ".jobs.csv");
        if (!s.jobs) {
            std::fprintf(stderr, "GEMV Q3: cannot open profile prefix %s\n", s.prefix.c_str());
            s.prefix.clear();
        } else {
            s.jobs << "tensor,call,first_row,rows,cols,type,weight_bytes,wall_ns,copy_in_ns,program_ns,wait_ns,copy_out_ns,kernel_total_ns,status,rc\n";
        }
    }
    int rc = s.enabled ? q3_hal_open(&s.hal, std::getenv("GGML_Q3_DEVICE")) : 0;
    if (rc) {
        std::fprintf(stderr, "GEMV Q3: device unavailable (%s); CPU fallback\n", std::strerror(-rc));
        s.stopped = true;
    }
    if (s.enabled && !s.stopped) {
        const int timing_rc = q3_hal_profile(&s.hal, !s.prefix.empty());
        if (timing_rc) std::fprintf(stderr, "GEMV Q3: timing configuration failed: %s\n", std::strerror(-timing_rc));
    }
    if (ggml_type_size(GGML_TYPE_Q2_K) != 84 || ggml_type_size(GGML_TYPE_Q3_K) != 110 ||
        ggml_type_size(GGML_TYPE_Q6_K) != 210 || ggml_blck_size(GGML_TYPE_Q6_K) != 256 ||
        ggml_type_size(GGML_TYPE_Q8_K) != 292 || ggml_blck_size(GGML_TYPE_Q2_K) != 256 ||
        ggml_blck_size(GGML_TYPE_Q3_K) != 256 || ggml_blck_size(GGML_TYPE_Q8_K) != 256) {
        std::fprintf(stderr, "GEMV Q3: incompatible ggml block layout; CPU fallback\n");
        s.stopped = true;
    }
    if (s.enabled && !s.stopped) std::fprintf(stderr, "GEMV Q3: hardware formats=0x%x Q6=%d\n", s.hal.formats, !!(s.hal.formats & (1u << 6)));
    size_t pinned = 0, registered = 0, max_rows = 0;
    for (size_t i = 0; i < count; ++i) {
        auto * t = tensors[i];
        // Tied weights share one registration and one statistics entry.
        if (t->data && s.index.count(t->data)) continue;
        matrix m;
        m.name = t->name; m.type = ggml_type_name(t->type);
        m.cols = t->ne[0]; m.rows = t->ne[1]; m.bytes = ggml_nbytes(t);
        m.reason = weight_reason(t);
        if (m.reason == "eligible") {
            if (!s.enabled) m.reason = "disabled";
            else if (s.stopped) m.reason = "device_unavailable";
            else if (t->type == GGML_TYPE_Q6_K && std::getenv("GGML_Q3_Q6") && !std::strcmp(std::getenv("GGML_Q3_Q6"), "0")) m.reason = "q6_disabled";
            else if (t->type == GGML_TYPE_Q6_K && !(s.hal.formats & (1u << 6))) m.reason = "hardware_format";
            else {
                rc = q3_hal_register(&s.hal, t->data, m.bytes, &m.reg);
                if (rc) m.reason = "registration_errno_" + std::to_string(-rc);
                else { m.reason = "registered"; pinned += size_t(m.reg.pages) * 4096; ++registered; max_rows = std::max(max_rows, size_t(m.rows)); }
            }
        }
        if (t->data) s.index.emplace(t->data, s.matrices.size());
        s.matrices.push_back(std::move(m));
    }
    s.result.resize(max_rows);
    s.activation.resize((Q3_ACT_BYTES + 7) / 8);
    profiling.store(!s.prefix.empty());
    active.store(true);
    std::fprintf(stderr, "GEMV Q3: enabled=%d registered=%zu/%zu pinned=%.2f MiB PL=%.3f MHz validate=%s profile=%s\n",
        int(s.enabled), registered, s.matrices.size(), pinned / 1048576.0, s.hal.info.clock_hz / 1e6,
        s.validate_all ? "all" : s.validate_first ? "first" : "off", s.prefix.empty() ? "off" : s.prefix.c_str());
}

void ggml_cpu_q3_release(const void * owner) {
    std::lock_guard<std::mutex> guard(lock);
    if (s.owner != owner) return;
    active.store(false);
    profiling.store(false);
    uint64_t hits = 0, completed = 0, jobs = 0, fallback = 0, validations = 0;
    std::ofstream tensors, ops, reasons;
    if (!s.prefix.empty()) {
        tensors.open(s.prefix + ".tensors.csv"); ops.open(s.prefix + ".ops.csv"); reasons.open(s.prefix + ".fallback.csv");
        tensors << "tensor,type,rows,cols,bytes,registration,pages,register_ns,hits,completed,jobs,quant_ns,run_ns,commit_ns,reference_ns,validations,max_error,op_calls,op_ns\n";
        reasons << "tensor,reason,count\n";
        ops << "op,count,ns\n";
    }
    for (const auto & m : s.matrices) {
        hits += m.hits; completed += m.completed; jobs += m.jobs; validations += m.validations;
        for (const auto & f : m.fallback) { fallback += f.second; if (reasons.is_open()) reasons << csv(m.name) << ',' << csv(f.first) << ',' << f.second << '\n'; }
        if (tensors.is_open()) tensors << csv(m.name) << ',' << m.type << ',' << m.rows << ',' << m.cols << ',' << m.bytes << ',' << m.reason << ','
            << m.reg.pages << ',' << m.reg.elapsed_ns << ',' << m.hits << ',' << m.completed << ',' << m.jobs << ',' << m.quant_ns << ',' << m.run_ns << ','
            << m.commit_ns << ',' << m.reference_ns << ',' << m.validations << ',' << m.max_error << ',' << m.op_calls << ',' << m.op_ns << '\n';
    }
    for (const auto & op : s.ops) if (ops.is_open()) ops << csv(op.first) << ',' << op.second.count << ',' << op.second.ns << '\n';
    std::fprintf(stderr, "GEMV Q3: calls=%llu jobs=%llu fallback=%llu validations=%llu stopped=%d completed=%llu\n",
        (unsigned long long)hits, (unsigned long long)jobs, (unsigned long long)fallback,
        (unsigned long long)validations, int(s.stopped), (unsigned long long)completed);
    q3_hal_close(&s.hal);
    s = session{};
}

bool ggml_cpu_q3_mul_mat(const ggml_compute_params * p, ggml_tensor * dst) {
    if (reference || !active.load() || p->ith != 0 || p->nth != 1 || p->use_ref) return false;
    std::lock_guard<std::mutex> guard(lock);
    const auto * w = dst->src[0];
    const auto * x = dst->src[1];
    auto it = s.index.find(w->data);
    if (it == s.index.end()) return false;
    matrix & m = s.matrices[it->second];
    const char * reason = nullptr;
    if (!s.enabled) reason = "disabled";
    else if (s.stopped) reason = "stopped";
    else if (!m.reg.handle) reason = m.reason.c_str();
    else if (weight_reason(w) != "eligible" || w->ne[0] != m.cols || w->ne[1] != m.rows || ggml_type_name(w->type) != m.type) reason = "weight_view";
    else if (x->ne[0] != m.cols || x->ne[1] != 1 || x->ne[2] != 1 || x->ne[3] != 1 ||
             (x->type != GGML_TYPE_F32 && x->type != GGML_TYPE_Q8_K) || !ggml_is_contiguous(x)) reason = "activation_shape_type";
    else if (dst->type != GGML_TYPE_F32 || !ggml_is_contiguous(dst) || ggml_nelements(dst) != m.rows) reason = "output_layout";
    if (reason) { if (profiling.load()) ++m.fallback[reason]; return false; }
    bool validate = s.validate_all || (s.validate_first && !m.validations);
    if (validate) cpu_reference(p, dst, m);
    const bool profile = profiling.load();
    const bool direct = s.direct_output && !validate;
    float * result = direct ? static_cast<float *>(dst->data) : s.result.data();
    uint64_t t = profile ? q3_now_ns() : 0;
    const void * activation = x->data;
    if (x->type == GGML_TYPE_F32) {
        ggml_get_type_traits_cpu(GGML_TYPE_Q8_K)->from_float(static_cast<const float *>(x->data), s.activation.data(), m.cols);
        activation = s.activation.data();
    }
    if (profile) m.quant_ns += q3_now_ns() - t;
    ++m.hits;
    for (int64_t row = 0; row < m.rows; row += Q3_MAX_ROWS) {
        q3_job job = {};
        job.activation = reinterpret_cast<uintptr_t>(activation);
        job.output = reinterpret_cast<uintptr_t>(result + row);
        job.weight_byte_offset = row * ggml_row_size(w->type, m.cols);
        job.handle = m.reg.handle; job.type = w->type == GGML_TYPE_Q6_K ? 6 : w->type == GGML_TYPE_Q3_K ? 3 : 2;
        job.nb = m.cols / 256; job.rows = std::min<int64_t>(Q3_MAX_ROWS, m.rows - row); job.timeout_ms = 2000;
        t = profile ? q3_now_ns() : 0;
        int rc = q3_hal_run(&s.hal, &job);
        uint64_t elapsed = profile ? q3_now_ns() - t : 0;
        m.run_ns += elapsed; ++m.jobs;
        if (s.jobs.is_open()) s.jobs << csv(m.name) << ',' << m.hits << ',' << row << ',' << job.rows << ',' << m.cols << ',' << job.type << ','
            << job.rows * ggml_row_size(w->type, m.cols) << ',' << elapsed << ',' << job.copy_in_ns << ',' << job.program_ns << ','
            << job.wait_ns << ',' << job.copy_out_ns << ',' << job.total_ns << ',' << job.status << ',' << rc << '\n';
        if (rc) {
            s.stopped = true;
            ++m.fallback["runtime_error"];
            std::fprintf(stderr, "GEMV Q3: %s failed (%s); disabling FPGA for session\n", m.name.c_str(), std::strerror(-rc));
            // No graph consumer runs until this operation returns. Rewrite the
            // entire result on CPU if any direct-output tile failed.
            if (!validate) cpu_reference(p, dst, m);
            return true;
        }
    }
    if (validate) {
        ++m.validations;
        const float * ref = static_cast<const float *>(dst->data);
        bool ok = true;
        for (int64_t i = 0; i < m.rows; ++i) {
            double error = std::fabs(double(ref[i]) - s.result[i]);
            m.max_error = std::max(m.max_error, error);
            if (!std::isfinite(ref[i]) || !std::isfinite(s.result[i]) || error > 0.01 + 0.002 * std::fabs(ref[i])) ok = false;
        }
        if (!ok) {
            s.stopped = true; ++m.fallback["validation_error"];
            std::fprintf(stderr, "GEMV Q3: validation FAIL %s max_error=%g; using CPU result, disabling FPGA\n", m.name.c_str(), m.max_error);
            return true;
        }
    }
    ++m.completed;
    t = profile ? q3_now_ns() : 0;
    if (!direct) std::memcpy(dst->data, s.result.data(), m.rows * sizeof(float));
    if (profile) m.commit_ns += q3_now_ns() - t;
    return true;
}
uint64_t ggml_cpu_q3_profile_begin(const ggml_compute_params * p) {
    return profiling.load() && p->nth == 1 ? q3_now_ns() : 0;
}
void ggml_cpu_q3_profile_end(uint64_t start, const ggml_tensor * node, int fused) {
    if (!start) return;
    uint64_t elapsed = q3_now_ns() - start;
    std::lock_guard<std::mutex> guard(lock);
    std::string label = ggml_op_name(node->op);
    if (node->op == GGML_OP_MUL_MAT) {
        label += std::string(":") + ggml_type_name(node->src[0]->type);
        auto it = s.index.find(node->src[0]->data);
        if (it != s.index.end()) {
            auto & m = s.matrices[it->second]; ++m.op_calls; m.op_ns += elapsed;
        }
    }
    if (fused) label += "+fused";
    auto & op = s.ops[label]; ++op.count; op.ns += elapsed;
}

uint64_t ggml_cpu_q3_completed_calls(void) {
    std::lock_guard<std::mutex> guard(lock);
    uint64_t n = 0;
    for (const auto & m : s.matrices) n += m.completed;
    return n;
}
