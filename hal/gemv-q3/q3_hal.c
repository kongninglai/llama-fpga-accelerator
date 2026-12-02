#define _POSIX_C_SOURCE 200809L
#include "q3_hal.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
uint64_t q3_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
int q3_hal_open(struct q3_hal *h, const char *device) {
    memset(h, 0, sizeof(*h));
    h->fd = open(device ? device : "/dev/gemv_q3", O_RDWR | O_CLOEXEC);
    if (h->fd < 0) return -errno;
    if (ioctl(h->fd, Q3_IOC_INFO, &h->info) < 0) {
        int rc = -errno; q3_hal_close(h); return rc;
    }
    if (h->info.version != Q3_ABI_VERSION || h->info.page_bytes != 4096 ||
        h->info.max_blocks != Q3_MAX_BLOCKS || h->info.max_rows != Q3_MAX_ROWS) {
        q3_hal_close(h); return -EPROTO;
    }
    struct q3_caps caps = {0};
    if (ioctl(h->fd, Q3_IOC_CAPS, &caps) < 0) {
        if (errno != ENOTTY) { int rc = -errno; q3_hal_close(h); return rc; }
        h->formats = Q3_FORMATS_BASE;
    } else {
        if (caps.version != 1) { q3_hal_close(h); return -EPROTO; }
        h->formats = caps.formats;
    }
    return 0;
}
int q3_hal_profile(struct q3_hal *h, int enabled) {
    uint32_t value = !!enabled;
    if (ioctl(h->fd, Q3_IOC_PROFILE, &value) < 0) return errno == ENOTTY ? 0 : -errno;
    return 0;
}
void q3_hal_close(struct q3_hal *h) {
    if (h->fd >= 0) close(h->fd);
    h->fd = -1;
}
int q3_hal_register(struct q3_hal *h, const void *p, size_t bytes, struct q3_registration *r) {
    if (h->failed || h->fd < 0) return -EIO;
    memset(r, 0, sizeof(*r));
    r->address = (uintptr_t)p; r->bytes = bytes;
    return ioctl(h->fd, Q3_IOC_REGISTER, r) < 0 ? -errno : 0;
}
int q3_hal_run(struct q3_hal *h, struct q3_job *j) {
    int rc;
    if (h->failed || h->fd < 0) return -EIO;
    if (j->type != 2 && j->type != 3 && j->type != 6) return -EINVAL;
    if (!(h->formats & (1u << j->type))) return -EOPNOTSUPP;
    rc = ioctl(h->fd, Q3_IOC_RUN, j) < 0 ? -errno : 0;
    if (rc) h->failed = 1;
    return rc;
}
