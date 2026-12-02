#ifndef Q3_HAL_H
#define Q3_HAL_H
#include <stdint.h>
#include <stddef.h>
#include "q3_abi.h"
#ifdef __cplusplus
extern "C" {
#endif
struct q3_hal { int fd, failed; struct q3_info info; uint32_t formats; };
uint64_t q3_now_ns(void);
int q3_hal_open(struct q3_hal *, const char *device);
int q3_hal_profile(struct q3_hal *, int enabled);
void q3_hal_close(struct q3_hal *);
int q3_hal_register(struct q3_hal *, const void *, size_t, struct q3_registration *);
int q3_hal_run(struct q3_hal *, struct q3_job *);
/* Independent scalar reference for the hardware's native block layouts. */
double q3_reference_row(const unsigned char *, const unsigned char *, unsigned nb, unsigned type);
void q3_fill_weights(unsigned char *, unsigned blocks, unsigned type, uint32_t seed);
void q3_fill_activation(unsigned char *, unsigned nb, uint32_t seed);
#ifdef __cplusplus
}
#endif
#endif
