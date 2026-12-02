#pragma once

#include <stdint.h>
#include <string.h>

enum { Q3K_REPACK_STREAMS = 3, Q3K_BLOCK_BYTES = 110, Q2K_BLOCK_BYTES = 84 };

/* Entry m supplies three scale nibbles a,b,c and eight six-bit codes.
 * For each u in [0,7], the three two-bit digits satisfy
 * a*q0 + 2*b*q1 + 8*c*q2 = m*u. */
static const struct {
    uint16_t scales;
    uint64_t codes;
} gemv_q3_digits[33] = {
    {0x000, UINT64_C(0x000000000000)},
    {0x011, UINT64_C(0x34c248144040)},
    {0x021, UINT64_C(0x38c288184080)},
    {0x031, UINT64_C(0x3cc2c81c40c0)},
    {0x110, UINT64_C(0xe30a20610200)},
    {0x121, UINT64_C(0xef6c645d2140)},
    {0x130, UINT64_C(0xf38d30308100)},
    {0x117, UINT64_C(0xefae7875c040)},
    {0x211, UINT64_C(0xfb0ba0790380)},
    {0x221, UINT64_C(0xff6b646d2240)},
    {0x232, UINT64_C(0xfb8b2564d180)},
    {0x227, UINT64_C(0xef6c6c3ca140)},
    {0x320, UINT64_C(0xf30b20710300)},
    {0x21d, UINT64_C(0xefae780c2040)},
    {0x342, UINT64_C(0xf76ae46521c0)},
    {0x335, UINT64_C(0xffcae85d40c0)},
    {0x422, UINT64_C(0xfb0ba0790380)},
    {0x53b, UINT64_C(0x9e26d644a140)},
    {0x442, UINT64_C(0xff6b646d2240)},
    {0x659, UINT64_C(0x9e26d644a140)},
    {0x531, UINT64_C(0xfb0ba0790380)},
    {0x517, UINT64_C(0xffcae85d40c0)},
    {0x478, UINT64_C(0xfb9d233ca140)},
    {0x75d, UINT64_C(0x9e26d644a140)},
    {0x640, UINT64_C(0xf30b20710300)},
    {0x5a5, UINT64_C(0xef6c645d2140)},
    {0x4d4, UINT64_C(0xfbadb2308100)},
    {0x663, UINT64_C(0xff6b646d2240)},
    {0x742, UINT64_C(0xfb0ba0790380)},
    {0x97f, UINT64_C(0x9e26d644a140)},
    {0x754, UINT64_C(0xff3ba2751300)},
    {0xa9d, UINT64_C(0x9e26d644a140)},
    {0x851, UINT64_C(0xfb0ba0790380)},
};

static uint16_t gemv_half_scale_pow2(uint16_t value, unsigned power)
{
    unsigned exponent = (value >> 10) & 31;
    unsigned mantissa = value & 1023;
    while (power--) {
        if (exponent) {
            ++exponent;
        } else {
            mantissa <<= 1;
            exponent = mantissa >> 10;
            mantissa &= 1023;
        }
    }
    return exponent >= 31 ? 0x7fff : (value & 0x8000) | (exponent << 10) | mantissa;
}

static void gemv_put_half(uint8_t *out, uint16_t bits)
{
    out[0] = bits;
    out[1] = bits >> 8;
}

/* Expand one native Q3_K block to three native Q2_K blocks. Their sum is
 * identical in real arithmetic. Complement quant codes
 * for negative scales and use the Q2_K minimum term to restore the bias. */
static int gemv_q3k_repack_block(const uint8_t q3[Q3K_BLOCK_BYTES],
                                uint8_t *q2[Q3K_REPACK_STREAMS])
{
    const uint16_t scale = (uint16_t)q3[108] | (uint16_t)q3[109] << 8;
    const uint16_t scales[] = {
        gemv_half_scale_pow2(scale, 0), gemv_half_scale_pow2(scale, 1),
        gemv_half_scale_pow2(scale, 3),
    };
    const uint16_t min_high = gemv_half_scale_pow2(scale, 4);
    if (min_high == 0x7fff)
        return 0;
    for (unsigned stream = 0; stream < Q3K_REPACK_STREAMS; ++stream) {
        if (scales[stream] == 0x7fff)
            return 0;
        memset(q2[stream], 0, Q2K_BLOCK_BYTES);
        gemv_put_half(q2[stream] + 80, scales[stream]);
    }
    gemv_put_half(q2[0] + 82, scale);
    gemv_put_half(q2[1] + 82, min_high);

    for (unsigned group = 0; group < 16; ++group) {
        const unsigned low = (q3[96 + group % 8] >> (4 * (group / 8))) & 15;
        const unsigned high = (q3[104 + group % 4] >> (2 * (group / 4))) & 3;
        const int signed_scale = (int)(low + 16 * high) - 32;
        const unsigned magnitude = signed_scale < 0 ? -signed_scale : signed_scale;
        const unsigned bias = magnitude * (signed_scale < 0 ? 3 : 4);
        const unsigned digits = gemv_q3_digits[magnitude].scales;
        const uint64_t codes = gemv_q3_digits[magnitude].codes;
        q2[0][group] = (digits & 15) | ((bias & 15) << 4);
        q2[1][group] = ((digits >> 4) & 15) | ((bias >> 4) << 4);
        q2[2][group] = digits >> 8;

        const unsigned shift = 2 * (group / 2 % 4);
        for (unsigned i = 0; i < 16; ++i) {
            const unsigned lane = 16 * (group % 2) + i;
            const unsigned index = 32 * (group / 8) + lane;
            const unsigned low_code = (q3[32 + index] >> shift) & 3;
            const unsigned high_code = (q3[lane] >> (group / 2)) & 1;
            const unsigned code = low_code + 4 * high_code;
            const unsigned adjusted = signed_scale < 0 ? 7 - code : code;
            const unsigned within_block = 16 + index;
            const unsigned packed = (unsigned)(codes >> (6 * adjusted));
            q2[0][within_block] |= (packed & 3) << shift;
            q2[1][within_block] |= ((packed >> 2) & 3) << shift;
            q2[2][within_block] |= ((packed >> 4) & 3) << shift;
        }
    }
    return 1;
}
