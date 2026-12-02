// Ultra96-V2 native Q2_K, Q3_K and Q6_K x Q8_K decode GEMV.
// Weights remain in pinned model pages. page_table contains 64-bit DMA bases
// for those 4 KiB pages; activation/output use tiny coherent buffers.
#include "gemv_q2k_u96.h"
#include <hls_stream.h>
#include <string.h>

typedef ap_uint<512> activation_chunk_t; // 4 groups Ãƒâ€” 16 signed bytes

static float bits_float(ap_uint<32> v) {
#pragma HLS INLINE
    uint32_t u=v.to_uint(); float f; memcpy(&f,&u,4); return f;
}
static float half_float(ap_uint<16> h) {
#pragma HLS INLINE
    uint32_t v=h, s=(v&0x8000)<<16, e=(v>>10)&31, m=v&1023, b;
    if (!e) { if (!m) b=s; else { uint32_t p=0; for(int i=0;i<10;i++) {
#pragma HLS UNROLL
        if(m&(1u<<i)) p=i; } b=s|((103+p)<<23)|(((m<<(10-p))&1023)<<13); } }
    else b=s|((e==31?255:e+112)<<23)|(m<<13);
    float f; memcpy(&f,&b,4); return f;
}
static void read_activation(const gemv_u96_word_t *activation, unsigned beats,
                            hls::stream<gemv_u96_word_t> &data) {
#pragma HLS INLINE off
    for (unsigned i = 0; i < beats; ++i) {
#pragma HLS PIPELINE II=1
        data.write(activation[i]);
    }
}

static void cache_activation(hls::stream<gemv_u96_word_t> &data, unsigned beats,
                             gemv_u96_word_t *cache) {
#pragma HLS INLINE off
    for (unsigned i = 0; i < beats; ++i) {
#pragma HLS PIPELINE II=1
        cache[i] = data.read();
    }
    cache[beats] = 0;
}

static void load_activation(const gemv_u96_word_t *activation, unsigned beats,
                            gemv_u96_word_t *cache) {
#pragma HLS INLINE off
#pragma HLS DATAFLOW
    hls::stream<gemv_u96_word_t> data("activation_read_stage");
#pragma HLS STREAM variable=data depth=32
#pragma HLS BIND_STORAGE variable=data type=fifo impl=bram
    read_activation(activation, beats, data);
    cache_activation(data, beats, cache);
}

// Keep the AXI read path separate from the window mux. A single BRAM read
// per cycle loads each small window in a fixed shift register.
template<unsigned Bytes>
static ap_uint<8 * Bytes> activation_window(const gemv_u96_word_t *cache,
                                           unsigned offset) {
#pragma HLS INLINE off
    constexpr unsigned bits = 8 * Bytes;
    constexpr unsigned beats = (Bytes + 12 + 15) / 16;
    ap_uint<128 * beats> window = 0;
    for (unsigned i = 0; i < beats; ++i) {
#pragma HLS PIPELINE II=1
        window >>= 128;
        window.range(128 * beats - 1, 128 * (beats - 1)) = cache[(offset >> 4) + i];
    }
    switch ((offset >> 2) & 3) {
        case 0: return window.range(bits - 1, 0);
        case 1: return window.range(bits + 31, 32);
        case 2: return window.range(bits + 63, 64);
        default: return window.range(bits + 95, 96);
    }
}
// Each master reads alternating logical pages. The merge restores byte order.
static void fetch_pages(const ap_uint<64> *pt, unsigned first_page, unsigned pages,
                        hls::stream<ap_uint<64>> &even, hls::stream<ap_uint<64>> &odd) {
#pragma HLS INLINE off
    for (unsigned p = 0; p < pages; ++p) {
#pragma HLS PIPELINE II=1
        const auto address = pt[first_page + p];
        if (p & 1) odd.write(address);
        else even.write(address);
    }
}

template<unsigned Lane>
static void fetch_weights(const gemv_u96_word_t *memory, unsigned first, unsigned beats,
                          unsigned pages, hls::stream<ap_uint<64>> &addresses,
                          hls::stream<gemv_u96_word_t> &words) {
#pragma HLS INLINE off
    for (unsigned p = Lane; p < pages; p += 2) {
        const unsigned skip = p == 0 ? first : 0;
        const unsigned end = p + 1 == pages ? ((first + beats - 1) & 255) + 1 : 256;
        const uint64_t base = (addresses.read().to_uint64() >> 4) + skip;
        const unsigned count = end - skip;
        for (unsigned i = 0; i < count; ++i) {
#pragma HLS PIPELINE II=1
#pragma HLS LOOP_TRIPCOUNT min=1 max=256
            words.write(memory[base + i]);
        }
    }
}

static void merge_weight_pages(hls::stream<gemv_u96_word_t> &even,
                               hls::stream<gemv_u96_word_t> &odd,
                               unsigned first, unsigned beats,
                               hls::stream<gemv_u96_word_t> &merged) {
#pragma HLS INLINE off
    ap_uint<9> position = first;
    for (unsigned i = 0; i < beats; ++i) {
#pragma HLS PIPELINE II=1
        merged.write(position[8] ? odd.read() : even.read());
        ++position;
    }
}

// Remove the job's initial byte offset once, independently of block framing.
static void align_weight_beats(hls::stream<gemv_u96_word_t> &raw,
                               unsigned skip, unsigned raw_beats, unsigned aligned_beats,
                               hls::stream<gemv_u96_word_t> &aligned) {
#pragma HLS INLINE off
    gemv_u96_word_t previous = skip ? raw.read() : gemv_u96_word_t(0);
    for (unsigned i = 0; i < aligned_beats; ++i) {
#pragma HLS PIPELINE II=1
        if (skip == 0) {
            aligned.write(raw.read());
        } else {
            const gemv_u96_word_t next = i + 1 < raw_beats ? raw.read() : gemv_u96_word_t(0);
            ap_uint<256> pair;
            pair.range(127, 0) = previous;
            pair.range(255, 128) = next;
            aligned.write(gemv_u96_word_t(pair >> (8 * skip)));
            previous = next;
        }
    }
}

template<unsigned BlockBytes>
struct WeightFrame {
    static constexpr unsigned bits = 128 * ((BlockBytes + 15) / 16 + 1);
    ap_uint<bits> window;
    ap_uint<3> tail_words;
};

// Only a fixed 128-bit shift feeds back. The block alignment mux runs
// downstream of the frame FIFO and cannot delay the next incoming beat.
template<unsigned BlockBytes>
static void collect_frames(hls::stream<gemv_u96_word_t> &aligned, unsigned aligned_beats,
                           hls::stream<WeightFrame<BlockBytes>> &frames) {
#pragma HLS INLINE off
    constexpr unsigned bits = WeightFrame<BlockBytes>::bits;
    ap_uint<bits> window = 0;
    // Q6 needs up to 224 bytes before consuming a 210-byte block.
    ap_uint<(BlockBytes > 112 ? 8 : 7)> available = 0;
    for (unsigned i = 0; i < aligned_beats; ++i) {
#pragma HLS PIPELINE II=1
        window >>= 128;
        window.range(bits - 1, bits - 128) = aligned.read();
        available += 16;
        if (available >= BlockBytes) {
            available -= BlockBytes;
            frames.write({window, ap_uint<3>(available >> 1)});
        }
    }
}

template<unsigned BlockBytes>
static void slice_frames(hls::stream<WeightFrame<BlockBytes>> &frames, unsigned blocks,
                         hls::stream<ap_uint<8 * BlockBytes>> &records) {
#pragma HLS INLINE off
    constexpr unsigned bits = WeightFrame<BlockBytes>::bits;
    constexpr unsigned payload = 8 * BlockBytes;
    for (unsigned i = 0; i < blocks; ++i) {
#pragma HLS PIPELINE II=1
        const auto frame = frames.read();
        ap_uint<payload> record;
        switch (frame.tail_words.to_uint()) {
            case 0: record = frame.window.range(bits - 1, bits - payload); break;
            case 1: record = frame.window.range(bits - 17, bits - payload - 16); break;
            case 2: record = frame.window.range(bits - 33, bits - payload - 32); break;
            case 3: record = frame.window.range(bits - 49, bits - payload - 48); break;
            case 4: record = frame.window.range(bits - 65, bits - payload - 64); break;
            case 5: record = frame.window.range(bits - 81, bits - payload - 80); break;
            case 6: record = frame.window.range(bits - 97, bits - payload - 96); break;
            default: record = frame.window.range(bits - 113, bits - payload - 112); break;
        }
        records.write(record);
    }
}
template<bool SignedWeights, int Lane>
static ap_int<15> dot_group(ap_uint<128> q, ap_uint<128> high,
                            activation_chunk_t activation) {
#pragma HLS INLINE
    ap_int<11> products[16];
    ap_int<12> pairs[8];
    ap_int<13> quads[4];
    ap_int<14> halves[2];
#pragma HLS ARRAY_PARTITION variable=products complete
#pragma HLS ARRAY_PARTITION variable=pairs complete
#pragma HLS ARRAY_PARTITION variable=quads complete
#pragma HLS ARRAY_PARTITION variable=halves complete
    for (unsigned i = 0; i < 16; ++i) {
#pragma HLS UNROLL
        ap_int<3> weight;
        weight.range(1, 0) = q.range(8 * i + 1, 8 * i);
        weight[2] = SignedWeights && !high[8 * i];
        const unsigned act_bit = 8 * (16 * Lane + i);
        const ap_int<8> value = activation.range(act_bit + 7, act_bit);
        products[i] = weight * value;
    }
    for (unsigned i = 0; i < 8; ++i) {
#pragma HLS UNROLL
        pairs[i] = ap_int<12>(products[2 * i]) + products[2 * i + 1];
    }
    for (unsigned i = 0; i < 4; ++i) {
#pragma HLS UNROLL
        quads[i] = ap_int<13>(pairs[2 * i]) + pairs[2 * i + 1];
    }
    for (unsigned i = 0; i < 2; ++i) {
#pragma HLS UNROLL
        halves[i] = ap_int<14>(quads[2 * i]) + quads[2 * i + 1];
    }
    return ap_int<15>(halves[0]) + halves[1];
}

template<int Lane>
static ap_int<15> dot16(ap_uint<672> w, activation_chunk_t y, int base) {
#pragma HLS INLINE
    const int group = base + Lane;
    const int shift = ((group >> 1) & 3) * 2;
    // One 16-byte weight lane per dot. Extract each element with fixed slices.
    constexpr unsigned lo = 8 * (16 + (Lane % 2) * 16);
    constexpr unsigned hi = lo + 256;
    const ap_uint<128> first = w.range(lo + 127, lo);
    const ap_uint<128> second = w.range(hi + 127, hi);
    const ap_uint<128> shifted = (group & 8 ? second : first) >> shift;
    return dot_group<false, Lane>(shifted, 0, y);
}

struct IntegerTerms { int dot, minimum; };
struct BlockTerms {
    int dot, minimum;
    ap_uint<16> scale, min_scale;
    float activation_scale;
};

template<int Lane>
static IntegerTerms group_terms(ap_uint<672> w, activation_chunk_t y, int base,
                                int ysum) {
#pragma HLS INLINE
    const int g = base + Lane;
    const ap_uint<8> scale_min = w.range(8*g+7, 8*g);
    const unsigned sm = scale_min.to_uint();
    return {int(sm & 15) * dot16<Lane>(w, y, base).to_int(), int(sm >> 4) * ysum};
}

template<int Lane>
static IntegerTerms group_terms(ap_uint<880> w, activation_chunk_t y, int base,
                                int) {
#pragma HLS INLINE
    const unsigned g = base + Lane;
    const unsigned shift = 2 * ((g >> 1) & 3);
    constexpr unsigned quant_lo = 8 * (32 + 16 * (Lane % 2));
    constexpr unsigned quant_hi = quant_lo + 256;
    constexpr unsigned mask_lo = 128 * (Lane % 2);
    const ap_uint<128> first = w.range(quant_lo + 127, quant_lo);
    const ap_uint<128> second = w.range(quant_hi + 127, quant_hi);
    const ap_uint<128> mask = w.range(mask_lo + 127, mask_lo);
    const ap_uint<128> qs = (g & 8 ? second : first) >> shift;
    const ap_uint<128> high = mask >> (g >> 1);
    const unsigned scale_lo = 8 * (96 + (g & 7)) + 4 * (g >> 3);
    const unsigned scale_hi = 8 * (104 + (g & 3)) + 2 * (g >> 2);
    const ap_uint<4> low_scale = w.range(scale_lo + 3, scale_lo);
    const ap_uint<2> high_scale = w.range(scale_hi + 1, scale_hi);
    const int scale = int(low_scale) + 16 * int(high_scale) - 32;
    return {scale * dot_group<true, Lane>(qs, high, y).to_int(), 0};
}

template<unsigned BlockBytes>
static void dot_blocks(hls::stream<ap_uint<8 * BlockBytes> > &records,
                       const activation_chunk_t yq[GEMV_MAX_BLOCKS_U96 * 4],
                       const float yd[GEMV_MAX_BLOCKS_U96],
                       const ap_uint<64> ys[GEMV_MAX_BLOCKS_U96 * 4],
                       unsigned nb, unsigned blocks, hls::stream<BlockTerms> &terms) {
#pragma HLS INLINE off
    ap_uint<8 * BlockBytes> w = 0;
    unsigned chunk = 0, b = 0;
    int dot = 0, minimum = 0;
    for (unsigned i = 0; i < 4 * blocks; ++i) {
#pragma HLS PIPELINE II=1
        if (chunk == 0) w = records.read();
        const int base = 4 * chunk;
        const unsigned tile = 4 * b + chunk;
        const activation_chunk_t quants = yq[tile];
        const ap_uint<64> sums = ys[tile];
        const ap_int<16> s0 = sums.range(15, 0), s1 = sums.range(31, 16);
        const ap_int<16> s2 = sums.range(47, 32), s3 = sums.range(63, 48);
        const IntegerTerms t0 = group_terms<0>(w, quants, base, s0.to_int());
        const IntegerTerms t1 = group_terms<1>(w, quants, base, s1.to_int());
        const IntegerTerms t2 = group_terms<2>(w, quants, base, s2.to_int());
        const IntegerTerms t3 = group_terms<3>(w, quants, base, s3.to_int());
        dot = (chunk == 0 ? 0 : dot) + ((t0.dot + t1.dot) + (t2.dot + t3.dot));
        minimum = (chunk == 0 ? 0 : minimum)
                  + ((t0.minimum + t1.minimum) + (t2.minimum + t3.minimum));
        if (chunk == 3) {
            constexpr bool q3 = BlockBytes == Q3K_BYTES_U96;
            const unsigned scale_bit = q3 ? 864 : 640;
            const ap_uint<16> scale = w.range(scale_bit + 15, scale_bit);
            const ap_uint<16> min_scale = q3 ? ap_uint<16>(0) : ap_uint<16>(w.range(671, 656));
            terms.write({dot, minimum, scale, min_scale, yd[b]});
            b = b + 1 == nb ? 0 : b + 1;
        }
        chunk = (chunk + 1) & 3;
    }
}

// Native Q6 decoder, two 16-element groups per cycle. Each template lane
// owns 16 multipliers; the eight group pairs reuse these same 32 multipliers.
template<int Lane>
static ap_int<26> q6_group(ap_uint<1680> w, ap_uint<256> activation,
                           unsigned pair) {
#pragma HLS INLINE
    // GGML layout: ql[128], qh[64], int8 scales[16], fp16 d.
    // Each 128-element half comprises four 32-element quadrants.
    constexpr unsigned lane_bit = 128 * Lane;
    const ap_uint<128> l0 = w.range(lane_bit + 127, lane_bit);
    const ap_uint<128> l1 = w.range(lane_bit + 383, lane_bit + 256);
    const ap_uint<128> l2 = w.range(lane_bit + 639, lane_bit + 512);
    const ap_uint<128> l3 = w.range(lane_bit + 895, lane_bit + 768);
    const ap_uint<128> h0 = w.range(lane_bit + 1151, lane_bit + 1024);
    const ap_uint<128> h1 = w.range(lane_bit + 1407, lane_bit + 1280);
    const ap_uint<128> low = (pair & 4) ? ((pair & 1) ? l3 : l2)
                                                     : ((pair & 1) ? l1 : l0);
    const ap_uint<128> high = (pair & 4) ? h1 : h0;
    const unsigned low_shift = (pair & 2) ? 4 : 0;
    const unsigned high_shift = 2 * (pair & 3);
    ap_int<14> products[16];
    ap_int<15> pairs[8];
    ap_int<16> quads[4];
    ap_int<17> halves[2];
#pragma HLS ARRAY_PARTITION variable=products complete
#pragma HLS ARRAY_PARTITION variable=pairs complete
#pragma HLS ARRAY_PARTITION variable=quads complete
#pragma HLS ARRAY_PARTITION variable=halves complete
    for (unsigned i = 0; i < 16; ++i) {
#pragma HLS UNROLL
        const ap_uint<8> lb = low.range(8*i+7, 8*i);
        const ap_uint<8> hb = high.range(8*i+7, 8*i);
        ap_uint<6> code = ((lb >> low_shift) & 15) | (((hb >> high_shift) & 3) << 4);
        // Subtracting 32 in six-bit two's complement flips the sign bit.
        code[5] = !code[5];
        const ap_int<6> weight = code;
        const ap_int<8> value = activation.range(8*(16*Lane+i)+7, 8*(16*Lane+i));
        ap_int<14> product;
#pragma HLS BIND_OP variable=product op=mul impl=dsp
        product = weight * value;
        products[i] = product;
    }
    for (unsigned i = 0; i < 8; ++i) {
#pragma HLS UNROLL
        pairs[i] = ap_int<15>(products[2*i]) + products[2*i+1];
    }
    for (unsigned i = 0; i < 4; ++i) {
#pragma HLS UNROLL
        quads[i] = ap_int<16>(pairs[2*i]) + pairs[2*i+1];
    }
    for (unsigned i = 0; i < 2; ++i) {
#pragma HLS UNROLL
        halves[i] = ap_int<17>(quads[2*i]) + quads[2*i+1];
    }
    const ap_int<18> dot = ap_int<18>(halves[0]) + halves[1];
    const unsigned scale_bit = 8 * (192 + 2*pair + Lane);
    const ap_int<8> scale = w.range(scale_bit+7, scale_bit);
    ap_int<26> scaled;
#pragma HLS BIND_OP variable=scaled op=mul impl=dsp
    scaled = dot * scale;
    return scaled;
}

template<>
void dot_blocks<Q6K_BYTES_U96>(hls::stream<ap_uint<1680>> &records,
                       const activation_chunk_t yq[GEMV_MAX_BLOCKS_U96 * 4],
                       const float yd[GEMV_MAX_BLOCKS_U96],
                       const ap_uint<64> ys[GEMV_MAX_BLOCKS_U96 * 4],
                       unsigned nb, unsigned blocks, hls::stream<BlockTerms> &terms) {
#pragma HLS INLINE off
    (void)ys; // Q6 has no minimum-offset correction.
    ap_uint<1680> w = 0;
    unsigned pair = 0, b = 0;
    int dot = 0;
    for (unsigned i = 0; i < 8 * blocks; ++i) {
#pragma HLS PIPELINE II=1
        if (pair == 0) w = records.read();
        const activation_chunk_t chunk = yq[4*b + (pair >> 1)];
        const ap_uint<256> activation = (pair & 1) ? ap_uint<256>(chunk.range(511, 256))
                                                  : ap_uint<256>(chunk.range(255, 0));
        const ap_int<26> t0 = q6_group<0>(w, activation, pair);
        const ap_int<26> t1 = q6_group<1>(w, activation, pair);
        // Full block worst magnitude <= 256*32*128*128 = 2^27.
        dot = (pair == 0 ? 0 : dot) + (ap_int<27>(t0) + t1).to_int();
        if (pair == 7) {
            const ap_uint<16> scale = w.range(1679, 1664);
            terms.write({dot, 0, scale, ap_uint<16>(0), yd[b]});
            b = b + 1 == nb ? 0 : b + 1;
        }
        pair = (pair + 1) & 7;
    }
}

template<bool HasMinimum>
static void scale_blocks(hls::stream<BlockTerms> &terms, unsigned blocks,
                         hls::stream<float> &contributions) {
#pragma HLS INLINE off
    for (unsigned i = 0; i < blocks; ++i) {
#pragma HLS PIPELINE II=1
        const BlockTerms t = terms.read();
        const float d = t.activation_scale * half_float(t.scale);
        float value = d * t.dot;
        if (HasMinimum) {
            const float m = t.activation_scale * half_float(t.min_scale);
            value -= m * t.minimum;
        }
        contributions.write(value);
    }
}

static void sum_rows(hls::stream<float> &contributions, unsigned nb,
                     unsigned blocks, float *output) {
#pragma HLS INLINE off
    float acc[8] = {};
#pragma HLS ARRAY_PARTITION variable=acc complete
    unsigned row = 0, b = 0;
    for (unsigned i = 0; i < blocks; ++i) {
#pragma HLS PIPELINE II=1
        const float value = contributions.read();
        const float next = value + (b < 8 ? 0.0f : acc[7]);
        for (int lane = 7; lane > 0; --lane) {
#pragma HLS UNROLL
            acc[lane] = b == 0 ? 0.0f : acc[lane-1];
        }
        acc[0] = next;
        if (b + 1 == nb) {
            output[row++] = ((acc[0]+acc[1])+(acc[2]+acc[3]))+((acc[4]+acc[5])+(acc[6]+acc[7]));
            b = 0;
        } else {
            ++b;
        }
    }
}

template<unsigned BlockBytes>
static void stream_gemv(const ap_uint<64> *pt, const gemv_u96_word_t *weight_memory,
                        const gemv_u96_word_t *weight_memory_odd,
                        uint64_t offset, unsigned skip, unsigned beats, unsigned blocks,
                        const activation_chunk_t yq[GEMV_MAX_BLOCKS_U96 * 4],
                        const float yd[GEMV_MAX_BLOCKS_U96],
                        const ap_uint<64> ys[GEMV_MAX_BLOCKS_U96 * 4],
                        unsigned nb, float *output) {
#pragma HLS INLINE off
#pragma HLS DATAFLOW
    hls::stream<ap_uint<64>> even_addresses("even_page_addresses"), odd_addresses("odd_page_addresses");
    hls::stream<gemv_u96_word_t> even_words("even_weight_beats"), odd_words("odd_weight_beats");
    hls::stream<gemv_u96_word_t> words("weight_beats");
    hls::stream<gemv_u96_word_t> aligned("aligned_weight_beats");
    hls::stream<WeightFrame<BlockBytes>> frames("weight_frames");
    hls::stream<ap_uint<8 * BlockBytes> > records("weight_records");
    hls::stream<BlockTerms> terms("integer_terms");
    hls::stream<float> contributions("contributions");
#pragma HLS STREAM variable=words depth=128
#pragma HLS STREAM variable=aligned depth=16
#pragma HLS STREAM variable=frames depth=2
#pragma HLS STREAM variable=even_addresses depth=16
#pragma HLS STREAM variable=odd_addresses depth=16
#pragma HLS STREAM variable=even_words depth=256
#pragma HLS STREAM variable=odd_words depth=256
#pragma HLS BIND_STORAGE variable=even_words type=fifo impl=bram
#pragma HLS BIND_STORAGE variable=odd_words type=fifo impl=bram
#pragma HLS STREAM variable=records depth=8
#pragma HLS STREAM variable=terms depth=8
#pragma HLS STREAM variable=contributions depth=16
    const unsigned first_beat = (offset & 4095) >> 4;
    const unsigned pages = (first_beat + beats + 255) >> 8;
    const unsigned aligned_beats = (blocks * BlockBytes + 15) / 16;
    fetch_pages(pt, offset >> 12, pages, even_addresses, odd_addresses);
    fetch_weights<0>(weight_memory, first_beat, beats, pages, even_addresses, even_words);
    fetch_weights<1>(weight_memory_odd, first_beat, beats, pages, odd_addresses, odd_words);
    merge_weight_pages(even_words, odd_words, first_beat, beats, words);
    align_weight_beats(words, skip, beats, aligned_beats, aligned);
    collect_frames<BlockBytes>(aligned, aligned_beats, frames);
    slice_frames<BlockBytes>(frames, blocks, records);
    dot_blocks<BlockBytes>(records, yq, yd, ys, nb, blocks, terms);
    scale_blocks<BlockBytes == Q2K_BYTES_U96>(terms, blocks, contributions);
    sum_rows(contributions, nb, blocks, output);
}

extern "C" void gemv_q2k_u96(const ap_uint<64> *page_table,
    const gemv_u96_word_t *weight_memory, const gemv_u96_word_t *weight_memory_odd,
    const gemv_u96_word_t *activation, float *output,
    uint32_t weight_offset, uint32_t start_block, uint32_t nb, uint32_t rows, uint32_t &status) {
#pragma HLS INTERFACE m_axi port=page_table offset=slave bundle=gmem2 depth=16 max_read_burst_length=32 num_read_outstanding=4 max_write_burst_length=2 num_write_outstanding=1
#pragma HLS INTERFACE m_axi port=weight_memory offset=slave bundle=gmem0 depth=4096 max_read_burst_length=256 num_read_outstanding=16 max_write_burst_length=2 num_write_outstanding=1
#pragma HLS INTERFACE m_axi port=weight_memory_odd offset=slave bundle=gmem3 depth=4096 max_read_burst_length=256 num_read_outstanding=16 max_write_burst_length=2 num_write_outstanding=1
#pragma HLS INTERFACE m_axi port=activation offset=slave bundle=gmem1 depth=1168 max_read_burst_length=64 max_write_burst_length=64 num_read_outstanding=16 num_write_outstanding=8
#pragma HLS INTERFACE m_axi port=output offset=slave bundle=gmem1 depth=8192 max_read_burst_length=64 max_write_burst_length=64 num_read_outstanding=16 num_write_outstanding=8
#pragma HLS INTERFACE s_axilite port=return bundle=CTRL
#pragma HLS INTERFACE s_axilite port=page_table bundle=CTRL offset=0x10
#pragma HLS INTERFACE s_axilite port=activation bundle=CTRL offset=0x20
#pragma HLS INTERFACE s_axilite port=output bundle=CTRL offset=0x30
#pragma HLS INTERFACE s_axilite port=weight_offset bundle=CTRL offset=0x40
#pragma HLS INTERFACE s_axilite port=start_block bundle=CTRL offset=0x50
#pragma HLS INTERFACE s_axilite port=nb bundle=CTRL offset=0x60
#pragma HLS INTERFACE s_axilite port=rows bundle=CTRL offset=0x70
#pragma HLS INTERFACE s_axilite port=status bundle=CTRL offset=0x80
#pragma HLS INTERFACE s_axilite port=weight_memory bundle=CTRL offset=0x90
#pragma HLS INTERFACE s_axilite port=weight_memory_odd bundle=CTRL offset=0xa0
    if (!nb && !rows && start_block == GEMV_Q6_PROBE) {
        status = GEMV_Q6_SIGNATURE;
        return;
    }
    if (!nb && !rows && start_block == GEMV_DUAL_DMA_PROBE) {
        status = GEMV_DUAL_DMA_SIGNATURE;
        return;
    }
    if (!nb && !rows && start_block == GEMV_Q3_PROBE) {
        status = GEMV_Q3_SIGNATURE;
        return;
    }
    if (!nb || nb>GEMV_MAX_BLOCKS_U96 || rows>GEMV_MAX_ROWS_U96 ||
        (start_block & GEMV_FORMAT_MASK) == GEMV_FORMAT_MASK) {
        status=GEMV_STATUS_DONE_U96|GEMV_STATUS_ERROR_U96; return;
    }
    activation_chunk_t yq[GEMV_MAX_BLOCKS_U96 * 4];
    float yd[GEMV_MAX_BLOCKS_U96];
    ap_uint<64> ys[GEMV_MAX_BLOCKS_U96 * 4];
#pragma HLS BIND_STORAGE variable=yq type=ram_2p impl=bram latency=2
#pragma HLS BIND_STORAGE variable=ys type=ram_2p impl=bram latency=2
    // A window can speculatively read one trailing beat that its selected
    // slice never uses. Keep that beat local, outside the DMA payload.
    gemv_u96_word_t cached_activation[1169];
#pragma HLS BIND_STORAGE variable=cached_activation type=ram_2p impl=bram latency=2
    const unsigned activation_beats = (nb * Q8K_BYTES_U96 + 15) / 16;
    load_activation(activation, activation_beats, cached_activation);
    for (unsigned b = 0; b < nb; ++b) {
        const unsigned offset = b * Q8K_BYTES_U96;
        yd[b] = bits_float(activation_window<4>(cached_activation, offset));
        for (unsigned chunk = 0; chunk < 4; ++chunk) {
            yq[4 * b + chunk] = activation_window<64>(cached_activation,
                                                      offset + 4 + 64 * chunk);
        }
        const ap_uint<256> sums = activation_window<32>(cached_activation, offset + 260);
        for (unsigned chunk = 0; chunk < 4; ++chunk) {
#pragma HLS PIPELINE II=1
            ys[4 * b + chunk] = sums.range(64 * chunk + 63, 64 * chunk);
        }
    }
    if (rows) {
        const bool q3 = (start_block & GEMV_Q3_START_FLAG) != 0;
        const bool q6 = (start_block & GEMV_Q6_START_FLAG) != 0;
        const unsigned stride = q6 ? Q6K_BYTES_U96 : q3 ? Q3K_BYTES_U96 : Q2K_BYTES_U96;
        const uint64_t offset = weight_offset + (uint64_t)(start_block & GEMV_BLOCK_INDEX_MASK) * stride;
        const unsigned blocks = nb * rows;
        const unsigned skip = offset & 15;
        const unsigned beats = (skip + blocks * stride + 15) / 16;
        if (q6) {
            stream_gemv<Q6K_BYTES_U96>(page_table, weight_memory, weight_memory_odd, offset, skip, beats,
                                      blocks, yq, yd, ys, nb, output);
        } else if (q3) {
            stream_gemv<Q3K_BYTES_U96>(page_table, weight_memory, weight_memory_odd, offset, skip, beats,
                                      blocks, yq, yd, ys, nb, output);
        } else {
            stream_gemv<Q2K_BYTES_U96>(page_table, weight_memory, weight_memory_odd, offset, skip, beats,
                                      blocks, yq, yd, ys, nb, output);
        }
    }
    status=GEMV_STATUS_DONE_U96;
}
