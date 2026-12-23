#ifndef SUNSTONE_CODEC_RETURN_CHECK_H
#define SUNSTONE_CODEC_RETURN_CHECK_H

#include "sunstone_video_decode.h"

/* The report precedes the packed pixels in the report memory.
 * Counter stamps are at 24 MHz. */
#define VDEC_SEQUENCE_MAGIC UINT32_C(0x51454456)
struct vdec_sequence_report {
    uint32_t magic, codec, pictures, picture_bytes;
    int32_t opened, decoded, closed;
    uint32_t fault, fault_value, stray;
    uint64_t requested;
    struct ss_video_decode_frame frame[2];
};
_Static_assert(sizeof(struct vdec_sequence_report)==112, "host.py checks the report wire layout");

#endif
