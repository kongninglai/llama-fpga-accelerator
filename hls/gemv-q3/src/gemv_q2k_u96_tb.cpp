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
    const unsigned page_offsets[16] = {8192, 0, 20480, 4096, 28672, 24576, 16384, 12288,
                                      40960, 32768, 53248, 36864, 61440, 57344, 49152, 45056};
    gemv_u96_word_t weights_even[4096], weights_odd[4096];
    gemv_u96_word_t act[1168];
    float out[8192] = {}, expected[24] = {};
    ap_uint<64> pt[16];
    for (unsigned page = 0; page < 16; ++page) {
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

// Generate logical quantized values first, then pack them using scalar GGML
// indexing. Reference sums never call the hardware's extraction/reduction code.
static int check_q6(unsigned nb, unsigned rows, unsigned offset, unsigned start,
                    bool extreme = false) {
    const unsigned bytes = offset + (start + nb*rows)*Q6K_BYTES_U96;
    if (bytes > 16*4096 || rows > 24) return 10;
    gemv_u96_word_t even[4096], odd[4096], act[1168];
    ap_uint<64> pt[16];
    float out[8192] = {};
    double expected[24] = {};
    for (auto &word : even) word = 0;
    for (auto &word : odd) word = 0;
    for (auto &word : act) word = 0;
    // Multiplication by five permutes all 16 physical pages.
    for (unsigned p = 0; p < 16; ++p) pt[p] = ((5*p+3)&15)*4096;
    const unsigned first_page = (offset + start*Q6K_BYTES_U96)/4096;
    for (unsigned b = 0; b < nb; ++b) {
        // Exact binary scales make extreme integer-width checks reproducible.
        const float ad = (b & 1) ? 0.25f : 0.5f;
        put(act, b*Q8K_BYTES_U96, (b & 1) ? 0x3e800000u : 0x3f000000u, 4);
        int values[256];
        for (unsigned g = 0; g < 16; ++g) {
            int sum = 0;
            for (unsigned j = 0; j < 16; ++j) {
                unsigned i = 16*g+j;
                values[i] = extreme ? -128 : int((i*37+b*19)&255)-128;
                put(act, b*Q8K_BYTES_U96+4+i, values[i]);
                sum += values[i];
            }
            put(act, b*Q8K_BYTES_U96+260+2*g, sum, 2);
        }
        for (unsigned r = 0; r < rows; ++r) {
            unsigned char w[Q6K_BYTES_U96] = {};
            // Includes +/- normal, +/- subnormal, zero, and largest finite fp16.
            const unsigned scales[] = {0x3400, 0xb400, 0x0001, 0x8001, 0x0000, 0x7bff};
            const double ds[] = {0.25, -0.25, 1.0/16777216.0, -1.0/16777216.0, 0, 65504};
            const unsigned di = r%6;
            w[208] = scales[di]&255;
            w[209] = scales[di]>>8;
            for (unsigned g = 0; g < 16; ++g) {
                // Alternate extremes across rows, so all-positive sums exercise
                // overflow without being hidden by cancellation between groups.
                const int s = extreme ? ((r&1) ? 127 : -128)
                                      : int((g*29+b*17+r*13)&255)-128;
                w[192+g] = static_cast<unsigned char>(s);
                for (unsigned j = 0; j < 16; ++j) {
                    const unsigned i = 16*g+j;
                    const unsigned code = extreme ? ((r&2) ? 63 : 0)
                                                  : (i*13+b*7+r*11)&63;
                    const unsigned half = i/128;
                    const unsigned quadrant = (i%128)/32;
                    const unsigned l = i%32;
                    w[half*64 + (quadrant%2)*32 + l] |= (code&15) << (4*(quadrant/2));
                    w[128+half*32+l] |= (code>>4) << (2*quadrant);
                    expected[r] += double(ad)*ds[di]*s*(int(code)-32)*values[i];
                }
            }
            for (unsigned i = 0; i < Q6K_BYTES_U96; ++i) {
                const unsigned pos = offset + (start+r*nb+b)*Q6K_BYTES_U96+i;
                const unsigned page = pos/4096;
                auto *memory = ((page-first_page)&1) ? odd : even;
                put(memory, pt[page].to_uint()+pos%4096, w[i]);
            }
        }
    }
    uint32_t status = 0;
    gemv_q2k_u96(pt, even, odd, act, out, offset, start|GEMV_Q6_START_FLAG,
                nb, rows, status);
    if (status != GEMV_STATUS_DONE_U96) return 11;
    for (unsigned r = 0; r < rows; ++r) {
        const double error = std::fabs(double(out[r])-expected[r]);
        if (!std::isfinite(out[r]) || error > 0.001 + 0.00002*std::fabs(expected[r])) {
            std::fprintf(stderr, "Q6 nb=%u rows=%u offset=%u start=%u row=%u: %.9g expected %.12g\n",
                         nb, rows, offset, start, r, out[r], expected[r]);
            return 12;
        }
    }
    std::printf("Q6_K PASS nb=%u rows=%u offset=%u start=%u extreme=%u\n",
                nb, rows, offset, start, unsigned(extreme));
    return 0;
}

static int check_control() {
    ap_uint<64> pt[16] = {};
    gemv_u96_word_t even[4096], odd[4096], act[1168];
    for (auto &word : even) word = 0;
    for (auto &word : odd) word = 0;
    for (auto &word : act) word = 0;
    float out[8192] = {};
    const uint32_t probes[] = {GEMV_Q3_PROBE, GEMV_DUAL_DMA_PROBE, GEMV_Q6_PROBE};
    const uint32_t signatures[] = {GEMV_Q3_SIGNATURE, GEMV_DUAL_DMA_SIGNATURE, GEMV_Q6_SIGNATURE};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t status = 0;
        gemv_q2k_u96(pt, even, odd, act, out, 0, probes[i], 0, 0, status);
        if (status != signatures[i]) return 13;
    }
    const unsigned nbs[] = {1, 0, GEMV_MAX_BLOCKS_U96+1, 1};
    const unsigned rows[] = {1, 1, 1, GEMV_MAX_ROWS_U96+1};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t status = 0;
        out[0] = 123.0f;
        gemv_q2k_u96(pt, even, odd, act, out, 0,
                    i == 0 ? GEMV_FORMAT_MASK : GEMV_Q6_START_FLAG,
                    nbs[i], rows[i], status);
        if (status != (GEMV_STATUS_DONE_U96|GEMV_STATUS_ERROR_U96) || out[0] != 123.0f) return 14;
    }
    return 0;
}

int main() {
    if (check_control()) return 4;
    if (check(false, false) || check(true, false) || check(true, false, true) ||
        check(false, true) || check(true, true) || check(true, true, true) ||
        check(true, false, false, true) || check(true, true, false, true)) return 1;
    for (int offset = 4000; offset < 4016; ++offset) {
        if (check(true, false, false, false, offset) ||
            check(true, true, false, false, offset)) return 2;
    }
    if (check(true, false, false, false, 3987, true) || check(true, true, false, false, 4059, true)) return 3;
    if (check_q6(1, 8, 0, 0) || check_q6(9, 8, 4003, 1) ||
        check_q6(64, 1, 79, 0) || check_q6(9, 8, 0, 0, true) ||
        check_q6(9, 24, 4059, 1) || check_q6(2, 8, 4095, 0)) return 5;
    for (unsigned offset = 4000; offset < 4016; ++offset) {
        if (check_q6(2, 8, offset, 1)) return 6;
    }
    // Re-enter old modes after Q6 to catch stale state between invocations.
    if (check(true, false) || check(true, true)) return 7;
    std::puts("Q2_K, Q3_K and Q6_K passed control, native arithmetic, alignment and multi-page tests.");
    return 0;
}
