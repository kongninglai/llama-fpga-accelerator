#include "gemv_q2k_u96.h"
#include <cmath>
#include <cstdio>

static void put(gemv_u96_word_t *words, unsigned offset, unsigned value,
                unsigned bytes = 1) {
    for (unsigned i = 0; i < bytes; ++i) {
        const unsigned pos = offset + i;
        const unsigned bit = 8 * (pos % 16);
        words[pos / 16].range(bit + 7, bit) = (value >> (8 * i)) & 255;
    }
}

static int check(bool varied, bool q3, bool full_activation = false, bool extreme = false,
                 int dma_offset = -1, bool many_pages = false) {
    const unsigned nb = full_activation ? GEMV_MAX_BLOCKS_U96 : varied ? 9 : 2;
    const unsigned rows = many_pages ? 24 : full_activation ? 1 : 4;
    const unsigned offset = dma_offset >= 0 ? unsigned(dma_offset) :
                            full_activation ? 79 : varied ? 4003 : 0;
    const unsigned stride = q3 ? Q3K_BYTES_U96 : Q2K_BYTES_U96;
    const unsigned start = varied ? 1 : 0;
    // Scatter logical pages across distinct buffers to check routing and merge order.
    // These sizes match the m_axi co-simulation depths.
    const unsigned page_offsets[8] = {8192, 0, 20480, 4096, 28672, 24576, 16384, 12288};
    gemv_u96_word_t weights_even[2048], weights_odd[2048];
    gemv_u96_word_t act[1168];
    float out[8192] = {}, expected[24] = {};
    ap_uint<64> pt[8];
    for (unsigned page = 0; page < 8; ++page) {
        pt[page] = page_offsets[page];
    }
    for (auto & word : weights_even) word = 0;
    for (auto & word : weights_odd) word = 0;
    for (auto & word : act) word = 0;
    for (unsigned b = 0; b < nb; ++b) {
        const unsigned o = b * Q8K_BYTES_U96;
        put(act, o, 0x3f000000, 4); // Q8_K d = 0.5
        int activation[256];
        for (int g = 0; g < 16; ++g) {
            int sum = 0;
            for (int j = 0; j < 16; ++j) {
                const int i = 16 * g + j;
                const int z = extreme ? -128 : varied ? (i * 11 + int(b) * 13) % 31 - 15 : i % 7 - 3;
                activation[i] = z;
                put(act, o + 4 + i, z);
                sum += z;
            }
            put(act, o + 260 + 2 * g, sum, 2);
        }
        for (unsigned r = 0; r < rows; ++r) {
            unsigned char w[Q3K_BYTES_U96] = {};
            const float d = q3 && r % 2 ? -0.25f : 0.25f;
            w[q3 ? 109 : 81] = d < 0 ? 0xb4 : 0x34;
            if (!q3) w[83] = varied ? 0x38 : 0;
            for (unsigned g = 0; g < 16; ++g) {
                const int scale = varied ? (g + b + r) % 15 + 1 : 1;
                const int min = varied ? (g + r + 1) % 9 : 0;
                const unsigned scale_code = (29 * g + 7 * b + r * 3) & 63;
                if (q3) {
                    w[96 + g % 8] |= (scale_code & 15) << (4 * (g / 8));
                    w[104 + g % 4] |= (scale_code >> 4) << (2 * (g / 4));
                } else {
                    w[g] = scale | (min << 4);
                }
                for (unsigned j = 0; j < 16; ++j) {
                    const unsigned i = 16 * g + j;
                    const unsigned q = extreme ? (q3 ? 0 : 3) :
                        varied ? (j + 3 * (j / 5) + g + b + r) % (q3 ? 8 : 4) : 1;
                    const unsigned half_lane = (g % 2) * 16 + j;
                    const unsigned lane = (q3 ? 32 : 16) + (g / 8) * 32 + half_lane;
                    w[lane] |= (q & 3) << (2 * ((g % 8) / 2));
                    if (q3) {
                        w[half_lane] |= (q >> 2) << (g / 2);
                        expected[r] += 0.5f * activation[i] * d *
                                       (int(scale_code) - 32) * (int(q) - 4);
                    } else {
                        expected[r] += 0.5f * activation[i] * (d * scale * q - 0.5f * min);
                    }
                }
            }
            for (unsigned i = 0; i < stride; ++i) {
                const unsigned pos = offset + (start + r * nb + b) * stride + i;
                const unsigned page = pos / 4096;
                const unsigned first_page = (offset + start * stride) / 4096;
                auto * lane = ((page - first_page) & 1) ? weights_odd : weights_even;
                put(lane, page_offsets[page] + pos % 4096, w[i]);
            }
        }
    }
    uint32_t status = 0;
    gemv_q2k_u96(pt, weights_even, weights_odd, act, out, 0, GEMV_Q3_PROBE, 0, 0, status);
    if (status != GEMV_Q3_SIGNATURE) return 3;
    gemv_q2k_u96(pt, weights_even, weights_odd, act, out, 0, GEMV_DUAL_DMA_PROBE, 0, 0, status);
    if (status != GEMV_DUAL_DMA_SIGNATURE) return 4;
    gemv_q2k_u96(pt, weights_even, weights_odd, act, out, offset, start | (q3 ? GEMV_Q3_START_FLAG : 0),
                 nb, rows, status);
    if (status != GEMV_STATUS_DONE_U96) {
        std::fprintf(stderr, "Unexpected status %u\n", status);
        return 1;
    }
    for (unsigned r = 0; r < rows; ++r) {
        const bool matches = std::fabs(out[r] - expected[r]) <= 0.001f;
        if (dma_offset < 0 || !matches) {
            std::printf("%s offset %u row %u: %.6f expected %.6f\n", q3 ? "Q3_K" : "Q2_K",
                        offset, r, out[r], expected[r]);
        }
        if (!matches) return 2;
    }
    return 0;
}

int main() {
    if (check(false, false) || check(true, false) || check(true, false, true) ||
        check(false, true) || check(true, true) || check(true, true, true) ||
        check(true, false, false, true) || check(true, true, false, true)) return 1;
    for (int offset = 4000; offset < 4016; ++offset) {
        if (check(true, false, false, false, offset) ||
            check(true, true, false, false, offset)) return 2;
    }
    if (check(true, false, false, false, 3987, true) || check(true, true, false, false, 4059, true)) return 3;
    std::puts("Q2_K and Q3_K passed striped DMA alignment and multi-page tests.");
    return 0;
}
