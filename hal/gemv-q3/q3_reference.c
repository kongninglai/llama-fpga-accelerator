#include "q3_hal.h"
#include <math.h>
#include <string.h>
static unsigned u16(const unsigned char *p) { return p[0] | ((unsigned)p[1] << 8); }
static double half(const unsigned char *p) {
    unsigned h = u16(p), e = (h >> 10) & 31, m = h & 1023;
    double v = e == 0 ? ldexp((double)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexp((double)(1024+m), (int)e-25);
    return h & 32768 ? -v : v;
}
double q3_reference_row(const unsigned char *w, const unsigned char *y, unsigned nb, unsigned type) {
    double total = 0;
    for (unsigned b = 0; b < nb; b++, w += type == 6 ? 210 : type == 3 ? 110 : 84, y += 292) {
        float dy;
        memcpy(&dy, y, 4);
        if (type == 6) {
            double d6 = half(w + 208);
            for (unsigned i = 0; i < 256; ++i) {
                unsigned h = i/128, quadrant = (i%128)/32, l = i%32;
                unsigned low = (w[h*64+(quadrant%2)*32+l] >> (4*(quadrant/2))) & 15;
                unsigned high = (w[128+h*32+l] >> (2*quadrant)) & 3;
                int q = (int)(low | (high << 4)) - 32;
                total += (double)dy * d6 * (int8_t)w[192+i/16] * q * (int8_t)y[4+i];
            }
            continue;
        }
        double d = half(w + (type == 3 ? 108 : 80));
        double dm = type == 2 ? half(w + 82) : 0;
        for (unsigned g = 0; g < 16; g++) {
            int scale = type == 3 ? (int)(((w[96+g%8] >> (4*(g/8))) & 15) |
                      (((w[104+g%4] >> (2*(g/4))) & 3) << 4)) - 32 : w[g] & 15;
            int min = type == 2 ? w[g] >> 4 : 0;
            for (unsigned j = 0; j < 16; j++) {
                unsigned lane = (g % 2)*16 + j;
                unsigned pos = (type == 3 ? 32 : 16) + (g/8)*32 + lane;
                int q = (w[pos] >> (2*((g%8)/2))) & 3;
                if (type == 3 && !(w[lane] & (1u << (g/2)))) q -= 4;
                int a = (int8_t)y[4+16*g+j];
                total += (double)dy * a * (d*scale*q - dm*min);
            }
        }
    }
    return total;
}
static uint32_t next(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }
void q3_fill_weights(unsigned char *w, unsigned blocks, unsigned type, uint32_t seed) {
    unsigned stride = type == 6 ? 210 : type == 3 ? 110 : 84;
    for (unsigned b = 0; b < blocks; b++, w += stride) {
        for (unsigned i = 0; i < stride; i++) w[i] = next(&seed) >> 24;
        /* Finite exactly representable scales, including negative Q3 scales. */
        w[stride-2] = 0; w[stride-1] = type != 2 && (b & 1) ? 0xa4 : 0x24;
        if (type == 2) { w[80] = 0; w[81] = 0x28; }
    }
}
void q3_fill_activation(unsigned char *y, unsigned nb, uint32_t seed) {
    for (unsigned b = 0; b < nb; b++, y += 292) {
        float d = 0.03125f;
        memcpy(y, &d, 4);
        for (unsigned g = 0; g < 16; g++) {
            int sum = 0;
            for (unsigned j = 0; j < 16; j++) {
                int8_t q = (int8_t)(next(&seed) >> 24);
                y[4+16*g+j] = (unsigned char)q; sum += q;
            }
            y[260+2*g] = sum & 255; y[261+2*g] = ((unsigned)sum >> 8) & 255;
        }
    }
}
