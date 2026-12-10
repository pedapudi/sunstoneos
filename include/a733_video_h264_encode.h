/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_VIDEO_H264_ENCODE_H
#define SUNSTONE_A733_VIDEO_H264_ENCODE_H
#include <stddef.h>
#include <stdint.h>
/* One IDR picture followed by P pictures. The pinned library inserts its next
 * IDR after 30 pictures, so one sequence never exceeds that key interval. */
#define A733_H264_ENCODE_GOP_FRAMES 30u
/* ENC STMVSIZE at 0xb8c takes the ring capacity in bits. DMA backing is page-aligned. */
#define A733_H264_ENCODE_MAX_RING_BYTES (UINT32_MAX / 8u & ~4095u)
/* The picture sizes the executor admits. The pinned library fails to initialise below 72 by 48 and its harness has only been
 * compared from 96 by 48 up, so smaller pictures are refused; the largest is the 36,864 macroblocks of H.264 level 5.2
 * (4096 by 2304). Odd sides are refused: the stream crops in units of two pixels. */
#define A733_H264_ENCODE_MIN_WIDTH 96u
#define A733_H264_ENCODE_MIN_HEIGHT 48u
#define A733_H264_ENCODE_MAX_MACROBLOCKS 36864u
/* Byte sizes of the device-side buffers of a picture size, from the library's allocation code (H264InitVer2 at 0x24b8c,
 * 0x2516c, 0x2528c, 0x25344). recon holds the luma plane (recon_y) and then the chroma plane; both reconstruction buffers and
 * both auxiliary and line buffers have these sizes. input is the extent of the planes of one source picture. */
struct a733_h264_encode_sizes {uint32_t input,recon,recon_y,aux,line,misc;};
/* Fills the sizes and returns 1, or returns 0 when the picture is outside the executor's parameters. */
int a733_h264_encode_sizes(uint32_t width,uint32_t height,uint32_t stride,uint32_t format,struct a733_h264_encode_sizes *);
/* The level_idc written to the stream: the smallest level from 3.1 up that holds the picture at 30 frames per second. */
uint32_t a733_h264_encode_level(uint32_t width,uint32_t height);
/* The miscellaneous buffer's contents before each picture (h264EncFrame at 0x2b2dc, the table the device's rate unit reads for each
 * macroblock row): 512 bytes that the library takes as per-row weights, zero for the uniform case this encoder always runs, then
 * for each row but the last the running total of the weights scaled by six factors, six 16-bit words in the order the library
 * writes them. bytes is sizes.misc; the buffer is the device's memory, written by the CPU and then made visible to the device. */
void a733_h264_encode_misc(uint32_t height,uint8_t *misc,uint32_t bytes);
#define A733_H264_ENCODE_HEADERS_MAX 48u
/* Writes the AnnexB sequence and picture parameter sets of a picture size and returns their length, or 0 if outside. */
size_t a733_h264_encode_headers(uint32_t width,uint32_t height,uint8_t out[A733_H264_ENCODE_HEADERS_MAX]);
/* Device reconstruction/auxiliary formats remain opaque: these extents are not linear copied NV12 output. */
enum a733_h264_encode_buffer { A733_H264_ENCODE_INPUT0,A733_H264_ENCODE_INPUT1,
 A733_H264_ENCODE_RING,A733_H264_ENCODE_RECON0,A733_H264_ENCODE_RECON1,
 A733_H264_ENCODE_AUX0,A733_H264_ENCODE_AUX1,A733_H264_ENCODE_LINE0,
 A733_H264_ENCODE_LINE1,A733_H264_ENCODE_MISC,A733_H264_ENCODE_BUFFERS };
struct a733_h264_encode_span {uint64_t iova,bytes;};
/* Picture k reads input[k&1] and writes RECON/AUX k&1; P pictures reference
 * the other pair. frames counts the whole sequence, 1..A733_H264_ENCODE_GOP_FRAMES. */
struct a733_h264_encode_job {
    const uint8_t *input[2];
    struct a733_h264_encode_span buffers[A733_H264_ENCODE_BUFFERS];
    unsigned frames;
    uint32_t picture_bytes; /* largest Annex B access unit, including parameter sets */
    uint32_t width,height,stride,format; /* format: the A733_JPEG_FORMAT_* codes, shared with the picture encoder */
};
/* Each picture starts after its predecessor's copied range. The ring is
 * reused only after that copy completes, and restarts at offset zero instead
 * of letting the device wrap. Failure freezes all spans and speculative
 * reference state through power removal. */
struct a733_h264_encode_ops {
    int (*now_us)(void *,uint64_t *);
    int (*acquire)(void *,const struct a733_h264_encode_job *,uint64_t,uint64_t *);
    int (*prepare)(void *,uint64_t,const struct a733_h264_encode_job *,uint64_t);
    int (*prime)(void *,uint64_t,unsigned,size_t,uint64_t);
    int (*read)(void *,uint64_t,uint32_t,uint32_t *,uint64_t);
    int (*write)(void *,uint64_t,uint32_t,uint32_t,uint64_t);
    int (*copied)(void *,uint64_t,unsigned,size_t,size_t,uint64_t);
    /* Optional: n words under one register-lock hold. A predicted picture that follows a predicted picture starts with it. */
    int (*write_many)(void *,uint64_t,const uint32_t (*)[2],unsigned,uint64_t);
};
enum a733_h264_encode_state { A733_H264_ENCODE_NEW,A733_H264_ENCODE_ACQUIRE,
 A733_H264_ENCODE_PREPARE,A733_H264_ENCODE_PRIME,A733_H264_ENCODE_RESET_READ,
 A733_H264_ENCODE_RESET_HIGH,A733_H264_ENCODE_RESET_REREAD,A733_H264_ENCODE_RESET_LOW,
 A733_H264_ENCODE_ENABLE_READ,A733_H264_ENCODE_ENABLE6,A733_H264_ENCODE_ENABLE_REREAD,
 A733_H264_ENCODE_ENABLE7,A733_H264_ENCODE_ENABLE_CHECK,A733_H264_ENCODE_PROGRAM,
 A733_H264_ENCODE_STALE,A733_H264_ENCODE_CLEAR,A733_H264_ENCODE_CLEAN,
 A733_H264_ENCODE_HEADER_READY,A733_H264_ENCODE_HEADER_DATA,A733_H264_ENCODE_HEADER_COMMAND,
 A733_H264_ENCODE_TRIGGER,A733_H264_ENCODE_WAIT,A733_H264_ENCODE_COUNT,
 A733_H264_ENCODE_COPY,A733_H264_ENCODE_COPIED,A733_H264_ENCODE_FAST,A733_H264_ENCODE_FAULT };
struct a733_h264_encode_run {
    struct a733_h264_encode_ops ops;
    struct a733_h264_encode_job job;
    void *context;
    uint64_t token,deadline,last_now;
    size_t cursor,end;
    uint32_t value,status;
    unsigned ordinal,index,headers,fast; /* headers: bytes of the sequence and picture parameter sets, ahead of the first picture */
    enum a733_h264_encode_state state;
};
/* Writes the AnnexB start code, NAL header and CPU-written slice header bits
 * of picture ordinal; returns 10 for the IDR, 9 for a P picture, 0 if invalid. */
size_t a733_h264_encode_prefix(unsigned,uint8_t [10]);
/* Word index of the A733_H264_ENCODE_PAIRS programming words of picture ordinal that starts at ring offset cursor, in the
 * order the library writes them: its register offset and value. */
#define A733_H264_ENCODE_PAIRS 68u
void a733_h264_encode_pair(const struct a733_h264_encode_job *,unsigned ordinal,size_t cursor,unsigned index,
    uint32_t *offset,uint32_t *value);
/* The words that differ between two consecutive predicted pictures (the source planes, the reference and reconstruction pair,
 * the two auxiliary buffers and the bitstream writer's four words, which the device advances while it writes and so every picture restarts), in the order of the full sequence: A733_H264_ENCODE_FAST_PAIRS of them. */
#define A733_H264_ENCODE_FAST_PAIRS 13u
void a733_h264_encode_fast_pairs(const struct a733_h264_encode_job *,unsigned ordinal,size_t cursor,uint32_t pairs[A733_H264_ENCODE_FAST_PAIRS][2]);
/* Ring offset of the picture after one ending at end. */
size_t a733_h264_encode_cursor(const struct a733_h264_encode_job *,size_t end);
int a733_h264_encode_begin(struct a733_h264_encode_run *,const struct a733_h264_encode_ops *,
    void *,const struct a733_h264_encode_job *,uint64_t);
int a733_h264_encode_poll(struct a733_h264_encode_run *);
/* The next picture reads the source at device address input_iova (anywhere inside the input the caller mapped; both pictures of the
 * pair may be the same place). Only a copied picture permits submission of the next one; the caller
 * separately owns copied-output ACK/backpressure. No retry or reset-on-fault. */
int a733_h264_encode_next(struct a733_h264_encode_run *,uint64_t input_iova);
#endif
