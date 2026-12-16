/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_A733_USB2_PLATFORM_H
#define SUNSTONE_A733_USB2_PLATFORM_H
#include "a733_pmic.h"
#include "a733_typec.h"
#include "a733_fault_block.h"
#define A733_USB2_SUPPLIES 5u
/* Cold, direct USB2 host on TYPEC24. The immutable admission authenticates
 * V1.2 wiring, measured supply stability, independent recovery and exclusion
 * of every remote/secure/IRQ/DMA owner. PCK7/8 and SERDES 100 MHz are inherited
 * ON. Local USB2 reset/gates start off. No reset proves DMA drain.
 */
/* No deadline: beyond any reading of the microsecond clock (the 24 MHz counter / 24), and still convertible back to
 * counter ticks without overflow. */
#define A733_USB2_NO_DEADLINE (UINT64_MAX/24)
struct a733_usb2_platform_config {
    uint64_t owner,identity;
    unsigned pck_client,superspeed,companion_root;
    unsigned topology_mode; /* 0 legacy, 1 direct, 2 one self-powered root hub. */
    uint32_t fabric[3],fabric_hz[3]; /* AHB/NSI/MBUS exact held profiles. */
    uint32_t revision; /* The admitted DWC_usb31 release, checked after power; 0 admits any supported release as read. */
};
struct a733_usb2_platform_ops {
    int (*now)(void *,uint64_t *);
    int (*current)(void *);
    int (*enter)(void *,uint64_t);
    void (*leave)(void *);
    void (*retain)(void *);
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,uint32_t);
    int (*outside)(void *,const void *,size_t);
    int (*read16)(void *,uintptr_t,uint16_t *);
    int (*write16)(void *,uintptr_t,uint16_t);
};
enum a733_usb2_result { A733_USB2_PENDING,A733_USB2_READY,A733_USB2_BUSY,
    A733_USB2_INVALID,A733_USB2_RETAINED };
struct a733_usb2_platform {
    struct a733_usb2_platform *self;
    struct a733_usb2_platform_config config;
    struct a733_usb2_platform_ops ops;
    void *cookie;
    struct a733_clock_leases *clocks;
    struct a733_rail_leases *rails;
    struct a733_pmic *pmic;
    struct a733_gpu_resource_manager *pck;
    struct a733_typec *typec;
    struct a733_clock_token clock;
    struct a733_rail_token rail;
    struct a733_gpu_resource_lease pck_lease;
    struct a733_pmic_lifetime pmic_lifetime;
    struct a733_pmic_request request;
    struct a733_pmic_snapshot supplies[A733_USB2_SUPPLIES+1];
    struct a733_typec_token attachment;
    atomic_uint busy;
    uint64_t deadline,last_now;
    unsigned phase,supply_index,held,failed,clock_retained,rail_retained;
    uint64_t phase_at; /* last_now when the current phase began: the start of CLOCKS' hold and of GLOBAL's reset wait. */
    uint32_t fault_order; /* a733_fault_order.h: taken at the first fault */
    enum a733_fault_block block; /* what the first fault did to the host's own gates and reset */
    unsigned serdes_step; /* The SERDES phase's step; see serdes() in a733_usb2_platform.c. */
    unsigned ss_phase,ss_failed;uint64_t ss_wait;
    /* The host is returning (a733_usb2_native_halt): its attachment no longer matters. A cable pulled now, and VBUS with
     * it, leaves the controller's clocks and registers as they are, so the return goes on. */
    unsigned returning;
    unsigned stop_phase,ss_stop_phase,ss_published;
    uint32_t ss_rtc_before,ss_dwc_before;
    uint32_t revision; /* The DWC_usb31 VER_NUMBER as read in the CLOCKS phase; 0 before. */
    /* For the host's failure report: PHY_CTRL (PHY+0x10) and RST_CTRL (PHY+0x28) as found and after PHY_SETUP, and GCTL
     * and GUSB2PHYCFG after GLOBAL. */
    uint32_t phy_ctl_found,phy_rst_found,phy_ctl_after,phy_rst_after,gctl_after,gusb2phycfg_after,rtc_serdes_found;
    /* The USB2 block's clock, reset and route words as BASELINE found them (CCU 0x1348, 0x1350, 0x1354, 0x135c, 0x1364
     * and 0x06c00008), a diagnostic. */
    uint32_t baseline_found[6];
    /* The first fault: its source line in a733_usb2_platform.c, and whether the Type-C provider was already revoked. */
    unsigned fault_line,fault_revoked;
    uint32_t check_address,check_value; /* The first register check that read a value outside its mask: a diagnostic. */
    uint64_t stop_deadline,ss_stop_wait;
};
/* Zero private platform-lifetime storage before concurrency; dependencies use
 * one clock, registry, rail ledger and register mutex. One designated task owns
 * every host call. Type-C and its power task must continue independently.
 * All outputs and caller buffers exclude the complete private object graph.
 */
int a733_usb2_platform_init(struct a733_usb2_platform *,const struct a733_usb2_platform_config *,
    const struct a733_usb2_platform_ops *,void *,struct a733_clock_leases *,
    struct a733_rail_leases *,struct a733_pmic *,struct a733_gpu_resource_manager *,struct a733_typec *);
enum a733_usb2_result a733_usb2_platform_poll(struct a733_usb2_platform *);
/* Concurrent Type-C publication may return 0; issue no controller/ring access
 * until 1. Pin first attachment; never adopt a replacement. No MMIO here.
 */
int a733_usb2_platform_live(struct a733_usb2_platform *,uint64_t generation,uint64_t deadline);
int a733_usb2_platform_outside(struct a733_usb2_platform *,const void *,size_t);
/* 1 while the platform waits in its ATTACH phase for the Type-C provider's first publication, which
 * the provider announces to the host task; the host then has no earlier deadline. */
int a733_usb2_platform_attaching(const struct a733_usb2_platform *);
void a733_usb2_platform_lost(struct a733_usb2_platform *);
/* Original host task, after controller DMA and IRQ quiescence. Restores only
 * owned local controls and reaps its PMIC observation; shared leases remain.
 * Returns 1 stopped, 0 pending, -1 fault. The deadline is never extended. */
int a733_usb2_platform_stop(struct a733_usb2_platform *,uint64_t deadline);
/* Exact native register/field allowlist shared with source checks. */
uint32_t a733_usb2_platform_mask(uintptr_t);
int a733_usb2_platform_address(uintptr_t,unsigned writing);
#endif
