#ifndef SUNSTONE_NPU_SHADER_H
#define SUNSTONE_NPU_SHADER_H

#include <stdint.h>
#include <stddef.h>

/* The reference modes reproduce SDK instructions for binary comparisons.
 * Use SHADER_EXP and SHADER_SIN for accurate finite binary16 arithmetic. */
enum shader_op { SHADER_FLOOR, SHADER_EXP, SHADER_SIN, SHADER_REFERENCE_EXP, SHADER_REFERENCE_SIN };
enum npu_sin_mode { NPU_SIN_SDK, NPU_SIN_DEVICE };

/* A program table names only the instructions. The program section
 * includes padding to a 256-byte fetch boundary. State excludes graph init. */
uint32_t shader_code_bytes(enum shader_op op);
uint32_t shader_program_words(enum shader_op op);
uint32_t shader_state_bytes(enum shader_op op);
uint32_t shader_patch_program(enum shader_op op);

/* Packed binary16. Each group covers 32 columns and up to four rows.
 * Provide shader_program_words words and shader_state_bytes bytes.
 * The evaluator takes and returns binary16 bits. Transcendental results
 * can differ in rounding from the hardware. Zero means unsupported. */
int shader_elementwise(enum shader_op op, uint32_t width, uint32_t rows, uint32_t *code, uint32_t *state);
int shader_evaluate(enum shader_op op, uint16_t input, int16_t *out, enum npu_sin_mode mode);

/* Validate and size the node list before encoding. The input and
 * result indices are bytes, giving 256 values in program order. */
/* NBG port formats. EX_F32_MASK selects binary32 inputs and a byte output. */
enum { EX_F32, EX_F16, EX_U8, EX_I8, EX_U16, EX_I16, EX_BF16 = 7, EX_I32, EX_U32, EX_I64, EX_U64,
       EX_BOOL = 16, EX_F32_MASK, EX_I32_SCALE };
static inline int expression_wide(unsigned f)
{
    return f == EX_I64 || f == EX_U64;
}
static inline int expression_integer(unsigned f)
{
    return (f >= EX_U8 && f <= EX_I16) || f == EX_I32 || f == EX_U32 || expression_wide(f) || f == EX_BOOL;
}
static inline int expression_signed(unsigned f)
{
    return f == EX_I8 || f == EX_I16 || f == EX_I32 || f == EX_I64;
}
static inline unsigned expression_cell(unsigned f)
{
    return f == EX_BOOL || f == EX_U8 || f == EX_I8 ? 1 :
           f == EX_F16 || f == EX_BF16 || f == EX_I16 || f == EX_U16 ? 2 : expression_wide(f) ? 8 : 4;
}
/* EX_GT through EX_NE follow the six SET conditions in ISA order. */
enum expression_op { EX_ADD, EX_SUB, EX_MUL, EX_MIN, EX_MAX, EX_FLOOR, EX_NEG, EX_ABS, EX_RELU,
                     EX_CEIL, EX_SIGN, EX_GT, EX_LT, EX_GE, EX_LE, EX_EQ, EX_NE, EX_WHERE,
                     EX_DIV, EX_SQRT, EX_RSQRT, EX_RECIPROCAL, EX_EXP, EX_LOG, EX_ERF, EX_SIN, EX_COS, EX_TAN,
                     EX_AND, EX_OR, EX_XOR, EX_SHL, EX_SHR, EX_NOT, EX_MOD, EX_FMOD, EX_DIV_RN,
                     EX_ISNAN, EX_ISINF, EX_ISPOSINF, EX_ISNEGINF, EX_POW, EX_FLOOR_MOD, EX_CLZ,
                     EX_MODSHIFT, EX_COUNT };
static inline int expression_classifies(unsigned op)
{
    return op >= EX_ISNAN && op <= EX_ISNEGINF;
}
static inline int expression_remainder_op(unsigned op)
{
    return op == EX_MOD || op == EX_FMOD || op == EX_FLOOR_MOD;
}
static inline int expression_has_b(unsigned op)
{
    return op <= EX_MAX || (op >= EX_GT && op <= EX_DIV) || (op >= EX_AND && op <= EX_SHR) ||
           expression_remainder_op(op) || op == EX_DIV_RN || op == EX_POW || op == EX_MODSHIFT;
}
static inline int expression_has_c(unsigned op)
{
    return op == EX_WHERE || op == EX_MODSHIFT;
}
static inline int expression_comparison(unsigned op)
{
    return op >= EX_GT && op <= EX_NE;
}
static inline unsigned expression_result(unsigned format, unsigned op)
{
    if (format == EX_I32_SCALE) return EX_F32;
    return format == EX_F32_MASK || (expression_integer(format) && expression_comparison(op)) ? EX_BOOL : format;
}
struct shader_node { uint8_t op, a, b, c; };
uint32_t shader_expression_bytes(unsigned format, unsigned inputs, unsigned count, const struct shader_node *nodes);
uint32_t shader_expression_state_bytes(unsigned format, unsigned inputs, unsigned count, const struct shader_node *nodes);
/* Model the rounded base conversion. Native math can differ in the low bits. */
float shader_expression_exp(float x);
float shader_expression_erf(float x);
float shader_expression_trig(unsigned op, float x);
float shader_expression_log(float x); /* Positive normal input. */
unsigned shader_decode_expression(unsigned format, unsigned output, unsigned inputs, const uint8_t *program, size_t bytes,
                                  struct shader_node nodes[256], unsigned *scalars);
/* The dispatch is a matrix. Read (x,y), (0,0), (x,0) or (0,y). */
enum { READ_MATRIX, READ_SCALAR, READ_ROW, READ_COLUMN };
int shader_expression(unsigned format, unsigned inputs, unsigned count, const struct shader_node *nodes,
                      const uint32_t *repeat, uint32_t width, uint32_t rows, uint32_t *code, uint32_t *state);

enum { SP_CONV, SP_FILTER, SP_FILTER_BIAS, SP_MAX, SP_AVG, SP_AVG_PAD };
struct npu_dw_i8 {
    uint32_t w, h, c, ow, oh, stride, left, top, unsigned_output;
};
struct npu_spatial {
    uint32_t n,c,h,w,m,oh,ow,kh,kw,sh,sw,dh,dw,top,left,group,mode;
};
#define SP_STATE_WORDS(conv) (6 + (11 + 2*(conv))*6 + 8 + 74)
uint32_t shader_spatial(struct npu_spatial, uint32_t *code, uint32_t *state);

enum npu_reduction { REDUCE_SUM, REDUCE_MEAN, REDUCE_MAX, REDUCE_MIN, REDUCE_PROD,
                     REDUCE_ARGMAX, REDUCE_ARGMIN, REDUCE_ARGMAX_LAST, REDUCE_ARGMIN_LAST,
                     ROW_SOFTMAX, ROW_SOFTMAX_F16, ROW_SOFTMAX_BF16 };
enum { SHADER_REDUCE_STATE_BYTES = (6 + 5*6 + 8 + 74)*4,
       SHADER_REDUCE_INDEX_STATE_BYTES = SHADER_REDUCE_STATE_BYTES + 6*4,
       SHADER_ROUND_STATE_BYTES = SHADER_REDUCE_STATE_BYTES + 2*6*4 };
enum { SHADER_PRODUCT_STATE_BYTES = (6 + 8*6 + 8 + 74)*4 };
/* A global coordinate can repeat past 16 bits. Only explicit-address
 * kernels need this prefix. Their tensor sizes rule out two long axes. */
static inline uint32_t shader_grid_bytes(uint32_t x, uint32_t y, uint32_t z)
{
    return (x > 65536 || y > 65536 || z > 65536) ? 8*16 : 0;
}
uint32_t *shader_grid(uint32_t *code, uint32_t grid[3]);
static inline void shader_grid_end(uint32_t *code, uint32_t *start, uint32_t instructions)
{
    if (start != code) start[-1] |= instructions << 7;
}
static inline int shader_matmul_vec4(int integer, int bias, uint32_t cols)
{
    return bias && !integer && cols && cols % 4 == 0 && cols <= UINT16_MAX / 4;
}
static inline uint32_t shader_matmul_bytes(int integer, int bias, uint32_t cols, uint32_t rows, uint32_t batch)
{
    int vec4 = shader_matmul_vec4(integer, bias, cols);
    return (18 + 2*bias - integer + 6*vec4) * 16 + shader_grid_bytes(vec4 ? cols/4 : cols, rows, batch);
}
int shader_matmul(uint32_t rows, uint32_t k, uint32_t cols, uint32_t batch,
                   uint32_t batches_a, uint32_t batches_b, int integer, int bias, uint32_t *code, uint32_t *state);
enum { SOFTMAX_Q31_STATE_BYTES = (6 + 8*6 + 8 + 74)*4, SOFTMAX_Q31_PROGRAM_BYTES = 128*16 };
uint32_t shader_softmax_q31(uint32_t rows, uint32_t cols, int sign, int wide, uint32_t *code, uint32_t *state);
uint32_t shader_reduce_bytes(enum npu_reduction, uint32_t rows, uint32_t cols, uint32_t inner);
int shader_reduce(enum npu_reduction, uint32_t rows, uint32_t cols, uint32_t inner,
                        uint32_t *code, uint32_t *state);

enum { TOPK_STATE_WORDS = 6 + 8*6 + 8 + 74 };
uint32_t shader_topk(unsigned format, uint32_t count, const uint32_t *sizes, unsigned axis,
                     uint32_t k, unsigned largest, uint32_t *code, uint32_t *state);

/* Axis counts from the innermost dimension. Axis == rank selects
 * ScatterND. Ignore invalid runtime coordinates. Replacement expects
 * unique targets. Reductions start from the original value. Integer
 * arithmetic wraps. Floating reductions exclude NaNs. */
enum { SCATTER_NONE, SCATTER_ADD, SCATTER_MUL, SCATTER_MIN, SCATTER_MAX };
struct npu_scatter {
    unsigned axis, mode, format, index, rank, ir;
    const uint32_t *sizes, *shape;
    uint32_t total, indices, updates;
};
enum { SCATTER_STATE_WORDS = 6 + 16*6 + 8 + 74 };
uint32_t shader_scatter(struct npu_scatter, uint32_t *code, uint32_t *state);

enum { SCAN_STATE_WORDS = 6 + 6*6 + 8 + 74 };
uint32_t shader_slice(uint32_t cell, uint32_t inner, uint32_t length, uint32_t outer, unsigned axis,
                      uint32_t first, uint32_t count, int32_t step, uint32_t *code, uint32_t *state);
uint32_t shader_scan(unsigned format, uint32_t count, const uint32_t *sizes, unsigned axis,
                     unsigned reverse, unsigned exclusive, unsigned product, uint32_t rows,
                     uint32_t inner, uint32_t *code, uint32_t *state);
uint32_t shader_compact(uint32_t length, uint32_t *code, uint32_t *state);

enum { CAST_STATE_BYTES = (6 + 6*10 + 8 + 74)*4 };
/* Unpacking and rounding between half and bfloat16 takes more than 16 instructions. */
enum { CAST_WORDS = 2*64 }; /* Programs occupy whole 256-byte blocks. */
uint32_t shader_cast_program(unsigned src, unsigned dst, uint32_t width, uint32_t code[CAST_WORDS]);
void shader_cast_state(unsigned src, unsigned dst, uint32_t width, uint32_t rows, uint32_t bytes, uint32_t *state);

/* Internal encoding for validated static kernels. A destination of
 * UINT32_MAX means no writeback. Uniform offsets count words from d800.
 * Each builder returns the first free word after its fixed-size packet. */
void shader_convert_half(uint32_t *p, uint32_t reg);
void shader_half_mapping(uint32_t *zeroed_map, uint32_t start, int pack);
int16_t shader_narrow(float value);
void shader_instruction(uint32_t *p, uint32_t op, uint32_t type, uint32_t dst, uint32_t mask);
void shader_source(uint32_t *p, unsigned slot, uint32_t group, uint32_t reg, uint32_t swizzle);
uint32_t *shader_prologue(uint32_t *p); /* 6 words */
uint32_t *shader_uniform(uint32_t *p, uint32_t offset, const uint32_t data[4]); /* 6 words */
uint32_t *shader_setup(uint32_t *p); /* 8 words, before any late uniforms */
/* 74 words. Active dimensions use four threads, inactive ones use one.
 * Pass group counts, including one for each inactive dimension. */
void shader_dispatch(uint32_t *p, uint32_t instructions, uint32_t temps, uint32_t dimensions,
                     uint32_t gx, uint32_t gy, uint32_t gz);

/* Largest power-of-two group that covers a whole number of rows or
 * planes. These axes have no lane mask for an incomplete final group. */
static inline uint32_t shader_group(uint32_t extent)
{
    return extent % 4 == 0 ? 4 : extent % 2 == 0 ? 2 : 1;
}

/* Custom workgroups have four threads in x, with the given y and z
 * extents. Each thread advances by lanes elements along a row. */
void shader_dispatch_group(uint32_t *p, uint32_t instructions, uint32_t temps,
                           uint32_t lanes, uint32_t y, uint32_t z,
                           uint32_t gx, uint32_t gy, uint32_t gz);

#endif
