#include "npucc.h"
#include "requantize.h"
#include "sh_eval.h"
#include <math.h>
#include <string.h>

static int run(const uint32_t *code, size_t instructions, const uint32_t *state, size_t words,
               const struct sh_view *views, size_t count, uint64_t budget)
{
    return sh_run(code, instructions, state, words, views, count, &budget);
}

/* Fold pairs of six-pixel rows into twelve columns. Each group shares
 * two input channels between two filters, with bias after accumulation. */
static int projection(void)
{
    struct npu_spatial s = {2,4,4,6,4,4,6,1,1,1,1,1,1,0,0,2,SP_FILTER_BIAS};
    uint32_t code[64*4], state[SP_STATE_WORDS(1)];
    unsigned count = shader_spatial(s, code, state)/16;
    float x[2*4*24], y[2*4*24];
    float w[] = {1,0x1.000002p0f, 2,-3, -1,4, 0.5f,1, 0,1,2,3};
    for (int i = 0; i < 2*4*24; ++i) x[i] = i-60;
    memset(y, 0xff, sizeof y);
    /* A fused multiply-add would leave a nonzero residual. */
    x[0] = -1;
    x[24] = 0x1.fffffcp-1f;
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)x, sizeof x, 0},
        {2, 0x90000000, (uint8_t *)w, sizeof w, 0},
        {4, 0xa0000000, (uint8_t *)y, sizeof y, 1}
    };
    uint64_t budget = 4*2*4*2*count;
    if (!run(code, count, state, SP_STATE_WORDS(1), views, 3, budget)) return 0;
    for (int n = 0; n < 2; ++n)
        for (int m = 0; m < 4; ++m)
            for (int i = 0; i < 24; ++i) {
                int a = (n*4 + m/2*2)*24+i;
                volatile float product = x[a+24] * w[2*m+1];
                float expected = (x[a]*w[2*m] + product) + w[8+m];
                if (y[(n*4+m)*24+i] != expected) return 0;
            }
    --views[2].bytes;
    return !run(code, count, state, SP_STATE_WORDS(1), views, 3, budget);
}

static int expression(void)
{
    /* Evaluate x >= y ? |y-x| : -x/y with row and column broadcasts.
     * Rounded division expands to integer arithmetic and conditional moves. */
    const struct shader_node nodes[] = {
        {EX_GE,0,1,0}, {EX_SUB,1,0,1}, {EX_ABS,3,3,3},
        {EX_DIV_RN,0,1,0}, {EX_NEG,5,5,5}, {EX_WHERE,2,4,6}
    };
    uint32_t repeat[] = {READ_ROW, READ_COLUMN};
    uint32_t code[96*4], state[160];
    unsigned count = shader_expression_bytes(EX_F32, 2, 6, nodes)/16;
    unsigned words = shader_expression_state_bytes(EX_F32, 2, 6, nodes)/4;
    if (!count || count > sizeof code/16 || words > sizeof state/4 ||
        !shader_expression(EX_F32, 2, 6, nodes, repeat, 5, 2, code, state)) return 0;
    float x[] = {-4,-1,1,2,8}, y[] = {3,-1}, output[10] = {0};
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)x, sizeof x, 0},
        {2, 0x90000000, (uint8_t *)y, sizeof y, 0},
        {4, 0xa0000000, (uint8_t *)output, sizeof output, 1}
    };
    if (!run(code, count, state, words, views, 3, count*16)) return 0;
    for (int i = 0; i < 10; ++i) {
        float a = x[i%5], b = y[i/5];
        if (output[i] != (a >= b ? a-b : -a/b)) return 0;
    }
    code[0] |= 1u << 13; /* Indexed destination. */
    return !run(code, count, state, words, views, 3, count*16);
}

/* Reduce the middle dimension of [2,3,3]. Each row ends with a padded
 * thread. A naive sum loses small terms at the binary32 rounding boundary. */
static int reduction(void)
{
    uint32_t code[32*4], state[SHADER_REDUCE_INDEX_STATE_BYTES/4];
    float x[] = {0x1p24f, 2, 3, 1, 0, 0, -0x1p24f, 0, 0, 0, 0, 0, 4, 5, 6, 0, 0, 0};
    float y[6] = {0};
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)x, sizeof x, 0},
        {2, 0x90000000, (uint8_t *)y, sizeof y, 1}
    };
    unsigned count = shader_reduce_bytes(REDUCE_SUM, 6, 3, 3)/16;
    return shader_reduce(REDUCE_SUM, 6, 3, 3, code, state) &&
           run(code, count, state, sizeof state/4, views, 2, 8*3*count) &&
           !memcmp(y, (float[]){1,2,3,4,5,6}, sizeof y);
}

/* Powers of two give exact binary logarithms. The final multiply
 * converts them to natural logarithms. Both pairs reuse a register. */
static int paired_math(void)
{
    const struct shader_node nodes[] = {{EX_DIV,0,1,0}, {EX_LOG,2,2,2}};
    uint32_t repeat[] = {READ_MATRIX, READ_MATRIX}, code[16*4], state[160];
    unsigned count = shader_expression_bytes(EX_F32, 2, 2, nodes)/16;
    unsigned words = shader_expression_state_bytes(EX_F32, 2, 2, nodes)/4;
    if (!count || count > sizeof code/16 || words > sizeof state/4 ||
        !shader_expression(EX_F32, 2, 2, nodes, repeat, 4, 1, code, state)) return 0;
    float x[] = {-2,4,-3,16}, y[] = {-4,4,-1.5f,4}, out[4] = {0};
    const float ln2 = 0x1.62e43p-1f;
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)x, sizeof x, 0},
        {2, 0x90000000, (uint8_t *)y, sizeof y, 0},
        {4, 0xa0000000, (uint8_t *)out, sizeof out, 1}
    };
    unsigned budget = 4*count;
    if (!run(code, count, state, words, views, 3, budget) ||
        memcmp(out, (float[]){-ln2,0,ln2,2*ln2}, sizeof out) ||
        run(code, count, state, words, views, 3, budget-1)) return 0;

    /* After two loads and DIV, corrupt the multiply to read x twice. */
    code[3*4+2] &= ~(255u << 17);
    return !run(code, count, state, words, views, 3, budget);
}

/* Independent binary16 reference using binary64 arithmetic (no shader_narrow). */
static double ref_from_half(uint16_t h)
{
    int exp = (h >> 10) & 31, frac = h & 1023, sign = h >> 15 ? -1 : 1;
    if (!exp) return 0.0; /* EVIS lane converter flushes binary16 subnormals to +0. */
    return sign * ldexp(1.0 + frac / 1024.0, exp - 15);
}

static uint16_t ref_to_half(double v)
{
    if (v == 0.0) return 0;
    uint16_t sign = v < 0.0 ? 0x8000u : 0;
    double mag = fabs(v);
    if (mag < ldexp(1.0, -14) - ldexp(1.0, -25)) return 0;
    if (mag >= 65520.0) return (uint16_t)(sign | 0x7bffu);
    int e;
    (void)frexp(mag, &e); /* mag = f * 2^e, f in [0.5, 1) */
    int exp = e - 1;
    if (exp < -14) return (uint16_t)(sign | 0x0400u);
    double scaled = ldexp(mag, 10 - exp); /* [1024, 2048) */
    double lo = floor(scaled), rem = scaled - lo;
    unsigned mant = (unsigned)lo + (rem > 0.5 || (rem == 0.5 && ((unsigned)lo & 1u)));
    if (mant == 2048u) { mant = 1024u; ++exp; }
    if (exp > 15) return (uint16_t)(sign | 0x7bffu);
    return (uint16_t)(sign | ((unsigned)(exp + 15) << 10) | (mant & 1023u));
}

/* Packed F16 expression (a * b + c) over an odd 11x2 image with row and
 * scalar broadcasts, ties-to-even, subnormal flush, boundary rounding,
 * overflow saturation, and table-operand / encoding validation. */
static int packed_half_expression(void)
{
    const struct shader_node nodes[] = {{EX_MUL,0,1,0}, {EX_ADD,3,2,3}};
    uint32_t repeat[] = {READ_MATRIX, READ_ROW, READ_SCALAR};
    uint32_t code[64*4], state[256];
    unsigned count = shader_expression_bytes(EX_F16, 3, 2, nodes)/16;
    unsigned words = shader_expression_state_bytes(EX_F16, 3, 2, nodes)/4;
    if (!count || count > sizeof code/16 || words > sizeof state/4 ||
        !shader_expression(EX_F16, 3, 2, nodes, repeat, 11, 2, code, state)) return 0;
    /* Row 0 covers exact ops, ties-to-even, subnormal flush, midpoint 2^-14-2^-25,
     * and positive/negative saturation. Row 1 exercises the odd tail (cols 8..10). */
    uint16_t a[22] = {
        0x3c00, 0x3c01, 0xbc01, 0x03ff, 0x8001, 0x07ff, 0x07fe, 0x7800,
        0xf800, 0x4200, 0xc400,
        0x3e00, 0xbe00, 0x4000, 0x0400, 0x8400, 0x8000, 0x0000, 0x7bff,
        0xfbff, 0x3800, 0xb600
    };
    uint16_t b[11] = {
        0x3c00, 0x3c00, 0x3c00, 0x4000, 0x4000, 0x3800, 0x3800, 0x4000,
        0x4000, 0xb800, 0x3600
    };
    uint16_t c_val = 0x1000; /* 2^-11 = exact half ULP at 1.0 */
    uint16_t c[8];
    for (unsigned i = 0; i < 8; ++i) c[i] = c_val;
    uint16_t out[22];
    memset(out, 0x55, sizeof out);
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)a, sizeof a, 0},
        {2, 0x90000000, (uint8_t *)b, sizeof b, 0},
        {4, 0xa0000000, (uint8_t *)c, sizeof c, 0},
        {6, 0xb0000000, (uint8_t *)out, sizeof out, 1}
    };
    uint64_t budget = 4*2*count;
    if (!run(code, count, state, words, views, 4, budget)) return 0;
    for (unsigned i = 0; i < 22; ++i) {
        double mul = ref_from_half(a[i]) * ref_from_half(b[i % 11]);
        uint16_t mid = ref_to_half(mul);
        uint16_t expected = ref_to_half(ref_from_half(mid) + ref_from_half(c_val));
        if (out[i] != expected) return 0;
    }
    /* Changing the table multiplier in PACK slot 0 from 1.0h to 2.0h runs on
     * both nodes (EX_MUL and EX_ADD): slot 0 doubles twice while slot 1 is unchanged. */
    uint32_t scaled_state[256];
    memcpy(scaled_state, state, words * 4);
    unsigned pack_u = 2 * (3 + 1) + 8; /* PACK control table starts at vec4 uniform 16. */
    uint32_t coeff_hdr = 0x0804d800u + 4 * (pack_u + 2);
    int patched = 0;
    for (unsigned w = 6; w + 6 <= words - 74; w += 6) {
        if (scaled_state[w] == coeff_hdr) {
            scaled_state[w + 1] = 0x4000u; /* slot 0 weight = 2.0h */
            patched = 1;
            break;
        }
    }
    if (!patched || !run(code, count, scaled_state, words, views, 4, budget) ||
        out[0] != 0x4400u || out[1] != 0x3c02u || out[11] != 0x4600u) return 0;
    /* Out-of-range lane index in the PACK control map must be rejected. */
    uint32_t bad_state[256];
    memcpy(bad_state, state, words * 4);
    uint32_t map_hdr = 0x0804d800u + 4 * pack_u;
    for (unsigned w = 6; w + 6 <= words - 74; w += 6)
        if (bad_state[w] == map_hdr) bad_state[w + 3] = 8u; /* slot 0 idx = 8 (invalid) */
    if (run(code, count, bad_state, words, views, 4, budget)) return 0;
    /* Corrupting a CONVERT instruction's mode must be rejected. */
    uint32_t bad_code[64*4];
    memcpy(bad_code, code, count * 16);
    int found_conv = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t *p = bad_code + 4*i;
        if (((p[0] & 63) | ((p[2] >> 16 & 1) << 6)) == 0x72) {
            p[1] ^= 1u;
            found_conv = 1;
            break;
        }
    }
    if (!found_conv || run(bad_code, count, state, words, views, 4, budget)) return 0;
    /* Corrupting a LANES pack bit must be rejected. */
    memcpy(bad_code, code, count * 16);
    int found_lanes = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t *p = bad_code + 4*i;
        if (((p[0] & 63) | ((p[2] >> 16 & 1) << 6)) == 0x45) {
            p[0] ^= 1u << 11;
            found_lanes = 1;
            break;
        }
    }
    if (!found_lanes || run(bad_code, count, state, words, views, 4, budget)) return 0;
    /* Non-finite binary16 inputs (infinity/NaN) must be rejected by the lane converter. */
    a[0] = 0x7c00u;
    return !run(code, count, state, words, views, 4, budget);
}

/* Packed F16 elementwise shaders (Floor, Exp, Sin) with odd 13-element width
 * and scalar uniform packets before and after shader_setup. */
static int packed_half_elementwise(void)
{
    const enum shader_op ops[] = {SHADER_FLOOR, SHADER_EXP, SHADER_SIN, SHADER_REFERENCE_SIN, SHADER_REFERENCE_EXP};
    uint16_t x[13] = {
        0x0000, 0x8000, 0x03ff, 0x8001, 0x3800, 0xb800, 0x3c00,
        0xbc00, 0x3e00, 0xb900, 0x4900, 0xcc00, 0x4c00
    };
    for (unsigned k = 0; k < sizeof ops/sizeof *ops; ++k) {
        enum shader_op op = ops[k];
        uint32_t code[64*4], state[256];
        unsigned count = shader_code_bytes(op)/16, words = shader_state_bytes(op)/4;
        if (!count || count > sizeof code/16 || words > sizeof state/4 ||
            !shader_elementwise(op, 13, 1, code, state)) return 0;
        uint16_t y[13];
        memset(y, 0x55, sizeof y);
        struct sh_view views[] = {
            {0, 0x80000000, (uint8_t *)x, sizeof x, 0},
            {2, 0x90000000, (uint8_t *)y, sizeof y, 1}
        };
        if (!run(code, count, state, words, views, 2, 4*count)) return 0;
        for (unsigned i = 0; i < 13; ++i) {
            double v = ref_from_half(x[i]);
            double exact = op == SHADER_FLOOR ? floor(v) : (op == SHADER_EXP || op == SHADER_REFERENCE_EXP) ? exp(v) : sin(v);
            uint16_t expected = ref_to_half(exact);
            if (op == SHADER_FLOOR) {
                if (y[i] != expected) return 0;
            } else {
                /* Polynomials match independent binary64 transcendental within 1 binary16 ULP. */
                int diff = (int)y[i] - (int)expected;
                if (diff < 0) diff = -diff;
                if (diff > 1) return 0;
            }
        }
    }
    return 1;
}

/* The two short test programs use the same image coordinates (t0.xy). */
static void scalar_load(uint32_t *p, unsigned type, unsigned dst, unsigned image)
{
    shader_instruction(p, 0x79, type, dst, 1);
    p[1] = 1024;
    shader_source(p, 0, 2, image, 0xe4);
    shader_source(p, 1, 0, 0, 0x54);
    shader_source(p, 2, 7, 0, 0);
    p[3] |= 1u << 27;
}

static void vector_store(uint32_t *p, unsigned image, unsigned src)
{
    shader_instruction(p, 0x7a, 0, UINT32_MAX, 15);
    p[1] = 1024;
    shader_source(p, 0, 2, image, 0xe4);
    shader_source(p, 1, 0, 0, 0x54);
    shader_source(p, 2, 0, src, 0xe4);
}

static void branch(uint32_t *p, unsigned condition, unsigned target)
{
    shader_instruction(p, 0x16, !!condition, UINT32_MAX, 0);
    p[0] |= condition << 6;
    if (condition) shader_source(p, 0, 0, 2, 0);
    p[3] = target << 7;
}

/* Exercise unconditional and unary branches (EZ/LZ), scalar mask=1 F32
 * TABLE preserving other lanes, immediate F32 WRITE, F2I mode 5 (RTZ),
 * I2F mode 6 (RTNE), integer SELECT mode 0x404, and EOBB bit 8 before a
 * branch target, plus negative checks against stray/unsupported encodings. */
static int branch_and_sdk_modes(void)
{
    uint32_t code[12*4] = {0}, state[6 + 4*6 + 8 + 74] = {0};
    uint32_t *p = code;
    /* pc 0: MOV.S32 t1.y <= 42 (canary lane preserved by mask=1 TABLE) */
    shader_instruction(p, 9, 1, 1, 2);
    shader_source(p, 2, 7, 42, 0);
    p[3] |= 1u << 26;
    p = code + 1*4; /* TABLE.F32 t1.x <= u0[t0.x, t0.y] (mask=1) */
    scalar_load(p, 0, 1, 0);
    p = code + 2*4; /* F2I.S32 t2.x <= t1.x (mode=5 RTZ) */
    shader_instruction(p, 0x2e, 1, 2, 1);
    p[1] |= 1;
    shader_source(p, 0, 0, 1, 0);
    p = code + 3*4; /* BRANCH.S32 EZ t2.x -> 7 */
    branch(p, 10, 7);
    p = code + 4*4; /* BRANCH.S32 LZ t2.x -> 9 */
    branch(p, 15, 9);
    p = code + 5*4; /* I2F.S32 t2.x <= t2.x (mode=6 RTNE) */
    shader_instruction(p, 0x2d, 1, 2, 1);
    p[1] |= 2;
    shader_source(p, 0, 0, 2, 0);
    p = code + 6*4; /* BRANCH.F32 unconditional -> 11 */
    branch(p, 0, 11);
    p = code + 7*4; /* WRITE.F32 u2[t0.x, t0.y] <= immF(0.0f) (dummy dst t3) */
    shader_instruction(p, 0x7a, 0, 3, 15);
    p[1] = 1024;
    shader_source(p, 0, 2, 2, 0xe4);
    shader_source(p, 1, 0, 0, 0x54);
    shader_source(p, 2, 7, 0, 0);
    p = code + 8*4; /* BRANCH.F32 unconditional -> 12 */
    branch(p, 0, 12);
    p = code + 9*4; /* SELECT.S32 LE t2.x <= t2.x, t1.y, t2.x (mode=0x404) */
    shader_instruction(p, 15, 1, 2, 1);
    p[0] |= 4u << 6;
    p[1] |= 1024;
    shader_source(p, 0, 0, 2, 0);
    shader_source(p, 1, 0, 1, 0x55);
    shader_source(p, 2, 0, 2, 0);
    p = code + 10*4; /* I2F.S32 t2.x <= t2.x (mode=6 RTNE, EOBB bit 8 before tgt=11) */
    shader_instruction(p, 0x2d, 1, 2, 1);
    p[0] |= 4u << 6;
    p[1] |= 2;
    shader_source(p, 0, 0, 2, 0);
    p = code + 11*4; /* WRITE.F32 u2[t0.x, t0.y] <= t2 */
    vector_store(p, 2, 2);

    uint32_t *s = shader_prologue(state);
    s = shader_uniform(s, 0, (uint32_t[]){0, 16, (1u << 16) | 4u, 0x44405032u});
    s = shader_uniform(s, 4, (uint32_t[]){16, 1, 0, 0});
    s = shader_uniform(s, 8, (uint32_t[]){0, 16, (1u << 16) | 4u, 0x44405032u});
    s = shader_uniform(s, 12, (uint32_t[]){16, 1, 0, 0});
    shader_dispatch_group(shader_setup(s), 12, 4, 1, 1, 1, 1, 1, 1);

    float in[4] = {-3.7f, 0.0f, 2.6f, -0.25f}, out[4];
    const float expected[4] = {42.0f, 0.0f, 2.0f, 0.0f};
    memset(out, 0xff, sizeof out);
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)in, sizeof in, 0},
        {2, 0x90000000, (uint8_t *)out, sizeof out, 1}
    };
    if (!run(code, 12, state, sizeof state/4, views, 2, 64) ||
        memcmp(out, expected, sizeof out)) return 0;

    /* Negative checks: stray EOBB not before a branch target, wrong F2I
     * rounding mode, unsupported SELECT cond 18, non-F32 unconditional branch. */
    uint32_t bad[12*4];
    memcpy(bad, code, sizeof bad);
    bad[2*4] |= 4u << 6;
    if (run(bad, 12, state, sizeof state/4, views, 2, 64)) return 0;
    memcpy(bad, code, sizeof bad);
    bad[2*4 + 1] = (bad[2*4 + 1] & ~7u) | 6u;
    if (run(bad, 12, state, sizeof state/4, views, 2, 64)) return 0;
    memcpy(bad, code, sizeof bad);
    bad[9*4] = (bad[9*4] & ~(31u << 6)) | (18u << 6);
    if (run(bad, 12, state, sizeof state/4, views, 2, 64)) return 0;
    memcpy(bad, code, sizeof bad);
    bad[6*4 + 2] |= 1u << 30;
    return !run(bad, 12, state, sizeof state/4, views, 2, 64);
}

/* Exercise Mesa etnaviv.xml cond 22 (.selmsb) on SELECT, scalar R32I TABLE
 * (0x444050b2), and MUL.F32 .rtz (mode 5) with discriminating vectors that
 * separate .selmsb from NZ/NE/LZ and RTZ from RTNE, plus negative guards. */
static int selmsb_and_mul_rtz(void)
{
    uint32_t code[8*4] = {0}, state[6 + 7*6 + 8 + 74] = {0};
    uint32_t *p = code;
    /* pc 0: TABLE.S32 t1.x <= u0[t0.x, 0] (scalar R32I 0x444050b2) */
    scalar_load(p, 1, 1, 0);
    p = code + 1*4; /* SELECT.F32 .selmsb (cond=22) t2.x <= t1.x, u6.x (-2.0f), u6.y (3.0f) */
    shader_instruction(p, 15, 0, 2, 1);
    p[0] |= 22u << 6;
    p[1] |= 1024;
    shader_source(p, 0, 0, 1, 0);
    shader_source(p, 1, 2, 6, 0);
    shader_source(p, 2, 2, 6, 0x55);
    p = code + 2*4; /* WRITE.F32 u4[t0.x, 0] <= t2 */
    vector_store(p, 4, 2);
    p = code + 3*4; /* TABLE.F32 t1.x <= u2[t0.x, 0] (mask=1) */
    scalar_load(p, 0, 1, 2);
    p = code + 4*4; /* MOV.S32 t0.y <= 1 */
    shader_instruction(p, 9, 1, 0, 2);
    shader_source(p, 2, 7, 1, 0);
    p[3] |= 1u << 26;
    p = code + 5*4; /* TABLE.F32 t2.x <= u2[t0.x, 1] (mask=1) */
    scalar_load(p, 0, 2, 2);
    p = code + 6*4; /* MUL.F32 .rtz (mode=5) t3.x <= t1.x, t2.x */
    shader_instruction(p, 3, 0, 3, 1);
    p[1] |= 1;
    shader_source(p, 0, 0, 1, 0);
    shader_source(p, 1, 0, 2, 0);
    p = code + 7*4; /* WRITE.F32 u4[t0.x, 1] <= t3 */
    vector_store(p, 4, 3);

    uint32_t *s = shader_prologue(state);
    s = shader_uniform(s, 0, (uint32_t[]){0, 16, (1u << 16) | 4u, 0x444050b2u});
    s = shader_uniform(s, 4, (uint32_t[]){16, 1, 0, 0});
    s = shader_uniform(s, 8, (uint32_t[]){0, 16, (2u << 16) | 4u, 0x44405032u});
    s = shader_uniform(s, 12, (uint32_t[]){32, 1, 0, 0});
    s = shader_uniform(s, 16, (uint32_t[]){0, 16, (2u << 16) | 4u, 0x44405032u});
    s = shader_uniform(s, 20, (uint32_t[]){32, 1, 0, 0});
    s = shader_uniform(s, 24, (uint32_t[]){0xc0000000u, 0x40400000u, 0, 0}); /* -2.0f, 3.0f */
    shader_dispatch_group(shader_setup(s), 8, 4, 1, 1, 1, 1, 1, 1);

    /* Row 0 probes -0.0f (MSB=1, val=0), +1.0f (MSB=0, nonzero), -1/NaN (MSB=1), +0.0f (MSB=0).
     * Row 1 probes RTZ vs RTNE: +(1.5+2^-23)^2, -(1.5+2^-23)^2, FLT_MAX*2, (2-2^-23)*2^-127. */
    uint32_t masks[4] = {0x80000000u, 0x3f800000u, 0xffffffffu, 0x00000000u};
    uint32_t pairs[8] = {
        0x3fc00001u, 0xbfc00001u, 0x7f7fffffu, 0x1fffffffu,
        0x3fc00001u, 0x3fc00001u, 0x40000000u, 0x20000000u
    };
    uint32_t out[8];
    const uint32_t expected[8] = {
        0xc0000000u, 0x40400000u, 0xc0000000u, 0x40400000u,
        0x40100001u, 0xc0100001u, 0x7f7fffffu, 0x00000000u
    };
    memset(out, 0xff, sizeof out);
    struct sh_view views[] = {
        {0, 0x80000000, (uint8_t *)masks, sizeof masks, 0},
        {2, 0x90000000, (uint8_t *)pairs, sizeof pairs, 0},
        {4, 0xa0000000, (uint8_t *)out, sizeof out, 1}
    };
    if (!run(code, 8, state, sizeof state/4, views, 3, 64) ||
        memcmp(out, expected, sizeof out)) return 0;

    /* Negative checks: mismatched R32I sampler, .selmsb on MOV, MUL.F32 mode 6. */
    uint32_t bad_state[6 + 7*6 + 8 + 74];
    memcpy(bad_state, state, sizeof bad_state);
    bad_state[6 + 6 + 3] = 0x10d910b0u;
    if (run(code, 8, bad_state, sizeof state/4, views, 3, 64)) return 0;
    uint32_t bad_code[8*4];
    memcpy(bad_code, code, sizeof bad_code);
    bad_code[1*4] = (bad_code[1*4] & ~63u) | 9u; /* MOV with cond 22 */
    if (run(bad_code, 8, state, sizeof state/4, views, 3, 64)) return 0;
    memcpy(bad_code, code, sizeof bad_code);
    bad_code[6*4 + 1] = (bad_code[6*4 + 1] & ~7u) | 6u;
    return !run(bad_code, 8, state, sizeof state/4, views, 3, 64);
}

int main(void)
{
    if (!projection()) return 2;
    if (!expression()) return 3;
    if (!reduction()) return 4;
    if (!paired_math()) return 5;
    if (!packed_half_expression()) return 6;
    if (!packed_half_elementwise()) return 7;
    if (!branch_and_sdk_modes()) return 8;
    if (!selmsb_and_mul_rtz()) return 9;
    /* A reverse slice reads rows 5, 3 and 1 in each batch. An odd
     * width leaves padded threads that must exit before loading. */
    uint32_t slice_code[32*4] = {0}, slice_state[SCAN_STATE_WORDS];
    unsigned bytes = shader_slice(1, 5, 6, 2, 1, 5, 3, -2, slice_code, slice_state);
    uint8_t x[60], y[30] = {0};
    for (unsigned i = 0; i < sizeof x; ++i) x[i] = i;
    struct sh_view slice[] = {{0, 0x80000000, x, sizeof x, 0}, {2, 0x90000000, y, sizeof y, 1}};
    if (!run(slice_code, bytes/16, slice_state, SCAN_STATE_WORDS, slice, 2, 8*3*2*bytes/16)) return 1;
    for (unsigned i = 0; i < 6; ++i)
        if (memcmp(y + i*5, x + (i/3*6 + 5 - i%3*2)*5, 5)) return 1;

    /* Two planes, two rows and an incomplete final vector. Channel
     * addition doubles the RHS contribution before saturation. */
    uint32_t size[] = {5,2,2}, code[BINARY_Q31_PROGRAM_BYTES/4], state[BINARY_Q31_STATE_BYTES/4];
    struct npu_affine q[] = {{1,128},{2,128},{1,128}};
    struct binary_q31 factors;
    if (!binary_scales(q, 1, 0, &factors)) return 1;
    unsigned count = shader_binary_q31(size, q, &factors, 0, 1, code, state)/16;
    uint8_t input[20], rhs[] = {121,144}, output[20] = {0}, expected[20];
    for (int i = 0; i < 20; ++i) {
        input[i] = 13*i;
        int value = input[i] + 2*(rhs[i/10]-128);
        expected[i] = value < 0 ? 0 : value > 255 ? 255 : value;
    }
    struct sh_view views[] = {
        {0, 0x80000000, input, sizeof input, 0},
        {2, 0x90000000, rhs, sizeof rhs, 0},
        {4, 0xa0000000, output, sizeof output, 1}
    };
    uint64_t budget = 4*size[1]*size[2]*count;
    if (!run(code, count, state, sizeof state/4, views, 3, budget) ||
        memcmp(output, expected, sizeof output)) return 1;

    /* Replace the computed plane pointer with the column coordinate.
     * Arithmetic on the original tensors alone cannot catch this. */
    for (unsigned i = 0; i < count; ++i) {
        uint32_t *p = code + 4*i;
        if ((p[0] & 63) == 0x34 && !(p[2] & (1u << 16))) {
            p[2] &= ~(0xf0u << 17);
            return run(code, count, state, sizeof state/4, views, 3, budget);
        }
    }
    return 1;
}
