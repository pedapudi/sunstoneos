#ifndef SUNSTONE_SH_EVAL_H
#define SUNSTONE_SH_EVAL_H

#include <stdint.h>
#include <stddef.h>

/* Host-only instruction check for compiled image kernels. Bind each image
 * descriptor by vec4 uniform index. Supply distinct 32-bit virtual bases
 * so a missing plane address is visible even on the first channel. */
struct sh_view {
    uint32_t slot, base;
    uint8_t *data;
    size_t bytes;
    int writable;
};

/* State includes any shader prologue. Pass the active instruction count,
 * excluding fetch padding. The budget counts steps across all threads.
 * Zero means unsupported encoding, invalid access or budget exhaustion.
 * Discard partial outputs on failure. This checks arithmetic and addresses.
 * It does not check packet admission, scheduling or uninitialized lane use.
 * FP32 assumes round-to-nearest (plus round-toward-zero ADD) and fused MAD.
 * DP4 uses pairwise sums. Its internal rounding on silicon is unknown.
 * Raw word shifts use five count bits in replay. The compiler selects a
 * defined result for oversized counts. Only that result is device-tested.
 * F2I (truncating) and F2IRND (ties-to-even) saturate to integer range and
 * map NaN to zero. Packed F16 lane-converter unpack/pack, R16F image loads
 * and CONVERT flush binary16 subnormals to zero, saturate overflow to
 * +-65504 and reject non-finite binary16 inputs. Host roots, reciprocals, exponentials and
 * folded two-factor DIV/LOG2/SIN pairs (1-lane or interleaved 2-lane) yield
 * ideal host results that can differ from device instructions in the low
 * bits; folded pairs clobber unspecified factor lanes with quiet NaN. */
int sh_run(const uint32_t *code, size_t instructions, const uint32_t *state, size_t words,
           const struct sh_view *views, size_t count, uint64_t *budget);

#endif
