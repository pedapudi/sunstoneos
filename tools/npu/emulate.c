#include "encoding.h"
#include "transpose.h"
#include "sp.h"
#include "activation.h"
#include "nbg_model.h"
#include <string.h>

/* Rebuild the complete encoding before evaluating it. This checks table
 * contents, instruction selection and state that a valid CRC cannot identify.
 * No graph-supplied address is dereferenced. */
int npu_emulate(struct npu_workspace *work, const void *graph, size_t bytes, const void *input, size_t in_bytes,
                void *output, size_t out_bytes)
{
    struct nbg_model m;
    struct nbg_tensor x, y;
    struct nbg_operation op;
    if (!work || !input || !output || !bytes || bytes > sizeof work->canonical ||
        nbg_model_open(graph, bytes, &m) != NBG_DECODE_OK ||
        m.header.output_count != 1 ||
        !nbg_model_operation(&m, 1, &op) ||
        !nbg_model_tensor(&m, NBG_INPUT, 0, &x) ||
        !nbg_model_tensor(&m, NBG_OUTPUT, 0, &y) || out_bytes != y.logical_bytes) return 0;

    struct npu_buffer canonical = {work->canonical, sizeof work->canonical};
    if (m.header.operation_count == 4) {
        struct nbg_span coeff, desc;
        uint32_t d[3][48];
        if (op.kind != 8 || m.header.input_count != 1 || in_bytes != sizeof work->input ||
            out_bytes != sizeof work->output || x.logical_bytes != in_bytes ||
            !nbg_model_section(&m, NBG_COEFF, &coeff) ||
            !nbg_model_section(&m, NBG_NN, &desc) || desc.bytes != sizeof d) return 0;
        struct npu_linear l = {.rows=x.sizes[1],.inputs=x.sizes[0],.outputs=y.sizes[0]};
        memcpy(d, desc.data, sizeof d);
        if (!npu_linear_decode(d[1], coeff.data, coeff.bytes, &l, work->weights, work->bias, work->scales) ||
            npu_reencode_linear(canonical, &l, x.scale_bits, y.scale_bits) != bytes ||
            memcmp(canonical.words, graph, bytes)) return 0;
        return npu_transpose_run(d[0], input, work->input) &&
               npu_linear_run(&l, work->input, work->output) &&
               npu_transpose_run(d[2], work->output, output);
    }
    if (m.header.operation_count != 2 && m.header.operation_count != 3) return 0;
    if (x.format == 2) {
        struct nbg_span coeff, desc;
        uint32_t d[48];
        if (x.zero_point < 0 || x.zero_point > 255 || y.zero_point < 0 || y.zero_point > 255 ||
            in_bytes != x.logical_bytes || !nbg_model_section(&m, NBG_COEFF, &coeff) ||
            !nbg_model_section(&m, NBG_NN, &desc) || desc.bytes != sizeof d) return 0;
        struct npu_conv c = {.width=x.sizes[0],.height=x.sizes[1],.inputs=x.sizes[2],
                             .outputs=y.sizes[2],.input_zero=x.zero_point,.output_zero=y.zero_point};
        memcpy(&c.input_scale, &x.scale_bits, 4);
        memcpy(&c.output_scale, &y.scale_bits, 4);
        memcpy(d, desc.data, sizeof d);
        if (!npu_conv_decode(d, coeff.data, coeff.bytes, &c, (uint8_t *)work->weights, work->bias) ||
            npu_reencode_conv(canonical, &c, x.scale_bits, y.scale_bits) != bytes ||
            memcmp(canonical.words, graph, bytes)) return 0;
        return npu_conv_run(&c, input, output);
    }
    enum npu_op kind;
    const uint32_t *table = NULL;
    int chain = m.header.operation_count == 3;
    if (chain) {
        struct nbg_patch read;
        if (!nbg_model_patch(&m, 7, &read)) return 0;
        kind = op.kind == 6 ? NPU_ADD_MUL_RHS : read.source == 8 ? NPU_MUL_ADD_RHS : NPU_MUL_ADD;
    } else if (op.kind == 7) {
        struct nbg_span coeff;
        if (!nbg_model_section(&m, NBG_COEFF, &coeff) || coeff.bytes < ACT_WORDS * 4) return 0;
        /* ReLU and Swish share a descriptor. Their values at +2 differ. */
        uint32_t first;
        memcpy(&first, coeff.data, sizeof first);
        kind = x.format == 1 ? (y.format == 1 ? NPU_TANH : NPU_SIGMOID) :
               first == (16u << 15) ? NPU_RELU : NPU_SWISH;
        table = canonical.words + (coeff.data - (const unsigned char *)graph) / 4;
    } else if (op.kind == 2) kind = NPU_MUL;
    else if (op.kind == 6) {
        struct nbg_span desc;
        if (!nbg_model_section(&m, NBG_NN, &desc) || desc.bytes != 192) return 0;
        /* Bit 29 of word 27 selects the second input's sign. */
        kind = desc.data[27 * 4 + 3] & 0x20 ? NPU_SUB : NPU_ADD;
    } else return 0;
    if (in_bytes != (table ? 1 : 2 + chain) * out_bytes ||
        npu_matrix(canonical, kind, x.sizes[1], x.sizes[0], y.fixed_position) != bytes ||
        memcmp(canonical.words, graph, bytes)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (size_t i = 0; i < out_bytes; i += 2) {
        uint16_t a, b;
        int16_t result;
        memcpy(&a, src + i, 2);
        if (table) {
            if (!activation_evaluate(kind, table, a, &result)) return 0;
        } else if (chain) {
            uint16_t c;
            memcpy(&b, src + out_bytes + i, 2);
            memcpy(&c, src + 2 * out_bytes + i, 2);
            if (!sp_chain_evaluate(kind == NPU_ADD_MUL_RHS ? SP_ADD : SP_MUL, a, b, c, &result)) return 0;
        } else {
            enum sp_op mode = kind == NPU_MUL ? SP_MUL : kind == NPU_ADD ? SP_ADD : SP_SUB;
            memcpy(&b, src + out_bytes + i, 2);
            if (!sp_evaluate(mode, a, b, &result)) return 0;
        }
        memcpy(dst + i, &result, 2);
    }
    return 1;
}
