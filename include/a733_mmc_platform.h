#ifndef SUNSTONE_A733_MMC_PLATFORM_H
#define SUNSTONE_A733_MMC_PLATFORM_H
#include "a733_clock_leases.h"
#include "a733_pins.h"
#include "a733_pmic.h"
#include "sunxi_mmc.h"
enum a733_mmc_emmc_host { A733_MMC_EMMC_SDC2=0, A733_MMC_EMMC_SDC3=1 };
/* Controller slot of a validated selection: SDC0 for SD, SDC2 or SDC3 for eMMC.
 * The slot fixes the register aperture, module clock, bus gate and GIC bit. */
static inline unsigned a733_mmc_slot(enum sunxi_mmc_kind kind,enum a733_mmc_emmc_host host)
{return kind==SUNXI_MMC_SD?0:host==A733_MMC_EMMC_SDC3?3:2;}
#define A733_MMC_BASE(slot) (UINT32_C(0x04020000)+(uint32_t)(slot)*0x1000u)
#define A733_MMC_MODULE(slot) (UINT32_C(0x02002d00)+(uint32_t)(slot)*0x10u)
#define A733_MMC_BUS(slot) (A733_MMC_MODULE(slot)+0xcu)
#define A733_MMC_GIC_BIT(slot) (UINT32_C(1)<<((slot)+1)) /* GIC enable word 0x118. */
/* Private, permanent provider. SD selects SDC0; eMMC explicitly selects SDC2
 * or SDC3. Zero preserves the existing default SDC2 selection.
 * Default APIs are read-only. A separate actual storage update service may bind
 * a permanent range owner. Only the completed, read-only SD high-speed path
 * supports terminal close; no power change, recovery or raw-command API exists. */
struct a733_mmc_platform_config {
    uint64_t owner, handoff, topology, deadline_us, lifetime_deadline_us;
    enum sunxi_mmc_kind kind;
    uint32_t voltage_mask;
    enum sunxi_mmc_sd_profile sd_profile; /* SD only; default0 unchanged. UHS-I
     * switches PF to 1.8 V once; only whole-board power removal restores 3.3 V. */
    /* Exact inherited AHB/NSI/MBUS selector/divider profiles and rates. */
    uint32_t fabric[3], fabric_hz[3];
    /* SD: PF0..6. eMMC: PC0,1,5,6,8,9,10,11,13,14,15,16.
     * Expected mux is input or disabled. Desired route is fixed by this API;
     * caller supplies source-qualified drive/pull fields. Reset is never driven. */
    struct a733_pin_config expected[12], desired[12];
    enum a733_mmc_emmc_host emmc_host; /* SD requires zero. eMMC mux3/4 respectively. */
    /* NULL: reads use programmed I/O. Otherwise the IDMAC descriptor area
     * (sunxi_mmc.h): identity-mapped, non-cacheable, 64-byte aligned, outside
     * the result page [0x42000000, 0x42004000) and below 16 GiB; reads then
     * use IDMAC within the registered descriptor area. An exclusive SD HIGH_SPEED4
     * update service may bind; its writes remain authorized one-sector PIO. */
    volatile struct sunxi_mmc_dma_descriptor *dma;
    size_t dma_slots;
    uint8_t observe_s18;       /* SD high speed only: ACMD41 carries S18R and its S18A is recorded; no CMD11 (sunxi_mmc.h) */
    /* UHS-I profile only (design: docs/sd-card.md). sdr25_only: run SDR25 at 1.8 V and never try SDR104 or tuning.
     * start_1v8: the card still signals 1.8 V from an earlier lifetime; the platform moves the bank to 1.8 V before the core opens
     * (stage ENTER_1V8, with the card clock stopped) and the core identifies without CMD11 (sunxi_mmc_reenter). */
    uint8_t sdr25_only, start_1v8;
    /* Board description, UHS-I profile only: 1 when the board's PF bank supply is switchable (a 1.8 V rail the platform holds, CLDO5 for
     * VCC18-PF on the Orange Pi Zero 3W). The platform then puts the PF withstand mode (GPIO_POW_MOD_SEL bits 11:10) in adaptive mode
     * (01, its reset value and the value boot0 writes) at the open's baseline when it finds it fixed at 3.3 V (00 or 10) with the bank at
     * 3.3 V, and restores the field it found at close. 0: the bank is fixed; a fixed mode is respected and the card stays at 3.3 V. */
    uint8_t pf_switchable;
    uint16_t write_dma_segment;  /* 0 or SUNXI_MMC_BLOCK_BYTES, same as the core configuration. */
};
/* A classification of the SD0 pin states by the PF0..PF6 functions found, for apps/storage-read's admission; the
 * platform itself takes the pins from any state.
 * 1: input/disabled. 2: the fixed ROM JTAG route that FEL leaves, PF0/1/3/5
 * JTAG with PF2/4/6 disabled; not permission to take over a debugger, so the
 * caller's physical authority must exclude debug clients before this handoff.
 * 3: boot0's SD transfer route that a card boot leaves, PF0..PF5 in the SD
 * function with PF6 an input or disabled (boot/a733/stage2/admission.c); the
 * controller then comes with its bus open, and the open resets it. */
static inline unsigned a733_mmc_sd0_inherited_mux(const struct a733_pin_config *pins)
{
    static const uint8_t rom[7]={3,3,15,3,15,3,15};
    unsigned passive=1,jtag=1,boot0=1;
    for(unsigned i=0;i<7;++i){
        passive&=pins[i].function==0||pins[i].function==15;
        jtag&=pins[i].function==rom[i];
        boot0&=i<6?pins[i].function==2:pins[i].function==0||pins[i].function==15;
    }
    return passive?1:jtag?2:boot0?3:0;
}
enum a733_mmc_platform_result { A733_MMC_PENDING, A733_MMC_BUSY,
    A733_MMC_READY, A733_MMC_COMPLETE, A733_MMC_RETAINED, A733_MMC_INVALID,
    A733_MMC_CLOSED,
    /* A read failed in a way a restart can recover (sunxi_mmc_recoverable): the platform is still READY and owns everything; the owner calls
     * a733_mmc_platform_restart with a lower ceiling, or gives up with a733_mmc_platform_retain. */
    A733_MMC_ERROR };
/* Bounded, non-reentrant callbacks; exactly1 means success. Authenticated
 * admission covers the immutable config and actual token, cold native card
 * state (or the documented first read-only SD CMD0 policy), populated eMMC,
 * source-qualified supplies/settling, pin pulls and reviewed recovery. It excludes every boot, DMA, IRQ, secure/remote and
 * bank-voltage writer for the complete lifetime. Inherited failed/active card
 * or controller state must not be presented as cold. All SDC2/SDC3/NAND/SPIF
 * alternate-pad and unselected-route writers are excluded before route enable.
 * Register/PMIC observations do not establish physical topology or settling.
 * All later writers must honor the same clock, pin and rail managers. */
struct a733_mmc_platform_ops {
    int (*now_us)(void *,uint64_t *);
    int (*current)(void *);
    int (*admit)(void *,const struct a733_mmc_platform_config *,const struct a733_clock_token *);
    int (*enter)(void *,uint64_t);
    void (*leave)(void *);
    void (*retain)(void *);
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,uint32_t);
    int (*barrier)(void *);
    int (*outside)(void *,const void *,size_t);
    /* Bounded FIFO bursts at one selected-controller FIFO address, with the
     * same admission as read/write performed once per burst. */
    int (*read_fifo)(void *,uintptr_t,uint32_t *,unsigned);
    int (*write_fifo)(void *,uintptr_t,const uint32_t *,unsigned);
    /* DMA configurations only: the core's dma_sync (sunxi_mmc.h) for a read
     * buffer the platform has admitted. The image supplies it; the native
     * adapter does not link cache maintenance. */
    int (*dma_sync)(void *,uint8_t *,size_t,unsigned);
};
struct a733_storage_update;
struct a733_mmc_platform {
    struct a733_mmc_platform_config config;
    struct a733_mmc_platform_ops ops;
    void *cookie;
    struct a733_clock_leases *clocks;
    struct a733_pins *pins;
    struct a733_rail_leases *rails;
    struct a733_pmic *pmic;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pin;
    struct a733_rail_token rail;
    struct a733_pmic_lifetime power;
    struct a733_pmic_request request;
    struct a733_pmic_snapshot snapshots[3];
    struct sunxi_mmc core;
    uint8_t update_snapshot[SUNXI_MMC_BLOCK_BYTES]; /* One sector in the authenticated update protocol. */
    struct a733_storage_update *update; /* Exclusive permanent service binding. */
    atomic_uint busy;
    a733_clock_mask_t shared;
    uintptr_t base, module, bus;
    uint64_t last_now, deadline, reset_since;
    uint32_t initial_module, initial_bus, voltage_mode, running_module;
    unsigned initialized, stage, fault, held, clock_retained, rail_retained;
    unsigned rail_index, core_call;
    /* Where the first fault arose, for the owner's report: the source line of fail(), why timely() refused (1 the operation's deadline,
     * 2 the lifetime deadline, 3 the clock or the update liveness), and the first register access the adapter refused (SMHC offset / 4 + 1,
     * 0xff for another address; 0 none). Zero until a fault. */
    uint16_t fault_line, fault_why, refused;
    unsigned recover_errors;         /* A733_MMC_ERROR results since the last completed read (a733_mmc_platform_recover) */
    unsigned irq_mode;               /* the owner has unmasked the controller's GIC interrupt (a733_mmc_platform_irq) */
    unsigned signal; /* PF bank: 0 at 3.3 V, 1 selector written, 2 reports 1.8 V, 3 restore written at close (reads 1.8 V or 3.3 V). */
    uint64_t signal_since;           /* when the selector was last written or the bank last reported its new level */
    /* What stage ENTER_1V8 found when it last ran, for a failed reopen's record: bit 0 the SDR104 profile, 1 the PF power mode was 1 at the
     * baseline, 2 the bank supply programmed at 1.8 V, 3 the card clock control read 0, 4 the selector written to 1.8 V, 5 the bank reported
     * 1.8 V, 6 10 ms passed with no such report, 7 the bank's voltage check failed after the step. */
    uint8_t enter_obs;
    /* The PF bank as this open found it at its baseline, before any write: the power-mode register (PIO 0x40), the voltage status
     * (PIO 0x48) and the selector (PIO 0x70), raw; bank_seen is set once they are read. */
    uint32_t bank_raw[3];
    uint8_t bank_seen;
    /* The PF withstand field this open changed to adaptive: bit 2 set while the change is in place, bits 1:0 the field it found. */
    uint8_t pf_found;
};
/* Zero once. All managers, adapter storage and physical authority have platform
 * lifetime. Shared PMIC worker advances independently; the consumer never owns
 * its bus. Init performs no hardware operations. */
/* The low byte of the classified reason. The next byte holds the affected pin, or the provider status for IDENTITY.
 * MUX is no longer returned; it keeps its value so the later reasons keep theirs. */
enum a733_mmc_init_reason {
    A733_MMC_INIT_OK, A733_MMC_INIT_ARGUMENT, A733_MMC_INIT_OPS, A733_MMC_INIT_PROVIDERS,
    A733_MMC_INIT_ALIAS, A733_MMC_INIT_DMA_ADDRESS, A733_MMC_INIT_DMA_ALIAS, A733_MMC_INIT_MUX,
    A733_MMC_INIT_EXPECTED_PIN, A733_MMC_INIT_DESIRED_PIN, A733_MMC_INIT_PULL, A733_MMC_INIT_IDENTITY_BUSY,
    A733_MMC_INIT_IDENTITY, A733_MMC_INIT_CORE, A733_MMC_INIT_PROFILE
};
/* Zero on success. On refusal the low 32 bits are the source line and the high 32 bits are the classified reason. */
uint64_t a733_mmc_platform_init_report(struct a733_mmc_platform *,const struct a733_mmc_platform_config *,
    const struct a733_mmc_platform_ops *,void *,struct a733_clock_leases *,
    struct a733_pins *,struct a733_rail_leases *,struct a733_pmic *);
unsigned a733_mmc_platform_init_reason(struct a733_mmc_platform *,const struct a733_mmc_platform_config *,
    const struct a733_mmc_platform_ops *,void *,struct a733_clock_leases *,
    struct a733_pins *,struct a733_rail_leases *,struct a733_pmic *);
/* Zero on success, otherwise the source line of the refused check. */
unsigned a733_mmc_platform_init_detail(struct a733_mmc_platform *,
    const struct a733_mmc_platform_config *,const struct a733_mmc_platform_ops *,
    void *,struct a733_clock_leases *,struct a733_pins *,struct a733_rail_leases *,struct a733_pmic *);
int a733_mmc_platform_init(struct a733_mmc_platform *,const struct a733_mmc_platform_config *,
    const struct a733_mmc_platform_ops *,void *,struct a733_clock_leases *,
    struct a733_pins *,struct a733_rail_leases *,struct a733_pmic *);
enum a733_mmc_platform_result a733_mmc_platform_poll(struct a733_mmc_platform *);
/* Pure metadata validation exposes required shared parent scopes. */
int a733_mmc_platform_scopes(const struct a733_mmc_platform_config *,a733_clock_mask_t *);
/* New operations supply fresh absolute deadlines. Idle poll returns cached
 * READY/COMPLETE only; it makes no current hardware-health claim. A read buffer
 * remains exclusive through completion until take; faults retain it forever. */
enum a733_mmc_platform_result a733_mmc_platform_read(struct a733_mmc_platform *,
    uint64_t first_sector,uint32_t blocks,uint8_t *,size_t,uint64_t deadline);
enum a733_mmc_platform_result a733_mmc_platform_take(struct a733_mmc_platform *,
    struct sunxi_mmc_result *,uint64_t deadline);
enum a733_mmc_platform_result a733_mmc_platform_card(struct a733_mmc_platform *,
    struct sunxi_mmc_card *,uint64_t deadline);
#ifndef SUNXI_MMC_READ_ONLY
/* One CMD25 write through the registered descriptor area from a 64-byte aligned source outside the platform, which
 * stays exclusive and cache-clean until take. Each request is put to the authority (for a bounded writer,
 * a733_storage_bounds_authority: the write is refused unless its whole range lies in one admitted write range), and the
 * native adapter must have bound the same bounds object or its register filter refuses the command. PENDING, then poll
 * and take as for a read. Absent from the read-only build. */
enum a733_mmc_platform_result a733_mmc_platform_write_dma(struct a733_mmc_platform *,
    const struct sunxi_mmc_write_authority *,uintptr_t token,uint64_t first,uint32_t blocks,const uint8_t *source,
    uint64_t deadline);
#endif
/* ACMD13: the 64-byte SD Status into a buffer outside the platform; PENDING, then poll and take as for a read. */
enum a733_mmc_platform_result a733_mmc_platform_sd_status(struct a733_mmc_platform *,uint8_t *,uint64_t deadline);
/* Explicit read-only cancellation/failure retention. The designated current
 * owner may call after expiry; no live-I/O admission or MMIO occurs. Rejects
 * update-bound providers. BUSY means serialization/metadata bookkeeping must
 * be retried; output must already be revoked and borrowed buffers retained. */
enum a733_mmc_platform_result a733_mmc_platform_retain(struct a733_mmc_platform *);
/* Terminal restoration, never cancellation/recovery. SD HIGH_SPEED4 only,
 * READY after a successful collected read, no borrower or update binding.
 * Repeat close with the SAME absolute deadline while PENDING/BUSY; poll does
 * not advance close. CLOSED means module/bus/reset and pins restored and SD
 * leases released. Any uncertainty retains remaining ownership forever. */
enum a733_mmc_platform_result a733_mmc_platform_close(struct a733_mmc_platform *,uint64_t deadline);
/* Interrupt completion. The platform masks the controller's GIC interrupt (INTID 161 + 32) at open and requires it to stay masked,
 * quiet and inactive for every other operation; a caller that completes transfers by interrupt first has the platform accept the
 * interrupt as enabled: call with 1 while READY and idle, then unmask the interrupt; mask it and wait for the distributor to
 * report it masked, then call with 0 before close or any clock or signal change. Only the enable state is relaxed: a pending or
 * active interrupt stays the owner's to explain. No register access. 1 on success. */
int a733_mmc_platform_irq(struct a733_mmc_platform *,int enable);
/* UHS-I profile, READY with an idle core or after A733_MMC_ERROR: identify again under a ceiling (sunxi_mmc_restart; the card at 1.8 V is re-entered
 * at 1.8 V, the bank is not touched). Returns PENDING, then poll to READY (or ERROR/RETAINED again). The interrupt must be masked and irq mode off. */
enum a733_mmc_platform_result a733_mmc_platform_restart(struct a733_mmc_platform *,uint64_t deadline,unsigned ceiling,enum sunxi_mmc_mode_reason why);
/* The recovery policy after A733_MMC_ERROR, event driven (the owner calls it when a read fails, nothing runs on a timer): the first error since the last
 * completed read identifies again at the same ceiling, which tunes again at SDR104 and SDR50; a second error in a row steps down one mode (SDR104 to
 * SDR50 to SDR25 to SDR12 at 1.8 V, high speed to default speed at 3.3 V); an error at the lowest mode is final. Returns PENDING when a restart began,
 * otherwise INVALID, and the owner retains the platform. The mode and every step are in the card record (card.mode_log). */
enum a733_mmc_platform_result a733_mmc_platform_recover(struct a733_mmc_platform *,uint64_t deadline);
/* The recoveries a request can use before the ladder ends: two per mode (identify again, then step down) through SDR104, SDR50 and SDR25 to SDR12 at 1.8 V, and the one at SDR12
 * that is refused. An owner's retry loop is bounded by this and by its lifetime deadline; checks/a733-mmc-uhs.c walks the ladder and requires the same count. */
#define A733_MMC_RECOVERIES (2u * 4u)
/* Private service composition. A copied pointer cannot establish ownership:
 * the service authenticates its self, exact platform and complete grant. */
int a733_mmc_platform_storage(struct a733_mmc_platform *,const void *,size_t);
int a733_mmc_platform_update_bind(struct a733_mmc_platform *,struct a733_storage_update *);
enum a733_mmc_platform_result a733_mmc_platform_update_poll(struct a733_mmc_platform *,struct a733_storage_update *);
enum a733_mmc_platform_result a733_mmc_platform_update_io(struct a733_mmc_platform *,struct a733_storage_update *,
    unsigned operation,uint64_t first,uint32_t blocks,void *,size_t,uint64_t deadline);
void a733_mmc_platform_update_retain(struct a733_mmc_platform *,struct a733_storage_update *);
#endif
