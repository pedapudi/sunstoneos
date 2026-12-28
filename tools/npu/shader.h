#ifndef SUNSTONE_NPU_SHADER_H
#define SUNSTONE_NPU_SHADER_H

#include <stdint.h>

/* A program table names only the instructions. The program section
 * includes padding to a 256-byte fetch boundary. State excludes graph init. */
enum {
    SHADER_FLOOR_CODE_BYTES = 13 * 16,
    SHADER_FLOOR_PROGRAM_WORDS = 256 / 4,
    SHADER_FLOOR_STATE_BYTES = 760,
    SHADER_FLOOR_PATCH_PROGRAM = 484
};

/* One flat row of binary16, four threads of eight values per group.
 * The evaluator takes and returns binary16 bits. Both functions return
 * zero on unsupported inputs. */
int shader_floor(uint32_t elements, uint32_t program[SHADER_FLOOR_PROGRAM_WORDS],
                 uint32_t state[SHADER_FLOOR_STATE_BYTES / 4]);
int shader_floor_evaluate(uint16_t input, int16_t *out);

/* Internal encoding for validated static kernels. A destination of
 * UINT32_MAX means no writeback. Uniform offsets count words from d800.
 * Each builder returns the first free word after its fixed-size packet. */
void shader_instruction(uint32_t *p, uint32_t op, uint32_t type, uint32_t dst, uint32_t mask);
void shader_source(uint32_t *p, unsigned slot, uint32_t group, uint32_t reg, uint32_t swizzle);
uint32_t *shader_prologue(uint32_t *p); /* 6 words */
uint32_t *shader_uniform(uint32_t *p, uint32_t offset, const uint32_t data[4]); /* 6 words */
uint32_t *shader_setup(uint32_t *p); /* 8 words, before any late uniforms */
/* 74 words. Active dimensions use four threads, inactive ones use one.
 * Pass group counts, including one for each inactive dimension. */
void shader_dispatch(uint32_t *p, uint32_t instructions, uint32_t temps, uint32_t dimensions,
                     uint32_t gx, uint32_t gy, uint32_t gz);

#endif
