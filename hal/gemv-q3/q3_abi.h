#ifndef Q3_ABI_H
#define Q3_ABI_H
#include <linux/types.h>
#include <linux/ioctl.h>
#define Q3_ABI_VERSION 1
#define Q3_MAX_BLOCKS 64u
#define Q3_MAX_ROWS 8192u
#define Q3_ACT_BYTES (64u * 292u)
#define Q3_OUT_BYTES (8192u * 4u)
#define Q6_FLAG 0x40000000u
#define Q6_SIGNATURE 0x51364b31u
#define Q3_FORMATS_BASE ((1u << 2) | (1u << 3))
struct q3_caps { __u32 version, formats; };
#define Q3_IOC_CAPS _IOR('Q', 0x73, struct q3_caps)
/* Per-open timing switch; defaults to enabled for existing applications. */
#define Q3_IOC_PROFILE _IOW('Q', 0x74, __u32)
#define Q3_FLAG 0x80000000u
#define Q3_SIGNATURE 0x51334b31u
#define Q3_DUAL_SIGNATURE 0x444d4132u
/* Fixed-width ABI, native little-endian ARM64 only. Times are wall ns. */
struct q3_info { __u32 version, max_blocks, max_rows, page_bytes; __u64 clock_hz, pinned_bytes; };
struct q3_registration { __u64 address, bytes; __u32 handle, pages; __u64 elapsed_ns; };
struct q3_job {
    __u64 activation, output, weight_byte_offset;
    __u32 handle, type, nb, rows; /* type = 2 (Q2_K) or 3 (Q3_K) or 6 (Q6_K) */
    __u32 timeout_ms, status;
    __u64 copy_in_ns, program_ns, wait_ns, copy_out_ns, total_ns;
};
#define Q3_IOC_INFO _IOR('Q', 0x70, struct q3_info)
#define Q3_IOC_REGISTER _IOWR('Q', 0x71, struct q3_registration)
#define Q3_IOC_RUN _IOWR('Q', 0x72, struct q3_job)
/* Closing the session releases registrations after confirmed completion. */
#define Q3_CTRL 0x00
#define Q3_PT 0x10
#define Q3_ACT 0x20
#define Q3_OUT 0x30
#define Q3_OFFSET 0x40
#define Q3_START_BLOCK 0x50
#define Q3_NB 0x60
#define Q3_ROWS 0x70
#define Q3_STATUS 0x80
#define Q3_WEIGHT 0x90
#define Q3_WEIGHT_ODD 0xa0
#endif
