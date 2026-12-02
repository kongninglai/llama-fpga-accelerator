#ifndef GEMV_Q2K_UAPI_H
#define GEMV_Q2K_UAPI_H
#include <linux/ioctl.h>
#include <linux/types.h>
#define GEMV_Q2K_IOC_MAGIC 'K'
struct gemv_q2k_register { __u64 address, bytes; __u32 handle, reserved; };
struct gemv_q2k_submit { __u32 handle, start_block, nb, rows, timeout_ms, status; __u64 activation, output; };
struct gemv_q2k_dma_stats { __u64 jobs, weight_bytes, busy_ns; };
#define GEMV_Q2K_REGISTER _IOWR(GEMV_Q2K_IOC_MAGIC, 1, struct gemv_q2k_register)
#define GEMV_Q2K_SUBMIT   _IOWR(GEMV_Q2K_IOC_MAGIC, 2, struct gemv_q2k_submit)
#define GEMV_Q2K_CAPABILITIES _IOR(GEMV_Q2K_IOC_MAGIC, 3, __u32)
#define GEMV_Q2K_DMA_STATS _IOR(GEMV_Q2K_IOC_MAGIC, 4, struct gemv_q2k_dma_stats)
#define GEMV_CAP_NATIVE_Q3 1u
/* A typed submission uses the high bit of start_block. */
#define GEMV_NATIVE_Q3_START 0x80000000u
#endif
