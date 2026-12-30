#ifndef SUNSTONE_SH_EVAL_H
#define SUNSTONE_SH_EVAL_H

#include <stdint.h>
#include <stddef.h>

/* Host-only instruction check for integer image kernels. Bind each image
 * descriptor by vec4 uniform index. Supply distinct 32-bit virtual bases
 * so a missing plane address is visible even on the first channel. */
struct sh_view {
    uint32_t slot, base;
    uint8_t *data;
    size_t bytes;
    int writable;
};

/* State starts at the shader prologue. Pass the active instruction count,
 * excluding fetch padding. The budget counts steps across all threads.
 * Zero means unsupported encoding, invalid access or budget exhaustion.
 * Discard partial outputs on failure. This checks arithmetic and addresses
 * in compiler output, not packet admission or uninitialized lane use. */
int sh_run(const uint32_t *code, size_t instructions, const uint32_t *state, size_t words,
           const struct sh_view *views, size_t count, uint64_t budget);

#endif
