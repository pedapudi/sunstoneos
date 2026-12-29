#include "activation.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

/* A table value has one sign bit, five exponent bits and fifteen fraction
 * bits. Round the binary32 magnitude up on ties and flush denormals. */
u32 activation_pack(float x)
{
    u32 word = bits(x);
    u32 sign = (word >> 31) << 20;
    u32 mag = (word & 0x7fffffffu) + 128;
    if (mag < (113u << 23)) return sign;
    if (mag >= (143u << 23)) return sign | 0xf7fff;
    return sign | ((mag >> 8) - (112u << 15));
}

float activation_unpack(u32 value)
{
    if (!(value & 0xfffff)) return 0;
    u32 word = ((value & 0xfffff) << 8) + (112u << 23);
    float x;
    memcpy(&x, &word, sizeof x);
    return value & 0x100000 ? -x : x;
}

/* exp(-x) for x >= 0, without a platform math library. Reduce to [0,1/2]
 * where the degree-14 Taylor remainder is at most 2^-15 / 15!. Beyond
 * 32 even the Q15-scaled exponential is below the table's normal range. */
double activation_decay(double x)
{
    if (x >= 32) return 0;
    unsigned shifts = 0;
    while (x > 0.5) {
        x *= 0.5;
        ++shifts;
    }
    double y = 1;
    for (int i = 14; i; --i) y = 1 - x * y / i;
    while (shifts--) y *= y;
    return y;
}

/* The index starts at 2 and wraps at the exponent sign bit. For half
 * input, Tanh uses odd symmetry and Sigmoid trades one exponent bit
 * for an extra fraction bit. Fixed inputs index raw signed codes. */
void activation_table(enum npu_op op, int input_fl, int output_fl, u32 table[ACT_WORDS])
{
    /* Trailing parameters of the signed, sigmoid and odd profiles. */
    int fixed = op == NPU_RELU || input_fl >= 0;
    table[1024] = bits(fixed ? 0x1p-21f : op == NPU_TANH ? 0x1p-53f : 0x1p-23f);
    table[1025] = !fixed && op == NPU_TANH ? bits(-1) >> 8 : 0;
    float scale = op == NPU_RELU || output_fl < 0 ? 1 : 1u << output_fl;
    table[1026] = op == NPU_SIGMOID ? bits(scale * 0.25f) >> 8 : table[1025];
    if (op == NPU_RELU) {
        /* Positive arguments already have the result's exponent and
         * fraction. Clamp the reserved exponent and flush denormals. */
        for (u32 i = 0; i < 512; ++i) {
            u32 grid = i ^ 256;
            table[i] = grid < 16 ? 0 : grid >= 31 * 16 ? 0xf7fff : grid << 11;
            table[i + 512] = 1u << 20;
        }
        return;
    }
    unsigned frac = fixed ? 4 : 5;
    unsigned half = !fixed && op == NPU_TANH ? 512 : 256;
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned j = (i ^ half) & (2 * half - 1);
        unsigned exponent = j >> frac;
        unsigned step = 1u << frac;
        double x = (double)(1u << exponent) * (step + j % step) /
                   (step * (!fixed && op == NPU_SIGMOID ? 128 : 32768));
        int neg = i >= 512;
        if (fixed) x /= 1u << input_fl;
        if (op == NPU_TANH) {
            double e = activation_decay(2 * x);
            table[i] = activation_pack(scale * (fixed && neg ? e - 1 : 1 - e) / (1 + e));
        } else if (op == NPU_SIGMOID) {
            double e = activation_decay(x);
            table[i] = activation_pack(scale * (neg ? e : 1) / (1 + e));
        } else {
            /* Like fused SiLU, round the exponential to binary32 and
             * flush tiny results before packing the fraction. */
            double e = (float)activation_decay(x);
            float y = scale * x * (neg ? e : 1) / (1 + e);
            table[i] = (u32)neg << 20 | (y < 0x1p-14f ? 0 : activation_pack(y));
        }
    }
    if (fixed) {
        /* The central segment joins the two knots at +/- 2^-15. */
        float span = activation_unpack(table[256]) - activation_unpack(table[768]);
        table[1026] = bits(span * 0x1p14f) >> 8;
    }
}

/* Use the byte as an address. (256 + byte) / 256 has biased exponent
 * 127. The grid uses two exponent bits and eight fraction bits, so
 * it selects knot (127 & 3) * 256 + byte without interpolation. */
enum { BYTE_GRID = 3 * 256 };

void activation_byte_program(u32 p[18])
{
    enum { IO, VALUE, SUM, OFFSET = 4, ARG, SCALE };
    enum { ADD = 1, MUL = 1, MOVE = 1, SETUP = 1u << 16, DELAY = 9 };
    p[0] = 0x08010e5b;
    p[1] = 0;
    sp_pair(p + 2, 1u << 16, 0);
    sp_pair(p + 6, DELAY | DELAY << 8, 0);
    sp_pair(p + 10, 1u << 10, 0);
    sp_pair(p + 14, sp_unit(MUL, ARG, SCALE, SUM) << 16 | sp_unit(ADD, SUM, OFFSET, IO),
            SETUP | sp_unit(MOVE, IO, VALUE, ARG));
}

static uint8_t sigmoid8(int i, struct npu_affine q, int sign)
{
    int offset = sign * 128;
    int x = (i ^ offset) - offset - q.zero;
    double e = activation_decay((double)(x < 0 ? -x : x) * q.scale);
    double y = 256 * (x < 0 ? e : 1) / (1 + e);
    /* Round once to nearest even before packing. Packing the real
     * value first can turn a near tie into an exact half code. */
    int code = (int)y;
    if (y - code > 0.5 || (y - code == 0.5 && (code & 1))) ++code;
    return (code > 255 ? 255 : code) ^ offset;
}

void activation_byte_table(u32 table[ACT_WORDS], const uint8_t *codes, struct npu_affine q, int sign)
{
    /* Both ports carry raw bytes. The knots include the signedness
     * and zero points, so the stream processor always indexes unsigned. */
    memset(table, 0, ACT_WORDS * sizeof *table);
    table[1024] = 0x22u << 24;
    for (int i = 0; i < 256; ++i)
        table[BYTE_GRID + i] = activation_pack(codes ? codes[i] : sigmoid8(i, q, sign));
}

void activation_byte_descriptor(u32 rows, u32 cols, u32 d[48])
{
    u32 plane = rows * cols, shape = rows << 19 | cols << 6;
    /* The same 640-byte tile as 320 halfwords, with seven bits per axis. */
    u32 tx = cols < 127 ? cols : 127, ty = rows < 640 / tx ? rows : 640 / tx;
    if (ty > 127) ty = 127;
    /* R4 holds 256 (its high exponent bit is in word 27), R6 holds
     * 1/256. The row and plane strides are bytes for both ports. */
    const u32 desc[48] = {
        [0]=0x80100046, [1]=shape, [2]=0xf8000000, [3]=shape,
        [4]=(ty<<25)|(tx<<18)|0x4001, [8]=(plane<<16)|0x1000,
        [15]=0x30000000, [16]=(plane<<16)|cols, [17]=cols,
        [18]=0x10000000, [19]=plane%64 ? 0x03ffffff : 0x0fffffff,
        [20]=0x38000000, [21]=0x03ffffff, [22]=0x20000, [23]=(bits(256)<<2)|2,
        [26]=(plane & 0xffff0000u)|(plane>>16), [27]=0x80015000, [28]=0x04000000,
        [29]=bits(0x1p-8f), [30]=0xff800000, [31]=0x8000, [35]=0x07ffffff
    };
    memcpy(d, desc, sizeof desc);
}

/* The transpose and unary pass exchange whole, disjoint SRAM planes.
 * Bypass the image cache and let the loader patch both ring ends. */
static int unary(u32 rows, u32 cols, u32 d[48])
{
    if (!sp_descriptor(SP_MUL, rows, cols, d, NULL)) return 0;
    u32 plane = 2 * rows * cols;
    if (plane % 256 || plane > (512 - 96) * 1024 / 2) return 0;
    d[2] = 31u << 27; /* Unit input scale, exponent 127. */
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[18] |= plane / 64;
    d[19] = d[21] = 0;
    d[20] = 3u << 27 | plane / 64;
    d[31] |= 15u << 11;
    d[32] = d[33] = d[36] = 0;
    d[35] = 0x07ffffff;
    return 1;
}

int activation_swish_lower(u32 rows, u32 cols, unsigned input_fl, unsigned output_fl,
                           u32 d[48], u32 table[ACT_WORDS])
{
    if (!table || input_fl > 15 || output_fl > 15 || !unary(rows, cols, d)) return 0;
    d[23] = 2; /* Signed lookup. */
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    activation_table(NPU_SWISH, input_fl, output_fl, table);
    return 1;
}

static u32 entry(const void *table, unsigned index)
{
    u32 word;
    memcpy(&word, (const unsigned char *)table + 4 * index, sizeof word);
    return word;
}

int activation_byte_decode(const void *table, uint8_t codes[256])
{
    for (int i = 0; i < 256; ++i) {
        float code = activation_unpack(entry(table, BYTE_GRID + i));
        if (!(code >= 0 && code <= 255)) return 0;
        codes[i] = (uint8_t)code;
    }
    return 1;
}

enum npu_op activation_kind(const void *table, int half, int input_fl)
{
    if (half) return entry(table, 1024) == bits(0x1p-53f) ? NPU_TANH : NPU_SIGMOID;
    if ((unsigned)input_fl > 15) return NPU_RELU;
    /* At x=-1 only ReLU is zero and only sigmoid is positive.
     * Of the two remaining functions, only Tanh is odd. */
    unsigned i = ((input_fl - 1u) * 16) & 511;
    float y = activation_unpack(entry(table, i + 512));
    if (!y) return NPU_RELU;
    if (y > 0) return NPU_SIGMOID;
    return -y == activation_unpack(entry(table, i)) ? NPU_TANH : NPU_SWISH;
}

int activation_swish_fractions(const void *table, unsigned *input_fl, unsigned *output_fl)
{
    if (!table || !input_fl || !output_fl) return 0;
    u32 profile = entry(table, 1024);
    if ((profile != bits(0x1p-21f) && profile != bits(0x1p-19f)) || entry(table, 1025)) return 0;
    /* The fused grid uses one extra exponent bit for the accumulator,
     * whose fractional bits combine input and weight fractions. */
    int fused = profile == bits(0x1p-19f);
    unsigned step = fused ? 8 : 16;
    /* Swish(x) / -Swish(-x) = exp(x). The first power of two at which
     * the ratio exceeds 2 represents x=1. The exponent grid starts at 2. */
    unsigned lo = 0, hi = fused ? 30 : 15;
    while (lo < hi) {
        unsigned k = (lo + hi) / 2, i = ((k - 1) * step) & 511;
        float a = activation_unpack(entry(table, i));
        float b = activation_unpack(entry(table, i + 512));
        if (a > -2 * b) hi = k;
        else lo = k + 1;
    }
    /* Swish(1) - Swish(-1) = 1. Recover its exponent after removing
     * the table's quantization error by rounding the significand. */
    unsigned i = ((lo - 1) * step) & 511;
    float one = activation_unpack(entry(table, i)) - activation_unpack(entry(table, i + 512));
    unsigned output = ((bits(one) + (1u << 22)) >> 23) - 127;
    if (output > 15) return 0;
    *input_fl = lo;
    *output_fl = output;
    return 1;
}

int activation_half_lower(u32 rows, u32 cols, u32 slot, u32 d[48], u32 p[18])
{
    if (!p || slot > 255 || !unary(rows, cols, d)) return 0;
    d[20] |= 1u << 29;
    d[27] |= slot << 4;
    d[29] = bits(INT16_MAX);
    d[30] = bits(INT16_MIN);
    sp_scale_program(p, slot);
    return 1;
}

int activation_residual_lower(u32 rows, u32 cols, int input_fl, int linear2_fl,
                              int sum_fl, u32 cache_base, int store_sram, u32 d[48])
{
    /* A half-scale projection has one extra fractional bit. Both
     * exponent fields stay in the 96..127 bin for these right shifts. */
    int64_t a = (int64_t)input_fl - sum_fl, b = (int64_t)linear2_fl + 1 - sum_fl;
    if (a < 0 || a > 31 || b < 0 || b > 31 ||
        !sp_descriptor(SP_MUL, rows, cols, d, NULL)) return 0;
    u32 plane = 2 * rows * cols, cache = d[14] - d[13];
    if (plane % 256 || cache_base % 256 || cache_base < 96 * 1024 + plane ||
        cache_base > 512 * 1024 - cache ||
        (store_sram && plane > 512 * 1024 - cache_base - cache)) return 0;
    d[2] = (31u - (u32)a) << 27;
    d[13] = cache_base;
    d[14] = cache_base + cache;
    if (store_sram) {
        d[18] |= plane / 64;
        d[19] = 1u << 26;
    }
    d[20] = 1u << 27; /* Pointwise addition. */
    d[23] = (127u - (u32)b) << 25;
    d[29] = bits((float)INT16_MAX / (1u << a));
    d[30] = bits((float)INT16_MIN / (1u << a));
    d[31] |= 8u << 11;
    d[33] = plane / 32;
    d[35] = 17u << 26;
    d[40] = bits(-0.0f);
    return 1;
}

int16_t activation_residual_evaluate(int input_fl, int linear2_fl, int sum_fl,
                                     int16_t input, int16_t linear2)
{
    u32 a = (u32)input_fl - (u32)sum_fl, b = (u32)linear2_fl + 1 - (u32)sum_fl;
    if (a > 31 || b > 31) return 0;
    return npu_output_code((float)input / (1u << a) + (float)linear2 / (1u << b));
}

int activation_evaluate(enum npu_op op, int output_fl, const u32 table[ACT_WORDS], uint16_t input, int16_t *out)
{
    if (op == NPU_RELU) {
        *out = input > INT16_MAX ? 0 : (int16_t)input;
        return 1;
    }
    unsigned neg = input >> 15;
    unsigned mag = input & 0x7fff;
    int fixed = table[1024] == bits(0x1p-21f);
    if (!fixed && mag >= 0x7c00) return 0;
    if (!fixed && op == NPU_SIGMOID && (mag < 0x2000 || mag >= 0x5c00)) {
        /* The central segment uses sigmoid(0) and its derivative.
         * Beyond the exponent grid the limits are zero and one. */
        float unit = output_fl < 0 ? 1 : 1u << output_fl;
        float y = mag < 0x2000 ? 0.5f + sp_half(input) * 0.25f : neg ? 0 : 1;
        *out = output_fl < 0 ? shader_narrow(y) : npu_output_code(unit * y);
        return 1;
    }
    if (!fixed && op == NPU_TANH && mag < 0x400) {
        /* Flush half subnormals as for Add. The simulator reverses zero's sign. */
        *out = neg || output_fl >= 0 ? 0 : INT16_MIN;
        return 1;
    }
    unsigned index, rem, step;
    if (fixed) {
        if (!input) {
            /* The midpoint of the two central knots. */
            *out = npu_output_code((activation_unpack(table[256]) +
                                    activation_unpack(table[768])) * 0.5f);
            return 1;
        }
        u32 word = bits(neg ? 65536 - input : input);
        index = ((word >> 19) & 511) | (neg << 9);
        step = 1u << 19;
        rem = word % step;
    } else {
        index = (mag >> 5) ^ 512;
        if (op == NPU_SIGMOID) index = (index & 511) | (neg << 9);
        step = 32;
        rem = mag % step;
    }
    /* Only half-input Tanh has one unsigned grid. */
    unsigned mask = !fixed && op == NPU_TANH ? 1023 : 511;
    unsigned next = ((index + 1) & mask) | (index & ~mask);
    float a = activation_unpack(table[index]), b = activation_unpack(table[next]);
    float value = a + (b - a) * ((float)rem / step);
    if (!fixed && op == NPU_TANH && neg) value = -value;
    *out = output_fl < 0 ? shader_narrow(value) : npu_output_code(value);
    return 1;
}
