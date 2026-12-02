#ifndef GEMV_Q2K_U96_H
#define GEMV_Q2K_U96_H
#include <stdint.h>
// Q6 records are 1680 bits and their aligned framing window is 1920 bits.
// Configure the AP library before its first include in both DUT and testbench.
#ifndef AP_INT_MAX_W
#define AP_INT_MAX_W 2048
#elif AP_INT_MAX_W < 2048
#error "gemv_q2k_u96 requires AP_INT_MAX_W >= 2048 for Q6 framing"
#endif
#include <ap_int.h>
enum { QK_K_U96=256, Q2K_BYTES_U96=84, Q3K_BYTES_U96=110, Q6K_BYTES_U96=210, Q8K_BYTES_U96=292,
       GEMV_MAX_BLOCKS_U96=64, GEMV_MAX_ROWS_U96=8192,
       GEMV_STATUS_DONE_U96=2, GEMV_STATUS_ERROR_U96=4 };
typedef ap_uint<128> gemv_u96_word_t;
static const uint32_t GEMV_Q3_START_FLAG = 0x80000000u;
// Format bits are mutually exclusive. Remaining bits address native blocks.
static const uint32_t GEMV_Q6_START_FLAG = 0x40000000u;
static const uint32_t GEMV_FORMAT_MASK = 0xc0000000u;
static const uint32_t GEMV_BLOCK_INDEX_MASK = 0x3fffffffu;
static const uint32_t GEMV_Q6_PROBE = 0xfffffffdu;
static const uint32_t GEMV_Q6_SIGNATURE = 0x51364b31u; // Q6K1
static const uint32_t GEMV_Q3_PROBE = 0xffffffffu;
static const uint32_t GEMV_Q3_SIGNATURE = 0x51334b31u;
static const uint32_t GEMV_DUAL_DMA_PROBE = 0xfffffffeu;
static const uint32_t GEMV_DUAL_DMA_SIGNATURE = 0x444d4132u;
extern "C" void gemv_q2k_u96(const ap_uint<64> * page_table,
    const gemv_u96_word_t * weight_memory, const gemv_u96_word_t * weight_memory_odd,
    const gemv_u96_word_t * activation, float * output,
    uint32_t weight_offset, uint32_t start_block, uint32_t nb, uint32_t rows, uint32_t & status);
// AXI-Lite register offsets. Confirm after HLS export.
enum { U96_AP_CTRL=0x00, U96_PAGE_TABLE=0x10, U96_ACTIVATION=0x20,
       U96_OUTPUT=0x30, U96_WEIGHT_OFFSET=0x40, U96_START_BLOCK=0x50,
       U96_NB=0x60, U96_ROWS=0x70, U96_STATUS=0x80, U96_WEIGHT_MEMORY=0x90, U96_WEIGHT_MEMORY_ODD=0xa0 };
#endif
