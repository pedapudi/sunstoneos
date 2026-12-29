#include "deep.h"
#include "activation.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;

int npu_deep_lower(u32 rows, u32 cols, u32 descriptors[4 * 48],
                   u32 patches[23 * 7], u32 coeff[1040], u32 *sram)
{
    u32 *xz = descriptors;
    if (!patches || !coeff || !sram || !sp_descriptor(SP_MUL, rows, cols, xz, NULL)) return 0;
    u32 *sum = xz + 48, *product = sum + 48, *relu = product + 48;

    /* Add reads the first ring and writes the second. Multiplication by
     * w reverses them. Both multiplies cache one tile of external input
     * between the rings. The other passes read their first input in SRAM. */
    const u32 ring = (2 * rows * cols + 255) & ~255u;
    const u32 a = xz[13], a_end = a + ring;
    const u32 b = xz[14] + ring, b_end = b + ring;
    if (b_end > 512 * 1024) return 0;
    *sram = b_end;
    xz[13] = a_end;
    xz[14] = b;
    xz[18] |= ring / 64;
    const u32 aligned = xz[33];
    xz[19] = aligned << 26; /* Keep input alignment, clear the output ring end. */

    /* Both SRAM reads of the first operand use unit scale. Word 31
     * carries the dependency mode for each pass in this schedule. */
    memcpy(sum, xz, 48 * sizeof(u32));
    sum[2] = (127u & 31) << 27;
    sum[8] &= ~1u;
    sum[13] = sum[14] = sum[19] = sum[21] = 0;
    sum[20] = 1u << 27 | ring / 64;
    memcpy(relu, sum, 48 * sizeof(u32));

    /* The NN adder scales Q13 w by one half, then adds it to Q12 xz.
     * Its input clamp spans the full signed code range. */
    sum[23] = 126u << 25;
    sum[29] = 0x46fffe00; /* 32767 */
    sum[30] = 0xc7000000; /* -32768 */
    sum[31] |= 15u << 11;
    sum[40] = 1u << 31; /* Add mode, consistent with a negative zero offset. */

    /* Q13 times Q12 now produces Q10. Lower the product and clamp
     * exponents by two. Second-input rings use 32-byte units. */
    memcpy(product, xz, 48 * sizeof(u32));
    product[2] -= 2u << 27;
    product[29] -= 2u << 23;
    product[30] -= 2u << 23;
    product[31] |= 8u << 11;
    product[33] = ring / 32;
    product[35] = 17u << 26;

    /* Unary activation writes a linear output and has no second input. */
    const u32 no_ring = 0x03ffffff;
    relu[18] = 1u << 28;
    relu[19] = aligned << 27 | no_ring;
    relu[20] |= 1u << 28;
    relu[23] = 2;
    relu[29] = 0x7f800000;
    relu[30] = 0xff800000;
    relu[31] |= 14u << 11;
    relu[32] = relu[33] = relu[36] = 0;
    relu[35] = 1u << 26 | no_ring;
    activation_table(NPU_RELU, 0, 0, coeff);
    memset(coeff + ACT_WORDS, 0, (1040 - ACT_WORDS) * sizeof(u32));

    /* Each operation patches its descriptor address, then its operands
     * and result. Both references to w select graph input 2. */
    const u32 last = UINT32_MAX;
    const u32 relocations[][7] = {
        {1,20,8,last},
        {0,20,0,0,0,1},{1,136,1,1},{1,24,1},{1,28,8,last,a},{1,76,8,last,a_end,1},
        {0,20,0,0,0,1},{1,136,1,2},{1,24,8,last,a},{1,84,8,last,a_end,1},
        {1,28,8,last,b},{1,76,8,last,b_end,1},
        {0,20,0,0,0,1},{1,136,8,last,b},{1,140,8,last,b_end,1},{1,24,1,2},
        {1,28,8,last,a},{1,76,8,last,a_end,1},
        {0,20,0,0,0,1},{1,24,8,last,a},{1,84,8,last,a_end,1},{1,28,2},{1,20,5,0,0,1}
    };
    memcpy(patches, relocations, sizeof relocations);
    return 1;
}

int npu_deep_evaluate(u32 rows, u32 cols, const u32 *coeff, const void *input, void *output)
{
    if (!input || !output || !coeff || !rows || !cols || rows > 8191 || cols > 8191) return 0;
    const unsigned char *src = input;
    const u32 plane = 2 * rows * cols;
    for (u32 i = 0; i < plane; i += 2) {
        int16_t x, z, w, xz, y;
        memcpy(&x, src + i, 2);
        memcpy(&z, src + plane + i, 2);
        memcpy(&w, src + 2 * plane + i, 2);
        if (!sp_evaluate(SP_MUL, x, z, &xz)) return 0;
        int16_t sum = npu_output_code(xz + 0.5f * w);
        int16_t product = npu_output_code((float)w * sum / (1 << (13 + 12 - 10)));
        if (!activation_evaluate(NPU_RELU, 0, coeff, product, &y)) return 0;
        memcpy((unsigned char *)output + i, &y, 2);
    }
    return 1;
}
