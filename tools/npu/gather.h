#ifndef SUNSTONE_NPU_GATHER_H
#define SUNSTONE_NPU_GATHER_H

#include <stdint.h>

enum {
    SHADER_GATHER_CODE_BYTES = 11 * 16,
    SHADER_GATHER_PROGRAM_WORDS = 256 / 4,
    SHADER_GATHER_STATE_BYTES = 512,
    SHADER_GATHER_PATCH_PROGRAM = 236
};

/* Gather rows of a binary16 matrix. The constant table holds count signed
 * INT32 indices in [-rows, rows). Emit complete groups of 32 columns and
 * four output rows. State excludes the graph initialization commands. */
int shader_gather(uint32_t rows, uint32_t cols, uint32_t count, const void *indices,
                  uint32_t program[SHADER_GATHER_PROGRAM_WORDS],
                  uint32_t state[SHADER_GATHER_STATE_BYTES / 4]);

/* Supply disjoint packed buffers. The caller checks the graph encoding,
 * index table length and tensor byte counts. Both calls return 1 on success. */
int shader_gather_run(uint32_t rows, uint32_t cols, uint32_t count, const void *indices,
                      const void *input, void *output);

#endif
