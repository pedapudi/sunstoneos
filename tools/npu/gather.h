#ifndef SUNSTONE_NPU_GATHER_H
#define SUNSTONE_NPU_GATHER_H

#include "npucc.h"

/* Runtime indices use the signed NBG buffer format numbers. Invalid
 * indices read row zero and mask the result to zero. The shader has no error
 * port. A constant table instead contains checked INT32 values. */
enum gather_indices { GATHER_CONSTANT, GATHER_I32 = 8, GATHER_I64 = 10 };
size_t npu_encode_gather(struct npu_buffer, unsigned rank, const uint32_t *sizes, unsigned axis,
                         unsigned index_rank, const uint32_t *shape, uint32_t count,
                         unsigned type, enum gather_indices format, const void *table);

enum { SHADER_GATHER_STATE_BYTES = 512 };
int gather_table_valid(const void *table, uint32_t rows, uint32_t count);
static inline uint32_t shader_gather_bytes(enum gather_indices format)
{
    return 16 * (format == GATHER_CONSTANT ? 11 : format == GATHER_I32 ? 14 : format == GATHER_I64 ? 18 : 0);
}

/* Gather the same rows from each matrix of 2- or 4-byte cells.
 * Code is padded to a 256-byte fetch boundary. State excludes graph
 * initialization commands. */
int shader_gather(uint32_t batch, uint32_t rows, uint32_t cols, uint32_t count,
                  uint32_t cell, enum gather_indices format, uint32_t *program,
                  uint32_t state[SHADER_GATHER_STATE_BYTES / 4]);

/* Supply disjoint packed buffers. The caller checks the graph encoding,
 * index table length and tensor byte counts. Both calls return 1 on success. */
int shader_gather_run(uint32_t batch, uint32_t rows, uint32_t cols, uint32_t count,
                      uint32_t cell, enum gather_indices format, const void *indices, const void *input, void *output);

/* A tuple selects one packed row. GatherElements supplies a different
 * one-component tuple for every column of that row. */
struct gather_layout {
    uint32_t batch, rows, cols, count, cell, depth, dims[6];
    enum gather_indices format;
    unsigned elements, axis;
};
size_t npu_encode_index(struct npu_buffer, unsigned elements, unsigned axis, unsigned rank,
                        const uint32_t *sizes, unsigned index_rank, const uint32_t *shape,
                        unsigned type, enum gather_indices format, struct gather_layout *layout);
enum { INDEX_STATE_BYTES = (6 + 8*6 + 8 + 74)*4 };
uint32_t shader_index_bytes(const struct gather_layout *);
/* A shared plane table selects the same rows from every batch. */
void shader_index(const struct gather_layout *, int shared, uint32_t *code, uint32_t *state);
void shader_index_run(const struct gather_layout *, const void *indices, const void *input, void *output);

#endif
