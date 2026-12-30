#include "npucc.h"
#include "requantize.h"
#include "sh_eval.h"
#include <string.h>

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
    if (!sh_run(code, count, state, SP_STATE_WORDS(1), views, 3, budget)) return 0;
    for (int n = 0; n < 2; ++n)
        for (int m = 0; m < 4; ++m)
            for (int i = 0; i < 24; ++i) {
                int a = (n*4 + m/2*2)*24+i;
                volatile float product = x[a+24] * w[2*m+1];
                float expected = (x[a]*w[2*m] + product) + w[8+m];
                if (y[(n*4+m)*24+i] != expected) return 0;
            }
    --views[2].bytes;
    return !sh_run(code, count, state, SP_STATE_WORDS(1), views, 3, budget);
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
    if (!sh_run(code, count, state, words, views, 3, count*16)) return 0;
    for (int i = 0; i < 10; ++i) {
        float a = x[i%5], b = y[i/5];
        if (output[i] != (a >= b ? a-b : -a/b)) return 0;
    }
    code[0] |= 1u << 13; /* Indexed destination. */
    return !sh_run(code, count, state, words, views, 3, count*16);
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
           sh_run(code, count, state, sizeof state/4, views, 2, 8*3*count) &&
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
    if (!sh_run(code, count, state, words, views, 3, budget) ||
        memcmp(out, (float[]){-ln2,0,ln2,2*ln2}, sizeof out) ||
        sh_run(code, count, state, words, views, 3, budget-1)) return 0;

    /* After two loads and DIV, corrupt the multiply to read x twice. */
    code[3*4+2] &= ~(255u << 17);
    return !sh_run(code, count, state, words, views, 3, budget);
}

int main(void)
{
    if (!projection()) return 2;
    if (!expression()) return 3;
    if (!reduction()) return 4;
    if (!paired_math()) return 5;
    /* A reverse slice reads rows 5, 3 and 1 in each batch. An odd
     * width leaves padded threads that must exit before loading. */
    uint32_t slice_code[32*4] = {0}, slice_state[SCAN_STATE_WORDS];
    unsigned bytes = shader_slice(1, 5, 6, 2, 1, 5, 3, -2, slice_code, slice_state);
    uint8_t x[60], y[30] = {0};
    for (unsigned i = 0; i < sizeof x; ++i) x[i] = i;
    struct sh_view slice[] = {{0, 0x80000000, x, sizeof x, 0}, {2, 0x90000000, y, sizeof y, 1}};
    if (!sh_run(slice_code, bytes/16, slice_state, SCAN_STATE_WORDS, slice, 2, 8*3*2*bytes/16)) return 1;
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
    if (!sh_run(code, count, state, sizeof state/4, views, 3, budget) ||
        memcmp(output, expected, sizeof output)) return 1;

    /* Replace the computed plane pointer with the column coordinate.
     * Arithmetic on the original tensors alone cannot catch this. */
    for (unsigned i = 0; i < count; ++i) {
        uint32_t *p = code + 4*i;
        if ((p[0] & 63) == 0x34 && !(p[2] & (1u << 16))) {
            p[2] &= ~(0xf0u << 17);
            return sh_run(code, count, state, sizeof state/4, views, 3, budget);
        }
    }
    return 1;
}
