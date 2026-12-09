/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_VIDEO_JPEG_ENCODE_H
#define SUNSTONE_A733_VIDEO_JPEG_ENCODE_H
#include <stddef.h>
#include <stdint.h>
#define A733_JPEG_ENCODE_RAW_BYTES 460800u
#define A733_JPEG_ENCODE_DMA_INPUT_BYTES 462848u
#define A733_JPEG_ENCODE_CAPACITY 1048576u /* the largest output capacity of a job */
#define A733_JPEG_ENCODE_MIN_CAPACITY 16384u /* the smallest: the header and a bounded file; a part that stops at the capacity fails the job */
#define A733_JPEG_ENCODE_HEADER_BYTES 623u
struct a733_jpeg_encode_job {
    const uint8_t *input;
    size_t input_bytes;
    uint64_t input_iova,output_iova;
    uint32_t input_capacity,output_capacity;
};
struct a733_jpeg_encode_ops {
    int (*now_us)(void *,uint64_t *);
    /* Authenticate the exact immutable job and inherited isolation first.
     * Return stable nonzero token before effects. All resources remain held. */
    int (*acquire)(void *,const struct a733_jpeg_encode_job *,uint64_t,uint64_t *);
    int (*prepare)(void *,uint64_t,const struct a733_jpeg_encode_job *,uint64_t);
    int (*read)(void *,uint64_t,uint32_t,uint32_t *,uint64_t);
    int (*write)(void *,uint64_t,uint32_t,uint32_t,uint64_t);
    /* Copy exactly bytes into private WB RAM, checking fault/status/guards
     * before and after bounded chunks. Return1 only after final digest. This
     * authorizes publication alone, never DMA reclamation or another job. */
    int (*copied)(void *,uint64_t,size_t,uint64_t);
    /* Optional: n offset and value pairs written in order under one hold of the register lock and one check of the
     * leases, which is the cost of a write when each is made alone (about 7 us on the board). Same authority and deadline
     * rules as write. NULL: the executor writes one pair per poll. */
    int (*write_many)(void *,uint64_t,const uint32_t (*)[2],unsigned,uint64_t);
    /* Optional, for frames after the first of a stream: under one hold, read the status word; when its nibble is 1,
     * acknowledge it, read the nibble clear and read the bit count. Returns 1 with the status word and the bit count
     * stored, 0 when the nibble is not 1 (the status stored, nothing written) and -1 on failure. */
    int (*finish)(void *,uint64_t,uint32_t *status,uint32_t *bits,uint64_t);
};
enum a733_jpeg_encode_state { A733_JPEG_ENCODE_NEW,A733_JPEG_ENCODE_ACQUIRE,
 A733_JPEG_ENCODE_PREPARE,A733_JPEG_ENCODE_RESET_READ,A733_JPEG_ENCODE_RESET_HIGH,
 A733_JPEG_ENCODE_RESET_REREAD,A733_JPEG_ENCODE_RESET_LOW,A733_JPEG_ENCODE_ENABLE_READ,
 A733_JPEG_ENCODE_ENABLE6,A733_JPEG_ENCODE_ENABLE_REREAD,A733_JPEG_ENCODE_ENABLE7,
 A733_JPEG_ENCODE_ENABLE_CHECK,A733_JPEG_ENCODE_PROGRAM,A733_JPEG_ENCODE_QUANT,
 A733_JPEG_ENCODE_STALE,A733_JPEG_ENCODE_CLEAR,A733_JPEG_ENCODE_CLEAN,
 A733_JPEG_ENCODE_TRIGGER,A733_JPEG_ENCODE_WAIT,A733_JPEG_ENCODE_ACK,A733_JPEG_ENCODE_ACKED,A733_JPEG_ENCODE_COUNT,
 A733_JPEG_ENCODE_COPY,A733_JPEG_ENCODE_COPIED,A733_JPEG_ENCODE_FAULT };
struct a733_jpeg_encode_run {
    struct a733_jpeg_encode_job job;
    struct a733_jpeg_encode_ops ops;
    void *context;
    uint64_t token,deadline,last_now;
    uint32_t value,status;
    size_t jpeg_bytes;
    uint32_t bits;
    unsigned index;
    enum a733_jpeg_encode_state state;
};
extern const uint8_t a733_jpeg_encode_header[A733_JPEG_ENCODE_HEADER_BYTES];
extern const uint32_t a733_jpeg_encode_quant[128];
/* Completion: WAIT reads the status word until its low nibble is nonzero (an owner that waits for the encoder's
 * interrupt, INTID 80, polls once after it). A finish value of 1 is acknowledged by writing it back to 0xb1c, which
 * the executor already uses to clear stale status, and the next read must show the nibble clear; that drops the
 * level-triggered interrupt line before the bit count is read. */
/* One privileged serialized caller, fresh zeroed storage, VGA640x480 NV12,
 * stride640/quality75. No CPU entropy or numerical qualification oracle.
 * Terminal states never permit releasing hardware, mappings or memory. */
int a733_jpeg_encode_begin(struct a733_jpeg_encode_run *,const struct a733_jpeg_encode_ops *,
    void *,const struct a733_jpeg_encode_job *,uint64_t);
int a733_jpeg_encode_poll(struct a733_jpeg_encode_run *);
/* The batch that starts one more picture on an encoder that the first picture's full sequence (resets, enables, quantiser,
 * the programming words) has already set up: the words that depend on the job (the three picture addresses, the output start
 * and end and its capacity), the output bit position that the part advances as it writes (0xb88: left alone it carries over
 * from the previous picture and the file grows, which the first board stream showed), and then the trigger, 8 pairs. Nothing
 * else is written: the register file afterwards is the one the full sequence makes for the same job
 * (checks/video-encode-stream.py proves it against a model, and derives the set of job words by comparing two jobs). */
#define A733_JPEG_ENCODE_FRAME_PAIRS 8u
void a733_jpeg_encode_frame_pairs(const struct a733_jpeg_encode_job *,uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS][2]);
/* The jpeg file size in bytes from the bit count read at completion (the header, the entropy data and the end-of-image
 * marker the part does not write), or 0 when the count is outside the part's rules for a job of this capacity. */
size_t a733_jpeg_encode_file_bytes(uint32_t bits,uint32_t capacity);
#endif
