#ifndef SUNSTONE_CODEC_RETURN_CHECK_H
#define SUNSTONE_CODEC_RETURN_CHECK_H

#include <stdint.h>

/* The report precedes the packed pixels in the report memory.
 * Counter stamps are at 24 MHz. */
#define VDEC_SEQUENCE_MAGIC UINT32_C(0x51454456)
struct vdec_sequence_frame {
    uint64_t trigger, irq, copied;
    uint32_t status, unused;
};
struct vdec_sequence_report {
    uint32_t magic, codec, pictures, picture_bytes;
    int32_t opened, decoded, closed;
    uint32_t fault, fault_value, stray;
    uint64_t requested;
    struct vdec_sequence_frame frame[2];
};
_Static_assert(sizeof(struct vdec_sequence_report)==112, "host.py checks the report wire layout");

/* Decode the stream (Annex B, prefixed by the first picture's byte count for HEVC) into the report and the pixels
 * behind it, report_bytes in all. Both are the caller's memory, kept until the call returns nonzero: 1 decoded, 0
 * pending (call again after ss_video_decode_wait), -1 refused or failed (apps/os/video_decode.c). */
#include <stddef.h>
int vdec_check_sequence(const void *stream, size_t stream_bytes, void *report, size_t report_bytes);

#endif
