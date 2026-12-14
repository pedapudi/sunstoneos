/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_A733_CAMERA_PLATFORM_H
#define SUNSTONE_A733_CAMERA_PLATFORM_H
#include <stdint.h>

#define A733_CAMERA_COMMON_BASE UINT64_C(0x05810000)
struct a733_camera_platform_ops {
    int (*now_us)(void *,uint64_t *);
    /* Ordered aligned 32-bit Device accesses relative to COMMON_BASE; read
     * offsets 0,4,0x100,0x200,0x300,0x1000,0x1400,0x1800 only; write 0/4 only.
     * Return 1 or -1; successful writes include a completion barrier.
     */
    int (*read)(void *,uint16_t off,uint32_t *,uint64_t);
    int (*write)(void *,uint16_t off,uint32_t,uint64_t);
};
enum a733_camera_platform_state {
    A733_CAMERA_PLATFORM_NEW,
    A733_CAMERA_PLATFORM_CHECK,A733_CAMERA_PLATFORM_PROGRAM,
    A733_CAMERA_PLATFORM_CALIBRATE,A733_CAMERA_PLATFORM_VERIFY,
    A733_CAMERA_PLATFORM_ACTIVE,A733_CAMERA_PLATFORM_FAULT
};
struct a733_camera_platform {
    struct a733_camera_platform_ops ops;
    void *context;
    uint64_t now,deadline;
    uint32_t observed[8],saved,calibration;
    enum a733_camera_platform_state state;
    uint8_t index,phase,initialized;
};
/* Fresh zeroed storage, one serialized privileged owner; no callback reentry.
 * Fixed cold analog setup for link mode 0, raw trim 0xb00, software SET=0x10.
 * ACTIVE means software-mode RESULT/FLAG and control readbacks passed, not
 * hardware qualification or capture readiness. Ownership remains retained.
 * No inherited-state adoption, shutdown, retry, lease release or IOMMU changes.
 */
int a733_camera_platform_init(struct a733_camera_platform *,
    const struct a733_camera_platform_ops *,void *context);
int a733_camera_platform_open(struct a733_camera_platform *,uint64_t deadline);
/* At most one MMIO operation per poll plus monotonic time checks. */
int a733_camera_platform_poll(struct a733_camera_platform *);
#endif
