/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_VIDEO_ENCODE_PLATFORM_H
#define SUNSTONE_A733_VIDEO_ENCODE_PLATFORM_H
#include "a733_video_jpeg_encode.h"
#include "a733_video_unit.h"
/* Encoder authority. Parent/fabric/rail/IRQ80/master3 leases and the initial all-master transaction/walk drain
 * are external admission facts; readback does not establish them. A start of A733_VIDEO_INHERITED adopts powered
 * hardware (the application's own start). A start of A733_VIDEO_COLD_NS_ROM, at the vendor point (module
 * A733_VIDEO_VENDOR_MODULE, module_hz A733_VIDEO_VENDOR_HZ), starts the encoder from the boot ROM's state like the
 * decoder's: it needs row, the consumer's registered domain-3 row (a733_power_domain_row_init), whose rail token
 * holds DCDC2, and programs PLL_VE1, which then is an exclusive scope (a733_encode_platform_exclusive). Every
 * lease persists through power removal until a733_video_encoder_close; neither copied output nor caller ACK
 * permits release or reuse. */
struct a733_encode_platform_config {
    struct a733_clock_leases *clocks;
    struct a733_clock_token clock;
    struct a733_gpu_resource_manager *power;
    struct a733_gpu_resource_lease pck;
    unsigned power_client;
    uint64_t owner,handoff;
    uint32_t module,module_hz,fabric[3],fabric_hz[3];
    enum a733_video_start start;
    struct a733_power_domain_row *row;
};
struct a733_encode_platform_ops {
    int (*now_us)(void *,uint64_t *);
    int (*admit)(void *,const struct a733_encode_platform_config *,const struct a733_jpeg_encode_job *,uint64_t,uint64_t *);
    int (*memory)(void *,uint64_t,const struct a733_jpeg_encode_job *,uint64_t);
    int (*copied)(void *,uint64_t,size_t,uint64_t);
    int (*enter)(void *,uint64_t);
    int (*leave)(void *);
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,unsigned,uint32_t);
    /* Optional: a plain per-core clock for the PLL lock-wait gaps (struct a733_video_unit_ops); NULL uses now_us. */
    int (*spin_now_us)(void *,uint64_t *);
    /* Optional: the batch write of a733_video_unit_ops (a733_encode_native_write_batch). */
    int (*write_batch)(void *,uintptr_t,const uint32_t (*)[2],unsigned);
};
/* IOMMU master of the encoder (sun60iw2p1.dtsi ve2 node: iommus = <&mmu_aw 3 1>), as a master bit. */
#define A733_VIDEO_ENC_MASTERS 0x0008u
/* Codec-neutral encoder sequencing on the shared VE resource core: admission,
 * inherited powered baseline, identity and memory. Each codec binding binds
 * and compares its own typed job and passes it through admit and memory. */
struct a733_video_encoder {
    struct a733_video_unit unit;
    struct a733_encode_platform_config config;
    int (*admit)(void *,const struct a733_encode_platform_config *,const void *,uint64_t,uint64_t *);
    int (*memory)(void *,uint64_t,const void *,uint64_t);
    void *context;
    unsigned bound,checked,prepared;
    /* The cold start and close (a733_video_encoder_open, a733_video_encoder_close). */
    uint64_t version;
    unsigned admitted,cold_step,requested,quiesced,rom_checked;
    struct a733_video_cold_record cold;
};
/* The cold start's open, in the vendor's order (cedar_ve.c enable_cedar_hw_clk), the same sequence and return values
 * as a733_video_decoder_open (include/a733_video_platform.h) on domain 3: a read-only entry, the row request, hold A
 * (the MBUS clock gate, reset release, bus gate, PLL_VE1 up to lock enable), the lock wait without the register lock,
 * hold B (PLL output gate, module gate, the powered baseline, the VCU pulse), then the identity. d is the deadline of
 * every call until the open ends. A733_VIDEO_OPEN_REFUSED and A733_VIDEO_OPEN_FAULT are the decoder's. */
int a733_video_encoder_open(struct a733_video_encoder *,uint64_t d);
int a733_video_encoder_cancel(struct a733_video_encoder *);
/* The close of a started (faulted 0) or failed (faulted 1) encoder: module gate, bus gate, reset, then PLL_VE1's output
 * gate, lock enable, enable and LDO, in one register-lock hold. 1 closed, 0 busy lock, -1 refused.
 * Only a clean close permits another open. */
int a733_video_encoder_close(struct a733_video_encoder *,uint64_t d,unsigned faulted);
/* The exclusive scopes to acquire with a733_encode_platform_scopes' shared ones: VE_ENC, and PLL_VE1 for a cold
 * start at the vendor point. 0 for a refused configuration. */
a733_clock_mask_t a733_encode_platform_exclusive(const struct a733_encode_platform_config *);
/* JPEG binding. */
struct a733_encode_platform {
    struct a733_video_encoder encoder;
    struct a733_encode_platform_ops ops;
    struct a733_jpeg_encode_job job;
    void *cookie;
};
int a733_encode_platform_scopes(const struct a733_encode_platform_config *,a733_clock_mask_t *);
int a733_encode_platform_init(struct a733_encode_platform *,const struct a733_encode_platform_config *,
    const struct a733_encode_platform_ops *,void *);
const struct a733_jpeg_encode_ops *a733_encode_platform_jpeg_ops(void);
/* Actual lowest native policy; exact encoder/clock/PCK/GIC addresses only.
 * Require identity-mapped Device-nGnRnE. No authority is acquired here.
 * Writes accept width 4 only. */
/* The native read allowlist as a pure rule, for the native read and the models: 1 readable. */
int a733_encode_read_allowed(uintptr_t);
/* The JPEG binding's write allowlist, a window offset, as a pure rule: 1 writable. */
int a733_encode_jpeg_write_allowed(uint32_t);
int a733_encode_native_read(void *,uintptr_t,uint32_t *);
/* The CCU write rule of the cold start and close (a733_video_platform_write_policy's counterpart). */
int a733_encode_ccu_write_policy(uintptr_t,unsigned,uint32_t,int (*read)(void *,uintptr_t,uint32_t *),void *,uint32_t *owned);
int a733_encode_native_write(void *,uintptr_t,unsigned,uint32_t);
/* The JPEG window's batch write: every offset allowlisted (a733_encode_jpeg_write_allowed) and the pages checked once, plain
 * stores to the Device mapping and one barrier after the last. */
int a733_encode_native_write_batch(void *,uintptr_t base,const uint32_t (*)[2],unsigned);
#endif

/* H.264 binding of the same encoder sequencing and leases. Its job, prime
 * and copy contracts stay typed; no JPEG job is presented or fabricated. */
#ifndef SUNSTONE_A733_H264_ENCODE_PLATFORM_H
#define SUNSTONE_A733_H264_ENCODE_PLATFORM_H
#include "a733_video_h264_encode.h"
struct a733_h264_encode_platform_ops {
 int (*now_us)(void *,uint64_t *);
 int (*admit)(void *,const struct a733_encode_platform_config *,const struct a733_h264_encode_job *,uint64_t,uint64_t *);
 int (*memory)(void *,uint64_t,const struct a733_h264_encode_job *,uint64_t);
 int (*prime)(void *,uint64_t,unsigned,size_t,uint64_t);
 int (*copied)(void *,uint64_t,unsigned,size_t,size_t,uint64_t);
 int (*enter)(void *,uint64_t);
 int (*leave)(void *);
 int (*read)(void *,uintptr_t,uint32_t *);
 int (*write)(void *,uintptr_t,unsigned,uint32_t);
};
struct a733_h264_encode_platform {
 struct a733_video_encoder *encoder,own; /* own unless attached to the service's shared encoder */
 struct a733_h264_encode_platform_ops ops;
 struct a733_h264_encode_job job;
 void *cookie;
 unsigned bound;
};
int a733_h264_encode_platform_init(struct a733_h264_encode_platform *,
 const struct a733_encode_platform_config *,const struct a733_h264_encode_platform_ops *,void *);
/* The binding on an encoder another binding started and owns (the OS service's, one cold start for both codecs): only prime and
 * copied are needed; the shared encoder's own admission and memory callbacks judge the job. */
int a733_h264_encode_platform_attach(struct a733_h264_encode_platform *,struct a733_video_encoder *,
 const struct a733_h264_encode_platform_ops *,void *);
const struct a733_h264_encode_ops *a733_encode_platform_h264_ops(void);
int a733_encode_h264_native_write(void *,uintptr_t,unsigned,uint32_t);
#endif
