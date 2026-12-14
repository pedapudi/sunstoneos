#ifndef SUNSTONE_A733_CLOCK_LEASES_H
#define SUNSTONE_A733_CLOCK_LEASES_H
#include <stdatomic.h>
#include <stdint.h>
#include "a733_power_authority.h"
#include "a733_range.h"

typedef unsigned __int128 a733_clock_mask_t;
#define A733_CLOCK_BIT(n) ((a733_clock_mask_t)1 << (n))

#define A733_CLOCK_OSC       A733_CLOCK_BIT(0)
#define A733_CLOCK_REF       A733_CLOCK_BIT(1)
#define A733_CLOCK_PERI0     A733_CLOCK_BIT(2)
#define A733_CLOCK_AUDIO1    A733_CLOCK_BIT(3)
#define A733_CLOCK_AUDIO2    A733_CLOCK_BIT(4) /* AUDIO1 DIV2 output. */
#define A733_CLOCK_AUDIO5    A733_CLOCK_BIT(5) /* AUDIO1 DIV5 output. */
#define A733_CLOCK_I2S0      A733_CLOCK_BIT(6)
#define A733_CLOCK_I2S1      A733_CLOCK_BIT(7)
#define A733_CLOCK_I2S2      A733_CLOCK_BIT(8)
#define A733_CLOCK_I2S3      A733_CLOCK_BIT(9)
#define A733_CLOCK_I2S4      A733_CLOCK_BIT(10)
#define A733_CLOCK_ASRC     A733_CLOCK_BIT(11)
#define A733_CLOCK_OWA_TX   A733_CLOCK_BIT(12)
#define A733_CLOCK_DMIC     A733_CLOCK_BIT(13)
#define A733_CLOCK_FABRIC   A733_CLOCK_BIT(14) /* AHB/NSI/MBUS/APB1 sources, divisors and global gates. */
#define A733_CLOCK_DMA0     A733_CLOCK_BIT(15) /* Controller, own bus/MBUS leaf gates, reset/routes; exclusive. */
#define A733_CLOCK_PLL_NPU  A733_CLOCK_BIT(16) /* Also selectable by MBUS, DRAM0 and video clocks. */
#define A733_CLOCK_NPU      A733_CLOCK_BIT(17) /* Module, own bus/leaf gates, resets and PCK domain 4; exclusive. */
#define A733_POWER_DCDC2    A733_CLOCK_BIT(18) /* Legacy scope; the rail ledger owns DCDC2. No clock parent. */
#define A733_CLOCK_PLL_VIDEO0 A733_CLOCK_BIT(19)
#define A733_CLOCK_PLL_DE     A733_CLOCK_BIT(20)
#define A733_CLOCK_VI         A733_CLOCK_BIT(21) /* All CSI/ISP/analog/MCLK and VI domain controls. */
#define A733_CLOCK_DE_SYS     A733_CLOCK_BIT(22) /* Both DE outputs, DMA, routes, SRAM and domain. */
#define A733_CLOCK_VO0        A733_CLOCK_BIT(23) /* VO0 shared words, LCD/DSI/LVDS and domain. */
#define A733_CLOCK_IOMMU_SYS  A733_CLOCK_BIT(24) /* Both banks; master exclusion remains separate. */
#define A733_CLOCK_PLL_VE0    A733_CLOCK_BIT(25)
#define A733_CLOCK_PLL_VE1    A733_CLOCK_BIT(26)
#define A733_CLOCK_VE_DEC     A733_CLOCK_BIT(27) /* Decoder clocks, reset, routes and domain 2. */
#define A733_CLOCK_DISPLL1    A733_CLOCK_BIT(28) /* Local display PLL1, DCXO parent. */
#define A733_CLOCK_THS        A733_CLOCK_BIT(29) /* THS controller, bus gate/reset and IRQ; exclusive. */
#define A733_CLOCK_GPADC24M   A733_CLOCK_BIT(30) /* Shared ADC clock word and all its source/gate writers. */
#define A733_CLOCK_APB_UART   A733_CLOCK_BIT(31) /* Main UART source/divider, CCU+0x538. */
#define A733_CLOCK_APBS1      A733_CLOCK_BIT(32) /* S UART/TWI source/divider, R_CCU+0x10. */
#define A733_CLOCK_UART0      A733_CLOCK_BIT(33)
#define A733_CLOCK_UART1      A733_CLOCK_BIT(34)
#define A733_CLOCK_UART2      A733_CLOCK_BIT(35)
#define A733_CLOCK_UART3      A733_CLOCK_BIT(36)
#define A733_CLOCK_UART4      A733_CLOCK_BIT(37)
#define A733_CLOCK_UART5      A733_CLOCK_BIT(38)
#define A733_CLOCK_UART6      A733_CLOCK_BIT(39)
#define A733_CLOCK_S_UART0    A733_CLOCK_BIT(40)
#define A733_CLOCK_S_UART1    A733_CLOCK_BIT(41)
#define A733_CLOCK_SPI0       A733_CLOCK_BIT(42)
#define A733_CLOCK_SPI1       A733_CLOCK_BIT(43)
#define A733_CLOCK_SPI2       A733_CLOCK_BIT(44)
#define A733_CLOCK_SPI3       A733_CLOCK_BIT(45)
#define A733_CLOCK_SPI4       A733_CLOCK_BIT(46)
#define A733_CLOCK_S_SPI      A733_CLOCK_BIT(47)
#define A733_CLOCK_CE         A733_CLOCK_BIT(48) /* Complete secure/nonsecure CE controller. */
#define A733_CLOCK_RC16M      A733_CLOCK_BIT(49) /* Independent internal oscillator; no PLL parent. */
#define A733_CLOCK_USB01_REF  A733_CLOCK_BIT(50) /* USB0/1 reference mux/gate at CCU+0x1340. */
#define A733_CLOCK_USB0       A733_CLOCK_BIT(51) /* Complete USB0 port; exclusive. */
#define A733_CLOCK_USB1       A733_CLOCK_BIT(52) /* Complete USB1 port; exclusive. */
#define A733_CLOCK_SDC1       A733_CLOCK_BIT(53) /* Complete SDC1 host and dedicated clock/reset. */
#define A733_CLOCK_RADIO_MODULE A733_CLOCK_BIT(54) /* Shared Wi-Fi/BT module lifecycle; exclusive. */
#define A733_CLOCK_S_TWI0     A733_CLOCK_BIT(55) /* Complete S_TWI0 including autonomous engines. */
#define A733_CLOCK_SDC0       A733_CLOCK_BIT(56) /* Complete SDC0 host and dedicated clock/reset. */
#define A733_CLOCK_SDC2       A733_CLOCK_BIT(57) /* Complete SDC2 host and dedicated clock/reset. */
#define A733_CLOCK_SDC3       A733_CLOCK_BIT(58) /* Complete SDC3 eMMC host and dedicated clock/reset. */
#define A733_CLOCK_PCIE0      A733_CLOCK_BIT(59) /* Local controller, clocks/reset, iATU, IRQ and eDMA; exclusive. */
#define A733_CLOCK_SERDES_COMMON A733_CLOCK_BIT(60) /* Global clock/reset and shared SERDES fabric gates. */
#define A733_CLOCK_COMB1      A733_CLOCK_BIT(61) /* PCIe/USB3 lane, PHY, pipe mux and reference gates; exclusive. */
#define A733_CLOCK_USB_PCIE_DOMAIN A733_CLOCK_BIT(62) /* Shared stable PCK domain7; exclusive transitions. */
#define A733_CLOCK_VO1        A733_CLOCK_BIT(63) /* Both TV paths, HDMI/eDP, TOP/PLL, CCU and PCK domain10; exclusive. */
#define A733_CLOCK_TWI11      A733_CLOCK_BIT(64) /* Controller, CCU+0xeac gate0/reset16; exclusive. */
#define A733_CLOCK_S_TWI1     A733_CLOCK_BIT(65) /* Controller, R_CCU+0x19c gate1/reset17; exclusive. */
#define A733_CLOCK_USB2       A733_CLOCK_BIT(66) /* DWC3/xHCI, independent PHY and local clocks/PCK8; exclusive. */
#define A733_CLOCK_PWM0       A733_CLOCK_BIT(67) /* Entire PWM0, pairs/global controls/gate/reset/IRQ; exclusive. */
#define A733_CLOCK_GPADC      A733_CLOCK_BIT(68) /* GPADC0 controller/gate/reset/IRQ70; exclusive, not parent retuning. */
#define A733_CLOCK_APBS0      A733_CLOCK_BIT(69) /* R_CCU+0x0c, RPIO bus source/divider; stable shared or exclusive change. */
#define A733_CLOCK_MAIN_UARTS (A733_CLOCK_UART0|A733_CLOCK_UART1|A733_CLOCK_UART2|A733_CLOCK_UART3|A733_CLOCK_UART4|A733_CLOCK_UART5|A733_CLOCK_UART6)
#define A733_CLOCK_S_UARTS (A733_CLOCK_S_UART0|A733_CLOCK_S_UART1)
#define A733_CLOCK_SPIS (A733_CLOCK_SPI0|A733_CLOCK_SPI1|A733_CLOCK_SPI2|A733_CLOCK_SPI3|A733_CLOCK_SPI4|A733_CLOCK_S_SPI)
#define A733_CLOCK_MEDIA_LOCALS (A733_CLOCK_VI|A733_CLOCK_DE_SYS|A733_CLOCK_VO0|A733_CLOCK_IOMMU_SYS|A733_CLOCK_VE_DEC|A733_CLOCK_VE_ENC|A733_CLOCK_VO1)
#define A733_CLOCK_LOCALS  ((a733_clock_mask_t)0x3fc0)
#define A733_CLOCK_COMB0 A733_CLOCK_BIT(70) /* Complete COMB0 analog/lane/orientation/PIPE routing; exclusive. */
#define A733_CLOCK_VE_ENC A733_CLOCK_BIT(71) /* Encoder clocks, reset, routes and domain 3; exclusive. */
#define A733_CLOCK_LRADC A733_CLOCK_BIT(72) /* Complete LRADC0 controller, CCU1024 gate/reset and IRQ69; exclusive. */
#define A733_CLOCK_RTC32K A733_CLOCK_BIT(73) /* Stable RTC32K source/mux/divider/gates; legacy RTC writers also require explicit exclusion. */
#define A733_CLOCK_CPU_L A733_CLOCK_BIT(74) /* PLL_CPU_L and CPU-L mux/P at 0x08871000/0x0887101c. */
#define A733_CLOCK_CPU_B A733_CLOCK_BIT(75) /* PLL_CPU_B and CPU-B mux/P at 0x08872000/0x0887201c. */
#define A733_CLOCK_CPU_DSU A733_CLOCK_BIT(76) /* PLL_CPU_DSU and DSU mux/P at 0x08873000/0x0887301c. */
#define A733_CLOCK_TWI9 A733_CLOCK_BIT(77) /* Controller, CCU+0xea4 gate0/reset16; exclusive. */
#define A733_CLOCK_TWI0 A733_CLOCK_BIT(78) /* Controller, CCU+0xe80 gate0/reset16; exclusive. */
#define A733_CLOCK_TWI1 A733_CLOCK_BIT(79) /* Controller, CCU+0xe84 gate0/reset16; exclusive. */
#define A733_CLOCK_TWI2 A733_CLOCK_BIT(80) /* Controller, CCU+0xe88 gate0/reset16; exclusive. */
#define A733_CLOCK_TWI3 A733_CLOCK_BIT(81) /* Controller, CCU+0xe8c gate0/reset16; exclusive. */
#define A733_CLOCK_S_TWI2 A733_CLOCK_BIT(82) /* Controller, R_CCU+0x19c gate2/reset18; exclusive. */
#define A733_CLOCK_HEADER_TWIS (A733_CLOCK_TWI0|A733_CLOCK_TWI1|A733_CLOCK_TWI2|A733_CLOCK_TWI3)
#define A733_CLOCK_ALL     (A733_CLOCK_BIT(83)-1) /* Bits0–82 assigned; higher bits refused. */
#define A733_CLOCK_AUDIO_CHANGE (A733_CLOCK_AUDIO1|A733_CLOCK_AUDIO2|A733_CLOCK_AUDIO5|A733_CLOCK_LOCALS)

enum a733_clock_result { A733_CLOCK_OK, A733_CLOCK_BUSY, A733_CLOCK_INVALID,
    A733_CLOCK_EXPIRED, A733_CLOCK_FAULT, A733_CLOCK_EXHAUSTED };
struct a733_clock_token { uint64_t id, owner; a733_clock_mask_t shared, exclusive; };
struct a733_clock_holder {
    _Alignas(64) struct a733_clock_token token;
};
struct a733_clock_leases {
    atomic_uint lock;    /* The table lock; its holder runs with interrupts masked (a733_clock_leases.c). */
    uint32_t saved_irq;  /* The holder's DAIF from before it took the lock. */
    uint64_t next_generation, last_now;
    struct a733_clock_holder *holders;
    unsigned free_slot, holder_count, index_mask, index_bits;
    int (*now)(void *, uint64_t *);
    void *context;
    uint32_t initialized;
    atomic_uint failed; /* Acquire-load permitted under permanent exact leases. */
    /* The rail ledger's state word, bound by a733_rail_leases_init; a registry
     * fault also sets A733_POWER_CLOCK_FAULT there. */
    struct a733_power_authority *authority;
    /* Set when the thermal owner (the holder of THS) faults, and kept: see a733_clock_rise. */
    atomic_uint no_temperature;
};
/* The thermal rule: no temperature reading, so no clock may rise. A higher clock makes more heat, and only the THS
 * readings tell whether the die can take it; while the thermal owner is down nothing can. So once the holder of THS
 * faults (a733_clock_retain of a token holding THS), every clock-rise path (CPU and DSU operating points, GPU, NPU,
 * media) asks this before it raises a rate and refuses with A733_CLOCK_REFUSE_NO_TEMPERATURE. Lowering stays allowed,
 * since it only reduces heat, and nothing else is held: every other device keeps its clocks. The flag stays set until
 * the board restarts, because nothing restarts the thermal owner in place. */
enum a733_clock_refusal { A733_CLOCK_RISE_ALLOWED, A733_CLOCK_REFUSE_NO_TEMPERATURE };
static inline enum a733_clock_refusal a733_clock_rise(struct a733_clock_leases *m)
{
    return atomic_load_explicit(&m->no_temperature,memory_order_acquire) ?
        A733_CLOCK_REFUSE_NO_TEMPERATURE : A733_CLOCK_RISE_ALLOWED;
}
static inline int a733_clock_storage_disjoint(const struct a733_clock_leases *m,
    const void *p,size_t bytes)
{
    return a733_ranges_disjoint(m,sizeof(*m),p,bytes) &&
        a733_ranges_disjoint_or_empty(m->holders,sizeof(*m->holders)*m->holder_count,p,bytes);
}
/* Private platform object, zero once and initialize before concurrent use.
 * Supply one holder record per declared simultaneous reservation and reserve
 * those records exclusively for the registry for its lifetime.
 * now returns exactly 1, uses monotonic microseconds, and must be bounded and
 * non-reentrant; it runs with interrupts masked. Every call takes the table
 * lock for one short section with the caller's interrupts masked, and a call
 * on another core waits for that section to end. BUSY therefore always names
 * a lease conflict or a full table, never another call in progress; only
 * a733_clock_acquire and a733_clock_reclaim_audio return it. Callers run at EL1.
 * No MMIO, scheduler, allocation, or hardware-state discovery occurs here.
 * Every relevant clock writer must use this ONE registry plus the common
 * register mutex. Legacy resource managers must be bound before coexistence.
 */
int a733_clock_leases_init(struct a733_clock_leases *, int (*now)(void *,uint64_t *), void *,
    struct a733_clock_holder *, unsigned holder_count);
#define A733_CLOCK_HOLDERS(records) (records), (sizeof(records)/sizeof(*(records)))
/* Privileged owner IDs are trusted registrations, not application input.
 * Shared PLL dependencies expand through REF -> OSC, including VIDEO0, DE,
 * VE0 and VE1. AUDIO2/5 also depend on AUDIO1. VO0 depends on DISPLL1,
 * which depends directly on OSC. Parent change authority therefore conflicts
 * with every VO0 consumer; a cold coordinator can acquire both exclusively.
 * THS depends on GPADC24M; GPADC24M conservatively reserves REF -> OSC for
 * both SYS24M and DCXO selections. THS is exclusive-only. A GPADC24M change
 * requires exclusion of every ADC/thermal consumer; analog supply authority
 * and observed source frequency remain separate physical prerequisites.
 * Each main UART depends on APB_UART; each S UART depends on APBS1.
 * Both bus scopes conservatively reserve REF -> OSC for SYS24M/DCXO routes.
 * An actual PERI0 selection requires a separate verified PERI0 reservation;
 * unsupported oscillator selections cannot be admitted from a token alone.
 * APBS1 also feeds S_TWI0-2, whose consumers must participate before retuning.
 * RC16M owns its independent oscillator gate/trim/source writers, including
 * RTC+0x160 bit0. It has no OSC/REF ancestor. The shared RTC word also contains
 * DCXO/wake fields; every writer preserves unowned fields under the mutex.
 * CE sample-clock users reserve RC16M explicitly, in addition to their selected
 * module parent. Neither oscillator scope implies actual source/rate proof.
 * UART local scopes own one controller, its gate/reset/DMA route and GIC
 * interrupt. SPI local scopes own one controller and its module/bus/reset
 * fields. CE owns all secure/nonsecure queues, shared command/health controls
 * and its dedicated module/bus/reset/MBUS leaf fields. These scopes exclude
 * other local owners; SPI/CE selected parents and fabric are reserved explicitly.
 * Shared register words require the common mutex and preservation of other
 * controllers' fields. Pins, rail control and remote ownership remain separate.
 * USB0 and USB1 each own their complete controller/PHY/EHCI/OHCI port,
 * role routes, and local clock/reset fields at CCU+0x1300/1304 or +0x1308/130c.
 * Both reserve USB01_REF -> REF -> OSC. USB01_REF covers CCU+0x1340 mux26:24
 * and gate31; SYS24M/DCXO source selection still requires live rate proof.
 * USB2 is independent and is not authorized by these scopes. Its exclusive
 * scope owns DWC3/xHCI at 0x06a00000, PHY/application at 0x06b00000, IRQ187,
 * PCK8 and CCU+0x1348/1350/1354/135c/1360/1364. Within SERDES+8 it owns only
 * bits21/20/17/16/4. It grants no COMB0/COMB1 analog or common-reset authority.
 * USB2 has no implicit parent: native admission must separately hold and verify
 * selected parents and FABRIC, SERDES_COMMON and USB_PCIE_DOMAIN. The initial
 * high-speed profile holds OSC/REF/PERI0 and adopts both power domains ON.
 * Type-C source/pin/rail ownership and attachment observations remain separate.
 * Upstream MSI-LITE2
 * gate/reset at CCU+0x5a4 and USB_SYS gate at +0x5c0 bit9 remain FABRIC
 * authority; a local port token grants no upstream mutation rights. A shared
 * FABRIC lease permits only observation/adoption of stable upstream configuration.
 * SDC3 owns host0x04023000, CCU+0xd30/+0xd3c, IRQ196 and DMA routes.
 * A board eMMC binding acquires SDC2|SDC3 together before touching either
 * selected host because both route to the same card. This grants no access
 * to the unselected host; shared pins and supply authority remain separate.
 * SDC1 owns host 0x04021000, CCU+0xd10/+0xd1c, IRQ194 and controller
 * DMA routes. SDC0 independently owns host 0x04020000 and CCU+0xd00/+0xd0c;
 * SDC2 owns host 0x04022000 and CCU+0xd20/+0xd2c. Each local scope includes
 * its controller, IRQ and DMA routes. All four are exclusive-only, with each
 * selected module parent reserved explicitly. Common storage gates/reset stay
 * under FABRIC; stable adoption never authorizes a shared storage reset.
 * PCIe local ownership grants no global SERDES or domain7 reset. A consumer
 * separately reserves COMB1 exclusively and SERDES_COMMON/USB_PCIE_DOMAIN
 * shared for stable adoption, or exclusive for changes. SERDES_COMMON covers
 * CCU+0x13c0/13c4 and SERDES AHB/MBUS gates; COMB1 covers its RTC reference
 * gate, local PHY, pipe mux and COMB1 reference controls. Global reset changes
 * require exclusion of COMB0/USB3 and all other affected users. These scopes
 * have no implicit parent: actual selected parents and FABRIC must be reserved
 * explicitly. Neither a token nor domain ownership proves source frequency,
 * PCK bus-clock ownership, rail stability or physical quiescence.
 * RADIO_MODULE
 * owns shared Wi-Fi/BT reset, firmware and power sequencing; it has no clock
 * ancestor and grants no pin or rail authority. Independent UART/SDIO operations
 * borrow that one lifetime owner rather than acquire separate module ownership.
 * S_TWI0 owns 0x07083000, all legacy/autonomous PMU/DRV engines and DMA,
 * R_CCU+0x19c gate0/reset16 and IRQ235; it reserves APBS1 -> REF -> OSC.
 * S_TWI1 independently owns 0x07084000 and R_CCU+0x19c gate1/reset17,
 * including its autonomous engines, with the same APBS1 ancestry. The common
 * register mutex protects their shared gate/reset word. PL12/PL13 ownership
 * and electrical authority remain separate from S_TWI1.
 * Every remote and local engine writer must be excluded before admission.
 * PL0/PL1 and electrical authority remain separate. TWI11 owns its controller
 * and CCU+0xeac gate0/reset16, with FABRIC held shared for APB1 stability.
 * TWI9 likewise owns 0x02519000 and CCU+0xea4 gate0/reset16 under FABRIC.
 * TWI0-3 (header buses) own 0x02510000-0x02513000 and CCU+0xe80-0xe8c gate0/
 * reset16 under FABRIC, as TWI9 does. S_TWI2 owns 0x07085000 and R_CCU+0x19c
 * gate2/reset18 under the same APBS1 ancestry as S_TWI0 and S_TWI1.
 * Actual APB1 source/rate, pins and remote exclusion require separate admission.
 * FABRIC additionally covers
 * STORE_AHB/SD-monitor CCU+0x5c0 bits24/29, STORE_MBUS+0x5e0 bit30 and
 * MSI-LITE1+0x59c gate0/reset16/17. These shared storage fields cannot be
 * changed under an SDC1 token; exclusive FABRIC excludes all other consumers.
 * Changing a child holds its ancestors stable. Local controller scopes are
 * exclusive only; their selected parent must be leased separately. I2S/ASRC/
 * OWA/DMIC local ownership includes module clock, gate/reset and producer/FIFO
 * route writers. Pins, voltage, DMA channels and memory are separate leases.
 * FABRIC includes APB1 at CCU+0x518; every selector/divider/global-gate
 * writer requires exclusive FABRIC except the dedicated VO1 AHB leaf at
 * CCU+0x5c0 bit4: exclusive VO1 owns that bit while holding FABRIC shared.
 * Its masked read/modify/write holds the common register mutex and preserves
 * every other field. This grants no DE or other global-gate write authority.
 * Shared consumers separately validate and
 * reserve their selected parent. This software contract does not establish
 * remote-firmware exclusion or a stable live rate by itself.
 * FABRIC stability does not imply parent stability: callers must also lease
 * each selected PLL/reference parent. DMA0 requires a platform handoff covering
 * all channels and remote-MCU/routing writers; idle bits cannot establish it.
 * PLL_NPU retuning requires exclusion of every parent consumer, including
 * memory/fabric consumers. NPU local ownership alone cannot authorize it.
 * Media local scopes are exclusive. VI includes all camera controllers and
 * common analog words; DE_SYS includes both outputs and shared internal memory;
 * VO0 includes all shared TOP words and every output-0 consumer. IOMMU_SYS owns
 * both banks, but never establishes exclusion or drain of their ten masters.
 * Every overlapping writer, including remote firmware, must be bound to these
 * scopes. Whole-domain power changes additionally require stable PCK ownership
 * and verified quiescence. PLL retuning excludes every selected consumer.
 * Stable PCK clock and DCDC2 rail ownership remain separate platform leases.
 * POWER_DCDC2 is a legacy scope that grants no rail authority: the rail
 * ledger (a733_rail_leases.h) is the only authority for DCDC2, and nothing
 * writes DCDC2. DCDC2 has no clock ancestors or audio-profile effect.
 * CPU_L, CPU_B and CPU_DSU each own one CPU PLL, its update/lock fields and
 * the matching cluster mux and P divider. Each reserves OSC: its PLL runs
 * from the DCXO, and a rate change parks the mux on the DCXO. Shared holds a
 * stable rate; exclusive admits a change. Rail voltage is a separate lease.
 * Granting a token precedes all caller hardware operations. An uncertain
 * operation requires retain(), never release(). All refusal outputs unchanged.
 */
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *, uint64_t owner,
    a733_clock_mask_t shared, a733_clock_mask_t exclusive, uint64_t deadline, struct a733_clock_token *);
/* Release only after hardware quiescence/restoration is proved by the owner.
 * Exact token authentication prevents stale or modified releases. The supplied
 * token is immutable. Deadline refusal retains the registry reservation.
 */
enum a733_clock_result a733_clock_release(struct a733_clock_leases *,
    const struct a733_clock_token *, uint64_t deadline);
/* Called only by the trusted audio parent after verifying the active N=128,
 * DIV5=5 profile, output/PLL gates and disabled modulation/auto-gating while
 * holding AUDIO_CHANGE. This atomically publishes profile 1 and replaces the
 * change guard with stable DIV5 ownership (including parent dependencies).
 * A fresh token invalidates the old identity; no interval admits a consumer
 * before profile publication. It does not itself read or program the PLL.
 */
enum a733_clock_result a733_clock_publish_audio(struct a733_clock_leases *,
    const struct a733_clock_token *, uint64_t deadline, struct a733_clock_token *);
/* Retiring cold audio parent only: replace its exact shared AUDIO5 token with
 * exclusive AUDIO_CHANGE under one registry lock. Every other AUDIO1, DIV2,
 * DIV5 or local consumer must have released its token. BUSY changes nothing;
 * OK invalidates the old identity and returns the only live replacement.
 * This metadata transition permits no hardware change without the parent's
 * independent local drain and inherited-state checks. */
enum a733_clock_result a733_clock_reclaim_audio(struct a733_clock_leases *,
    const struct a733_clock_token *, uint64_t deadline, struct a733_clock_token *);
/* Atomic metadata publication after the privileged PLL coordinator has proved
 * its physical profile stable and kept all consumers excluded. parents must
 * be a nonempty subset of PLL_NPU|DISPLL1|USB01_REF|GPADC24M held exclusively. Convert
 * only those bits to shared ownership, preserving owner and every other scope.
 * A fresh token invalidates the old identity. All validation/time callbacks
 * precede mutation; OK always returns the only live replacement token. Refusal
 * leaves both reservation and output unchanged (clock failure still poisons
 * the registry). Input/output and registry storage must be disjoint.
 * This does not prove a frequency, electrical state, consumer drain or boot
 * authority. The coordinator must replace all borrowed token copies before
 * admitting consumers and retain any uncertain handoff. Never release/reacquire
 * around this transition. The output has the same platform lifetime as input.
 */
enum a733_clock_result a733_clock_publish_stable(struct a733_clock_leases *,
    const struct a733_clock_token *, a733_clock_mask_t parents, uint64_t deadline,
    struct a733_clock_token *);
/* Read-only observation under the registry lock. OK requires an exact live
 * token in a healthy registry. One slot is compared. No time sample, state
 * change, token release, or hardware access occurs. */
enum a733_clock_result a733_clock_token_status(struct a733_clock_leases *,const struct a733_clock_token *);
/* A holder's fault: release exactly that token's reservations, with no deadline, and leave the registry and every
 * other token working. The token is then INVALID; the device resets its own block and acquires again to restart.
 * No physical action. A client never faults the registry: one device's fault must not take clocks from the others
 * (an SD fault once froze every service through the registry: board 3-3, run 1797229326214809610-4727d935). A fault of a shared
 * parent (the CPU, media and display PLLs, the fabric registers the CE clock writes, thermal) is board-level and
 * goes to the OS's fault path; the registry does not stand in for it. The one registry-wide effect is the thermal
 * rule: when the token holds THS, no_temperature is set (a733_clock_rise). The two names are one operation.
 * INVALID for a token the registry does not hold. */
enum a733_clock_result a733_clock_retain(struct a733_clock_leases *, const struct a733_clock_token *);
enum a733_clock_result a733_clock_retain_token(struct a733_clock_leases *, const struct a733_clock_token *);
extern uintptr_t a733_clock_failed_by; /* The first fault caller's return address: a diagnostic. */
#endif
