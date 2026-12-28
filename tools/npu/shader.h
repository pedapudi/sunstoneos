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

#endif
