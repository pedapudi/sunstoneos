#include "npucc.h"
#include "requantize.h"
#include "sh_eval.h"
#include <string.h>

int main(void)
{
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
