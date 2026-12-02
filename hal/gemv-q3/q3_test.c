#define _POSIX_C_SOURCE 200809L
#include "q3_hal.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
/* Usage: q3_test TYPE ROWS COLS ITERATIONS BYTE_OFFSET [DEVICE] */
static unsigned number(const char *p, unsigned lo, unsigned hi) {
    char *end;
    unsigned long n = strtoul(p, &end, 10);
    if (!*p || *end || *p == '-' || n < lo || n > hi) { fprintf(stderr, "Invalid argument: %s\n", p); exit(2); }
    return n;
}
/* Optional board regression: copy fallback must not accept unreadable memory
 * or charge a failed registration. The normal valid matrix test follows it. */
static int check_registration_faults(struct q3_hal *h) {
    void *memory = NULL;
    struct q3_info before, after;
    int result = 1;
    if (posix_memalign(&memory, 4096, 8192)) return 1;
    memset(memory, 0, 8192);
    if (ioctl(h->fd, Q3_IOC_INFO, &before) < 0) goto done;
    if (mprotect((char *)memory + 4096, 4096, PROT_NONE)) goto done;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        struct q3_registration reg;
        int rc = q3_hal_register(h, memory, 8192, &reg);
        if (rc != -EFAULT || ioctl(h->fd, Q3_IOC_INFO, &after) < 0 ||
            after.pinned_bytes != before.pinned_bytes) {
            fprintf(stderr, "registration fault cleanup failed, rc=%d\n", rc);
            goto restore;
        }
    }
    result = 0;
    fprintf(stderr, "PASS unreadable registration rejected without resident charge\n");
restore:
    if (mprotect((char *)memory + 4096, 4096, PROT_READ | PROT_WRITE)) {
        /* Leave the allocation mapped for process exit if protection fails. */
        return 1;
    }
done:
    free(memory);
    return result;
}
int main(int argc, char **argv) {
    struct q3_hal h = {.fd = -1};
    struct q3_registration reg;
    unsigned type, rows, cols, iterations, offset, nb, stride;
    unsigned char *allocation = NULL, *w, *y;
    float *out;
    double *expected;
    int rc = 1;
    size_t bytes, allocation_bytes;
    if (argc < 6 || argc > 7) {
        fprintf(stderr, "Usage: %s TYPE(2|3|6) ROWS COLS ITERATIONS BYTE_OFFSET [DEVICE]\n", argv[0]); return 2;
    }
    type = number(argv[1], 2, 6); rows = number(argv[2], 1, 65536);
    if (type != 2 && type != 3 && type != 6) return 2;
    cols = number(argv[3], 256, 16384); iterations = number(argv[4], 1, 10000);
    offset = number(argv[5], 0, 4095);
    if (cols % 256) { fprintf(stderr, "COLS must be divisible by 256\n"); return 2; }
    nb = cols/256; stride = type == 6 ? 210 : type == 3 ? 110 : 84;
    bytes = (size_t)rows * nb * stride;
    allocation_bytes = (bytes + offset + 4095) & ~(size_t)4095;
    if (posix_memalign((void **)&allocation, 4096, allocation_bytes)) return 1;
    w = allocation + offset;
    y = malloc(nb * 292); out = malloc(rows * sizeof(float)); expected = malloc(rows * sizeof(double));
    if (!y || !out || !expected) goto finish;
    memset(allocation, 0, allocation_bytes);
    q3_fill_weights(w, rows*nb, type, 123);
    if (mprotect(allocation, allocation_bytes, PROT_READ)) { perror("mprotect"); goto finish; }
    rc = q3_hal_open(&h, argc == 7 ? argv[6] : NULL);
    if (rc) { fprintf(stderr, "open: %s\n", strerror(-rc)); goto finish; }
    if (!(h.formats & (1u << type))) { fprintf(stderr, "Unsupported FPGA format %u\n", type); rc = 1; goto finish; }
    if (getenv("Q3_TEST_REGISTRATION_FAULTS")) {
        rc = check_registration_faults(&h);
        if (rc) goto finish;
    }
    /* Keep stage measurements enabled for standalone microbenchmarks. */
    rc = q3_hal_profile(&h, 1);
    if (rc) { fprintf(stderr, "profile: %s\n", strerror(-rc)); goto finish; }
    rc = q3_hal_register(&h, w, bytes, &reg);
    if (rc) { fprintf(stderr, "register: %s\n", strerror(-rc)); goto finish; }
    fprintf(stderr, "registered %zu bytes, %u pages, %.3f ms, PL %.3f MHz\n", bytes, reg.pages, reg.elapsed_ns/1e6, h.info.clock_hz/1e6);
    /* Reject an out-of-range descriptor without starting DMA. */
    struct q3_job invalid = {.activation=(uintptr_t)y, .output=(uintptr_t)out,
        .weight_byte_offset=bytes, .handle=reg.handle, .type=type, .nb=nb, .rows=1, .timeout_ms=2000};
    /* Use ioctl directly: a deliberate rejected descriptor must not freeze the HAL. */
    if (ioctl(h.fd, Q3_IOC_RUN, &invalid) != -1 || errno != EINVAL) {
        fprintf(stderr, "invalid descriptor was not rejected\n"); rc = 1; goto finish;
    }
    invalid.weight_byte_offset = 0;
    invalid.type = 4;
    errno = 0;
    if (ioctl(h.fd, Q3_IOC_RUN, &invalid) != -1 || errno != EINVAL) {
        fprintf(stderr, "Unknown format was not rejected\n"); rc = 1; goto finish;
    }
    puts("iteration,first_row,rows,cols,type,weight_bytes,wall_ns,copy_in_ns,program_ns,wait_ns,copy_out_ns,kernel_total_ns");
    for (unsigned it = 0; it <= iterations; it++) {
        q3_fill_activation(y, nb, 42 + (it == iterations));
        for (unsigned first = 0; first < rows; first += Q3_MAX_ROWS) {
            unsigned count = rows-first < Q3_MAX_ROWS ? rows-first : Q3_MAX_ROWS;
            struct q3_job job = {.activation=(uintptr_t)y, .output=(uintptr_t)(out+first),
                .weight_byte_offset=(uint64_t)first*nb*stride, .handle=reg.handle,
                .type=type, .nb=nb, .rows=count, .timeout_ms=2000};
            uint64_t start = q3_now_ns();
            rc = q3_hal_run(&h, &job);
            uint64_t wall = q3_now_ns()-start;
            if (rc) { fprintf(stderr, "run: %s; stop, inspect dmesg\n", strerror(-rc)); goto finish; }
            if (it) printf("%u,%u,%u,%u,%u,%zu,%llu,%llu,%llu,%llu,%llu,%llu\n", it, first, count, cols, type,
                (size_t)count*nb*stride, (unsigned long long)wall, (unsigned long long)job.copy_in_ns,
                (unsigned long long)job.program_ns, (unsigned long long)job.wait_ns,
                (unsigned long long)job.copy_out_ns, (unsigned long long)job.total_ns);
        }
        if (it == 0 || it == iterations) {
            double max_error = 0;
            for (unsigned row = 0; row < rows; row++) {
                expected[row] = q3_reference_row(w+(size_t)row*nb*stride, y, nb, type);
                double error = fabs(out[row]-expected[row]);
                if (error > max_error) max_error = error;
                if (!isfinite(out[row]) || error > 0.01 + 0.002*fabs(expected[row])) {
                    fprintf(stderr, "FAIL row %u: %g vs %.9g\n", row, out[row], expected[row]); rc = 1; goto finish;
                }
            }
            fprintf(stderr, "%s validation PASS max_error=%g\n", it ? "final" : "warmup", max_error);
        }
    }
    rc = 0;
finish:
    q3_hal_close(&h);
    /* A timed-out driver retains its pins; do not write these pages on failure. */
    if (!h.failed) { if (allocation) mprotect(allocation, allocation_bytes, PROT_READ|PROT_WRITE); free(allocation); }
    free(y); free(out); free(expected);
    return rc ? 1 : 0;
}
