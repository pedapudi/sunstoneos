/* PCIe service (include/sunstone_pcie.h): the OS owner of the root port PCIE0, its COMB1 PHY lane and the device directly
 * behind it, an optional service that starts on the first open.
 *
 * The owner task (apps/os/device-owner.h) does every register operation. An open takes the port from whatever state it
 * is in. With PERST# (PD22) driven low it gates the PHY and the controller and asserts their resets, then brings them up
 * in the vendor kernel's order (pcie-sunxi-plat.c sunxi_pcie_plat_hw_init): the controller's resets and clocks, then
 * COMB1 for PCIe and its PHY sequence with the internal 100 MHz reference (sunxi-cadence-combophy.c
 * sunxi_cadence_phy_combo1_pcie_init; the table is drivers/pci/a733_pcie_phy_table.c), then the root complex
 * (pcie-sunxi-rc.c sunxi_pcie_host_setup_rc). PERST# is released 100 ms after the PHY's PLL locks, link training starts,
 * and once the link is up the port directs one speed change to its target speed. The first configuration request waits
 * the 100 ms the PCIe Base Specification (6.6.1) requires after link training of a port faster than 5 GT/s, and a device
 * that answers "not ready yet" is asked again until 1 s after PERST# release, the same section's readiness allowance.
 * If the link stays down, open returns 0 after successful cleanup or -1 if cleanup fails.
 *
 * Every wait here has no interrupt to end it (the PLL lock, the link, the speed change, readiness), so each checks its
 * condition at doubling intervals on the precise timer (settled), which ends within twice the time the condition took.
 *
 * What the port runs on and does not own is checked, never written: the 24 MHz reference, PLL_PERI0 with its 400 and
 * 600 MHz outputs, the SERDES AHB and MBUS gates, and power domain 7 (USB/PCIe) on with its PCK bus clock, as boot
 * leaves them for the USB2 host as well. The SERDES clock and reset are common to every SERDES user: the port adopts
 * them at 100 MHz, or, after a FEL boot where nothing has set them, sets them under an exclusive lease as the USB2 host
 * does. No rail is written: the port reads back DC1SW2, the PD bank's supply, holds it shared while open, and drives the
 * carrier's slot power enable (PD23) on before the PHY starts and off after PERST# at close.
 *
 * For a driver of the device (apps/os/nvme.c, through apps/os/pcie.h) the port places memory BARs in its memory window
 * and delivers the device's INTx: the root port receives the Assert_INTx message, the SII block sets the pin's status
 * bit, and its interrupt (INTID 184, "sii" in the vendor device tree) wakes the owner. */
#include "os.h"
#include "device-owner.h"
#include "device-boot.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "sunstone_deadline.h"
#include "sunstone_pcie.h"
#include "pcie.h"
#include "a733_clock_reference.h"
#include "a733_pcie_phy.h"
#include "a733_pins.h"
#include "a733_rail_leases.h"
#include <stdatomic.h>

#define B(n) (UINT32_C(1)<<(n))
#define CCU UINT32_C(0x02002000)
#define PERI0_PLL (CCU+0x0a0)
#define PERI0_GATE (CCU+0x1908)      /* PERI0PLL_GATE_EN_REG: output gates, their enables at bit + 16 */
#define PERI0_STATUS (CCU+0x1988)    /* PERI0PLL_GATE_STAT_REG */
#define PERI0_400_600 (B(11)|B(9)|B(2)|B(1)) /* the 400 MHz (11, 2, 1) and 600 MHz (11, 9) branches */
#define SERDES_AHB (CCU+0x5c0)       /* serdes-ahb-gate bit 8 (vendor ccu-sun60iw2.c) */
#define SERDES_MBUS (CCU+0x5e0)      /* serdes-mbus-gate bit 28 */
#define ITS_BGR (CCU+0x574)          /* its-pcie0-aclk gate bit 1, RST_BUS_ITS_PCIE0 bit 16 */
#define PCIE_AUX (CCU+0x1380)        /* pcie0-aux: gate 31, mux 24 (0 SYS24M), M 4:0 */
#define PCIE_AXI (CCU+0x1384)        /* pcie0-axi-slv: gate 31, mux 26:24 (2 PERI0 400 MHz), M 4:0 */
#define PCIE_BGR (CCU+0x138c)        /* RST_BUS_PCIE0 bit 17, RST_BUS_PCIE0_PWRUP bit 16 */
#define PCIE_RESETS (B(17)|B(16))
#define SERDES_CFG (CCU+0x13c0)      /* serdes-phy-cfg: gate 31, mux 26:24, M 4:0 */
#define SERDES_RESET (CCU+0x13c4)    /* RST_BUS_SERDES bit 16, common to every SERDES user */
#define SERDES_100M UINT32_C(0x81000005) /* gate, PERI0 600 MHz, M 6: 100 MHz, as the vendor combo PHY sets it */
#define SERDES_MASK UINT32_C(0x8700001f)
#define CM_PCIE0 (CCU+0x1b28)        /* manual 4.1.6.272: status 17:16 (2 on), module mode 0 (0 autonomous off) */
#define DCXO (0x07090160)
#define DCXO_SERDES (0x0709016c)     /* dcxo-serdes1 gate bit 5 (vendor ccu-sun60iw2-rtc.c) */
#define S_PPU_BGR (0x070101ac)       /* manual 4.2.5.17: the PCK bus clock, bit 0 */
#define PCK7 (0x07067000)            /* power domain 7 (USB/PCIe): policy and status words, 8 is on */
#define SUBSYS_PCIE (0x06c00004)     /* SERDES subsystem PCIe bus gates 18:16 (combophy SUBSYS_PCIE_GATING) */
#define SUBSYS_DBG (0x06c000f0)      /* bit 29 disables COMB1 auto-gating */
#define COMB1_PIPE (0x06c06c44)      /* 1 routes the lane's PIPE to PCIe */
#define COMB1_TOP (0x06c02000)       /* bit 0 of +0 and of +0x100: the PHY's resets, released by its table */
#define DBI UINT32_C(0x06000000)     /* the root port's own configuration space and port logic */
#define ATU UINT32_C(0x06300000)     /* unrolled iATU, outbound region r at + 0x200 r */
#define APP UINT32_C(0x06400000)
#define LTSSM (APP+0xc00)            /* bit 0 link training, bits 7:4 device type (4 root complex) */
#define LINK (APP+0xe0c)             /* bit 1 RDLH (data link) up, bit 0 SMLH (physical) up */
#define SII_MASK (APP+0xe00)         /* vendor pcie-sunxi.h SII_INT_MASK0 and SII_INT_STAS0 (write one to clear): */
#define SII_STATUS (APP+0xe08)       /* bits 8:5 an Assert_INTA..INTD message received */
#define INTX_ASSERT(pin) B(4u+(pin))
#define INTID 184u                   /* GIC SPI 152, the port's "sii" interrupt */
#define CFG UINT32_C(0x20000000)     /* the device tree's 16 MiB configuration window; region 0 maps 4 KiB of it */
#define MEM UINT32_C(0x22000000)     /* the device tree's 96 MiB 32-bit memory window, identity mapped */
#define MEM_BYTES UINT32_C(0x06000000)
#define ATU_ENABLE B(31)
#define ATU_CFG0 4u
#define ATU_MEM 0u
#define BUS1 UINT32_C(0x01000000)    /* bus 1, device 0: the device directly behind the port */
#define PERST 22u                    /* PD22, active low */
/* PD23 drives PCIE_PWREN_H (schematic v1.2 sheet 9, the PD23 ball P2 net, schematic-v1.2.txt line 1140) to pin 13 of the
 * FPC connector (sheet 16, line 1936): the carrier's slot power enable, active high as its _H suffix names it. The
 * board has no switch of its own on the connector's 5 V pins 1 and 2. */
#define PWREN 23u
/* The supply read back before the slot is driven: DC1SW2, the supply of VCC-PD, the bank that drives PERST# and
 * PCIE_PWREN_H, required enabled at 3.3 V and held shared while open (the microSD platform holds it shared as well).
 * Schematic v1.2 sheet 6 connects VCC-PD, with VCC-IO, VCC-PE and VCC-PL, to SWOUT2, the PMIC's SW2 output switched from
 * DCDC1; the PMIC reads DC1SW2 through DCDC1's selector. The SoC's own bank detector (GPIO_POW_VAL 0x02000048 bits 7:6,
 * A733 User Manual V1.00 18.14.6.2) reads 10, 3.3 V, before every recorded board run (docs/board-wiring.md, header logic
 * level). The sheet 2 power-sequence summary, which lists VCC-PD under BLDO2, and the vendor device tree's
 * "pcie1v8-supply = <&reg_bldo1>" do not describe this bank's supply. The COMB1 PHY's pins are all on VDD-SYS (datasheet
 * Table 4-21), DCDC2, which the whole system runs on. */
#define PD_RAIL A733_RAIL_DC1SW2
#define PD_RAIL_UV 3300000u
#define TARGET_SPEED 3u              /* max-link-speed = <3> (sun60iw2p1.dtsi pcie@6000000) */
#define OWNER_ID UINT64_C(0x5043494500000001)  /* "PCIE" */
#define SHARED (A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_PERI0|A733_CLOCK_FABRIC|A733_CLOCK_SERDES_COMMON|A733_CLOCK_USB_PCIE_DOMAIN)
#define EXCLUSIVE (A733_CLOCK_PCIE0|A733_CLOCK_COMB1)
/* PCIe CEM T_PVPERL and the vendor U-Boot (pcie_sunxi_rc.c: 100 ms with PERST# low after the PHY): the reference clock
 * and power are stable for 100 ms before PERST# rises; here 100 ms after both the slot power enable and the PLL lock.
 * The carrier's own supply ramp after PCIE_PWREN_H rises is not known (no carrier schematic) and is assumed to be
 * inside those 100 ms. PCIe Base 6.6.1: 100 ms after link training before the first
 * configuration request (a port above 5 GT/s), and 1 s after reset for the device to become ready. */
#define PERST_HOLD_US 100000u
#define CONFIG_WAIT_US 100000u
#define READY_US 1000000u
/* The PHY sets its lock bit when its start-up state machine has run its timers, which the table programs (names from
 * the vendor's COMB0 sequence, sunxi-cadence-combophy.c): SSM_BIAS 0x1a (phy+0x44), BGCAL init and iteration 0x82 each
 * (+0xc8, +0xca), IBCAL 0x1a (+0xe8), PLLSM0 pre-lock 0x34 (+0x54) and lock 0xda (+0x58). The count clock is not
 * documented. The board measured the lock at 0.3 to 0.75 ms (run 1797256041174670136-b2d50fa6: unlocked at the check
 * near 300 us, locked at 753 us). That fits SSM_BIAS as a one-microsecond prescaler of the 26 MHz reference (0x1a = 26
 * counts, as SSM_BIAS is one microsecond of the reference in the Linux Cadence Torrent tables) and the other timers
 * counting microseconds: 556 us. It excludes the earlier reading, every timer in reference counts (about 23 us). The
 * bound is 10 ms, a choice about 13 times the measured upper end: one board and one run, so the spread is unmeasured.
 * pll_lock_us records every open's lock time. */
#define PLL_LOCK_BOUND_US 10000u
/* The iATU enable reads back within the vendor's bound, 20 x 1 ms (pcie-sunxi-rc.c sunxi_pcie_prog_outbound_atu,
 * LINK_WAIT_MAX_RETRIE and WAIT_ATU in pcie-sunxi.h). */
#define ATU_BOUND_US 20000u
/* The first check interval of settled: the vendor's PHY lock poll step (udelay(100)), a choice of theirs. */
#define FIRST_STEP_US 100u

enum fault { F_NONE, F_PARENT, F_CLOCK, F_SERDES, F_PINS, F_RESET, F_PHY, F_ROOT, F_ATU, F_READY, F_CLOSE, F_BAR, F_GIC,
    F_BUSY, F_RAIL, F_LINK };
/* The longest call of the port itself is the open (device-owner.h bound_us): the leases of the rail, the clock and the pins
 * and the stop that returns them, the register-lock updates of the SERDES, the PHY's lock, the 100 ms of slot power and the
 * 100 ms of PERST# hold, the link's training wait and the device's readiness wait (1 s each), the first configuration wait
 * and the iATU. The NVMe calls on the same owner add their own times (apps/os/nvme.c). */
#define PCIE_BOUND_US (6u*OS_OWNER_LEASE_US+12u*OS_OWNER_LOCK_US+PLL_LOCK_BOUND_US+2u*PERST_HOLD_US+2u*READY_US+CONFIG_WAIT_US+ATU_BOUND_US)
struct os_owner os_pcie_owner={.bound_us=PCIE_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(pcie, owner_tcb);
static const struct gicv3_spi line={UINT32_C(0x03400000),INTID};
static struct {
    struct a733_clock_token clock;
    struct a733_pin_lease_banked perst;   /* PD22 PERST# and PD23 PCIE_PWREN_H */
    struct a733_rail_token rail;
    uint64_t powered_at, locked_at;
    struct ss_pcie_info info;
    unsigned open, cfg_function, stop_failed;
    uint32_t next_bar, intx;
    uint8_t root_cap;
    atomic_uint live;
} port;

/* The device's INTx assertion: acknowledged at the SII block, then the owner wakes and looks at its device. */
void os_pcie_irq(void)
{
    if(!atomic_load_explicit(&port.live,memory_order_acquire))return;
    const uint32_t status=os_owner_rd(SII_STATUS)&port.intx;
    if(!status)return;
    os_owner_wr(SII_STATUS,status);
    os_owner_notify_from_isr(&os_pcie_owner);
}

static void note(unsigned step,uint32_t detail){if(!port.info.fault){port.info.fault=step;port.info.fault_detail=detail;}}
int os_pcie_settled(uintptr_t address,uint32_t mask,uint32_t value,uint64_t until)
{
    const int endpoint=address>=MEM&&address<MEM+MEM_BYTES;
    for(uint64_t step=FIRST_STEP_US;;step*=2){
        if(endpoint&&!os_pcie_port_up())return 0;
        const uint32_t status=os_owner_rd(address);
        /* A missing completion can read as all ones, including CSTS.RDY. */
        if(endpoint&&status==UINT32_MAX)return 0;
        if((status&mask)==value)return 1;
        const uint64_t now=os_owner_now_us();
        if(now>=until)return 0;
        os_owner_sleep_us(step<until-now?step:until-now);
    }
}
static int set(uintptr_t a,uint32_t mask,uint32_t value)
{
    if(os_owner_update(a,mask,value))return 1;
    note(F_RESET,(uint32_t)a);return 0;
}

/* What the port runs on and does not own (the header comment); 0 names the first word that is not as required. */
static int parents(void)
{
    const uint32_t pll=os_owner_rd(PERI0_PLL),enabled=PERI0_400_600<<16;
    uintptr_t bad=0;
    if(!a733_clock_ref24_valid(os_owner_rd(DCXO),os_owner_rd(CCU)))bad=CCU;
    else if(!a733_clock_peri0_valid(pll))bad=PERI0_PLL;
    else if((os_owner_rd(PERI0_GATE)&(PERI0_400_600|enabled))!=(PERI0_400_600|enabled))bad=PERI0_GATE;
    else if((os_owner_rd(PERI0_STATUS)&enabled)!=enabled)bad=PERI0_STATUS;
    else if(!(os_owner_rd(SERDES_AHB)&B(8)))bad=SERDES_AHB;
    else if(!(os_owner_rd(SERDES_MBUS)&B(28)))bad=SERDES_MBUS;
    else if(!(os_owner_rd(S_PPU_BGR)&1u))bad=S_PPU_BGR;
    else if((os_owner_rd(PCK7)&0x10fu)!=8u||(os_owner_rd(PCK7+8)&15u)!=8u)bad=PCK7;
    else if((os_owner_rd(CM_PCIE0)&0x30001u)!=0x20000u)bad=CM_PCIE0;
    if(bad)note(F_PARENT,(uint32_t)bad);
    return !bad;
}
static int serdes_ready(void)
{return (os_owner_rd(SERDES_CFG)&SERDES_MASK)==SERDES_100M&&(os_owner_rd(SERDES_RESET)&B(16));}
/* The port's clock lease. The SERDES clock and reset are adopted at 100 MHz; when nothing has set them, they are set with
 * every other SERDES user excluded (SERDES_COMMON and COMB0 exclusive), reset released first and the gate opened last as
 * the USB2 host does (drivers/usb/a733_usb2_platform.c serdes), and then shared again. They stay set at close: that is
 * the shared stable state. */
static int take_clock(void)
{
    if(!os_owner_clock(OWNER_ID,SHARED,EXCLUSIVE,&port.clock)){note(F_CLOCK,0);return 0;}
    if(serdes_ready())return 1;
    if(!os_owner_clock_release(&port.clock)||
       !os_owner_clock(OWNER_ID,SHARED&~A733_CLOCK_SERDES_COMMON,EXCLUSIVE|A733_CLOCK_SERDES_COMMON|A733_CLOCK_COMB0,
                       &port.clock)){note(F_SERDES,0);return 0;}
    if(!set(SERDES_RESET,B(16),B(16))||!set(SERDES_CFG,SERDES_MASK,SERDES_100M&~B(31))||
       !set(SERDES_CFG,SERDES_MASK,SERDES_100M))return 0;
    if(!os_owner_clock_release(&port.clock)||!os_owner_clock(OWNER_ID,SHARED,EXCLUSIVE,&port.clock)||!serdes_ready()){
        note(F_SERDES,1);return 0;}
    return 1;
}

/* Hold the port in reset from whatever state: link training off, the device in PERST#, the PHY's resets asserted and
 * COMB1's gates closed, the controller's clocks gated and its resets asserted (vendor sunxi_pcie_plat_hw_deinit order).
 * A block's registers are touched only while its clocks run, which is how this service leaves them or finds them. */
static int hold_reset(void)
{
    port.open=0;port.cfg_function=8;
    if(!os_owner_gic_disable(&line)){note(F_GIC,0);return 0;}
    atomic_store_explicit(&port.live,0,memory_order_release);port.intx=0;
    const uint32_t controller=os_owner_rd(PCIE_BGR);
    if((controller&PCIE_RESETS)==PCIE_RESETS&&(os_owner_rd(PCIE_AXI)&B(31))&&(os_owner_rd(PCIE_AUX)&B(31))){
        os_owner_wr(SII_MASK,0);
        os_owner_wr(LTSSM,os_owner_rd(LTSSM)&~1u);
    }
    /* PERST# asserted, then the slot's power off (CEM: PERST# goes low before the power leaves its tolerance). */
    if(port.perst.id&&(!os_owner_pins_write(&port.perst,A733_PIN_D,B(PERST),0,OS_NO_DEADLINE_US)||
                       !os_owner_pins_write(&port.perst,A733_PIN_D,B(PWREN),0,OS_NO_DEADLINE_US))){note(F_PINS,1);return 0;}
    /* The subsystem's registers answer only while the SERDES clock runs, which a failed take_clock can leave off. */
    const int serdes=serdes_ready();
    if(serdes&&(os_owner_rd(SUBSYS_PCIE)&(7u<<16))==(7u<<16)){
        os_owner_wr(COMB1_TOP,os_owner_rd(COMB1_TOP)&~1u);
        os_owner_wr(COMB1_TOP+0x100,os_owner_rd(COMB1_TOP+0x100)&~1u);
    }
    return (!serdes||set(SUBSYS_PCIE,7u<<16,0))&&set(DCXO_SERDES,B(5),0)&&set(ITS_BGR,B(1),0)&&set(ITS_BGR,B(16),0)&&
        set(PCIE_AXI,B(31),0)&&set(PCIE_AUX,B(31),0)&&set(PCIE_BGR,PCIE_RESETS,0);
}
static int stop(void)
{
    /* An NVMe close can call stop twice, and opens queued before os_owner_fault
     * still reach this task. Keep every remaining lease until reboot. */
    if(port.stop_failed)return 0;
    if(port.clock.id&&!hold_reset())goto failed;
    if(!os_owner_pins_release(&port.perst)){note(F_CLOSE,1);goto failed;}
    if(!os_owner_clock_release(&port.clock)){note(F_CLOSE,2);goto failed;}
    if(!os_owner_rail_release(&port.rail)){note(F_CLOSE,3);goto failed;}
    return 1;
failed:
    port.stop_failed=1;
    os_owner_fault(&os_pcie_owner,port.info.fault,port.info.fault_detail);
    return 0;
}

/* One table entry: the bits of mask replaced by value, a plain write when mask covers the width. */
static void phy_write(const struct a733_pcie_phy_step *s)
{
    if(s->width==2){
        const uint16_t old=s->mask==0xffffu?0:os_owner_rd16(s->address);
        os_owner_wr16(s->address,(uint16_t)((old&~s->mask)|s->value));
    }else{
        const uint32_t old=s->mask==UINT32_MAX?0:os_owner_rd(s->address);
        os_owner_wr(s->address,(old&~s->mask)|s->value);
    }
}
/* The controller and the PHY from reset. Vendor order: the controller's resets released (PCIE0 then PWRUP), AUX from
 * SYS24M, the AXI slave clock at 400 MHz, the ITS reset then its gate (sunxi_pcie_plat_clk_setup); then COMB1: the
 * DCXO_SERDES1 reference gate, the subsystem's PCIe gates, COMB1 auto-gating off, the lane's PIPE to PCIe, the PHY
 * table, its PLL lock and the finishing entries (sunxi_cadence_phy_combo1_pcie_init). 1 locked. */
static int bring_up(void)
{
    if(!set(PCIE_BGR,B(17),B(17))||!set(PCIE_BGR,B(16),B(16))||
       !set(PCIE_AUX,UINT32_C(0x8100001f),0)||!set(PCIE_AUX,B(31),B(31))||
       !set(PCIE_AXI,UINT32_C(0x8700001f),UINT32_C(0x02000000))||!set(PCIE_AXI,B(31),B(31))||
       !set(ITS_BGR,B(16),B(16))||!set(ITS_BGR,B(1),B(1))||
       !set(DCXO_SERDES,B(5),B(5))||!set(SUBSYS_PCIE,7u<<16,7u<<16)||!set(SUBSYS_DBG,B(29),B(29)))return 0;
    os_owner_wr(COMB1_PIPE,1);
    const uint64_t started=os_owner_now_us();
    for(unsigned i=0;i<a733_pcie_phy_sequence_count;++i)phy_write(&a733_pcie_phy_sequence[i]);
    if(!os_pcie_settled(A733_PCIE_PHY_LOCK,1,1,os_owner_now_us()+PLL_LOCK_BOUND_US)){
        note(F_PHY,os_owner_rd(A733_PCIE_PHY_LOCK));return 0;}
    port.locked_at=os_owner_now_us();
    port.info.pll_lock_us=(uint32_t)(port.locked_at-started);
    for(unsigned i=0;i<a733_pcie_phy_finish_count;++i)phy_write(&a733_pcie_phy_finish[i]);
    return 1;
}
/* The root port's PCI Express capability: the list from DBI+0x34, at most 48 entries (the dword-aligned offsets in
 * 0x40..0xff), so a malformed list ends. */
static uint8_t express_capability(void)
{
    unsigned at=os_owner_rd(DBI+0x34)&0xfcu;
    for(unsigned n=0;at>=0x40&&n<48;++n){
        const uint32_t v=os_owner_rd(DBI+at);
        if((v&0xffu)==0x10u)return (uint8_t)at;
        at=(v>>8)&0xfcu;
    }
    return 0;
}
/* Root complex setup before training (vendor sunxi_pcie_plat_set_mode, sunxi_pcie_plat_set_rate and
 * sunxi_pcie_host_setup_rc): root complex mode with training off, one lane, bus 1 below the port, no root BARs, memory,
 * bus mastering and SERR on, the class code of a PCI bridge and the target speed (read-only words, written with
 * DBI_RO_WR_EN), and the memory window to the device. */
static int root_setup(void)
{
    os_owner_wr(LTSSM,(os_owner_rd(LTSSM)&~UINT32_C(0xf1))|0x40u);
    port.root_cap=express_capability();
    if(!port.root_cap){note(F_ROOT,0);return 0;}
    const uintptr_t cap=DBI+port.root_cap;
    os_owner_wr(DBI+0x710,(os_owner_rd(DBI+0x710)&~UINT32_C(0x3f0000))|UINT32_C(0x10000));
    os_owner_wr(DBI+0x80c,(os_owner_rd(DBI+0x80c)&~UINT32_C(0x1ff00))|UINT32_C(0x100));
    os_owner_wr(DBI+0x18,(os_owner_rd(DBI+0x18)&UINT32_C(0xff000000))|UINT32_C(0x00010100));
    os_owner_wr(DBI+0x10,0);os_owner_wr(DBI+0x14,0);
    os_owner_wr(DBI+0x8bc,os_owner_rd(DBI+0x8bc)|1u);
    os_owner_wr16(DBI+0x0a,0x0604);
    os_owner_wr(cap+0x0c,(os_owner_rd(cap+0x0c)&~15u)|TARGET_SPEED);
    os_owner_wr16(cap+0x30,(uint16_t)((os_owner_rd16(cap+0x30)&~15u)|TARGET_SPEED));
    os_owner_wr(DBI+0x8bc,os_owner_rd(DBI+0x8bc)&~1u);
    os_owner_wr16(DBI+0x04,0x0106);
    /* Memory base and limit, 1 MiB granular: the whole window. */
    os_owner_wr(DBI+0x20,((MEM+MEM_BYTES-1u)&UINT32_C(0xfff00000))|(MEM>>16));
    port.info.target_speed=TARGET_SPEED;
    return 1;
}
/* Outbound region r: disabled while it changes, enabled last, live once the enable reads back. */
static int atu(unsigned r,uint32_t type,uint32_t cpu,uint32_t bytes,uint32_t target)
{
    const uintptr_t a=ATU+0x200u*r;
    os_owner_wr(a+4,0);
    os_owner_wr(a+8,cpu);os_owner_wr(a+12,0);os_owner_wr(a+16,cpu+bytes-1u);
    os_owner_wr(a+20,target);os_owner_wr(a+24,0);os_owner_wr(a,type);
    os_owner_wr(a+4,ATU_ENABLE);
    if(os_pcie_settled(a+4,ATU_ENABLE,ATU_ENABLE,os_owner_now_us()+ATU_BOUND_US))return 1;
    note(F_ATU,r);return 0;
}
static int config_target(unsigned function)
{
    if(!port.open)return 0;
    if(port.cfg_function!=function){
        if(!atu(0,ATU_CFG0,CFG,4096,BUS1|function<<16))return 0;
        port.cfg_function=function;
    }
    return os_pcie_port_up();
}

int os_pcie_port_open(void)
{
    if(!stop())return -1;
    port.info=(struct ss_pcie_info){0};
    if(!parents()){(void)stop();return -1;}
    /* The PD bank's supply, held shared while the port is open, before anything drives the slot. */
    unsigned enabled=0;uint32_t uv=0;
    if(!os_owner_rail(OWNER_ID,PD_RAIL,&port.rail,&enabled,&uv)){note(F_RAIL,0);(void)stop();return -1;}
    if(!enabled||uv!=PD_RAIL_UV){note(F_RAIL,enabled?uv:1u);(void)stop();return -1;}
    if(!take_clock()){(void)stop();return -1;}
    /* PD22 and PD23 GPIO outputs driving 0: PERST# asserted and the slot unpowered, whatever an earlier stage left. */
    const struct a733_pin_request_banked pins[2]={
        {.bank=A733_PIN_D,.pin=PERST,.desired={1,0,1},.output_value=0},
        {.bank=A733_PIN_D,.pin=PWREN,.desired={1,0,1},.output_value=0}};
    int retained=0;
    if(!os_owner_pins(OWNER_ID,pins,2,&port.perst,&retained)){note(F_PINS,(uint32_t)retained);(void)stop();return -1;}
    if(!hold_reset()){(void)stop();return -1;}
    if(!os_owner_pins_write(&port.perst,A733_PIN_D,B(PWREN),B(PWREN),OS_NO_DEADLINE_US)){note(F_PINS,3);(void)stop();return -1;}
    port.powered_at=os_owner_now_us();
    if(!bring_up()||!root_setup()){(void)stop();return -1;}
    const uint64_t hold_from=port.powered_at>port.locked_at?port.powered_at:port.locked_at;
    if(os_owner_now_us()<hold_from+PERST_HOLD_US)os_owner_sleep_us(hold_from+PERST_HOLD_US-os_owner_now_us());
    if(!os_owner_pins_write(&port.perst,A733_PIN_D,B(PERST),B(PERST),OS_NO_DEADLINE_US)){note(F_PINS,2);(void)stop();return -1;}
    const uint64_t released=os_owner_now_us();
    os_owner_wr(LTSSM,os_owner_rd(LTSSM)|1u);
    if(!os_pcie_settled(LINK,3,3,released+READY_US))return stop()?0:-1;
    port.info.link_up_us=(uint32_t)(os_owner_now_us()-released);
    /* Directed speed change to the target (vendor sunxi_pcie_host_speed_change): bit 17 of DBI+0x80c from 0 to 1, which
     * the controller clears when the change is done. A change that does not finish leaves the link at the speed it
     * trained at, as the vendor does. */
    const uint32_t width_speed=os_owner_rd(DBI+0x80c);
    os_owner_wr(DBI+0x80c,width_speed&~B(17));
    os_owner_wr(DBI+0x80c,width_speed|B(17));
    (void)os_pcie_settled(DBI+0x80c,B(17),0,released+READY_US);
    os_owner_sleep_us(CONFIG_WAIT_US);
    port.open=1;
    uint32_t id=os_pcie_config_read(0);
    for(uint64_t step=FIRST_STEP_US;(id&0xffffu)==0xffffu||(id&0xffffu)==1u;step*=2){
        /* FFFFh no successful completion yet, 0001h a Configuration Request Retry Status (PCIe Base 6.6.1). */
        const uint64_t now=os_owner_now_us();
        if(port.info.fault||now>=released+READY_US){note(F_READY,id);(void)stop();return -1;}
        os_owner_sleep_us(step<released+READY_US-now?step:released+READY_US-now);
        id=os_pcie_config_read(0);
    }
    if(!(id&0xffffu)){note(F_READY,id);(void)stop();return -1;}
    port.info.ready_us=(uint32_t)(os_owner_now_us()-released);
    const uint32_t status=os_owner_rd(DBI+port.root_cap+0x10)>>16;
    port.info.vendor=(uint16_t)id;port.info.device=(uint16_t)(id>>16);
    port.info.class_revision=os_pcie_config_read(0x08);
    port.info.header_type=(uint8_t)(os_pcie_config_read(0x0c)>>16);
    port.info.speed=(uint8_t)(status&15u);port.info.width=(uint8_t)((status>>4)&0x3fu);
    if(!port.open||!atu(1,ATU_MEM,MEM,MEM_BYTES,MEM)){(void)stop();return -1;}
    port.info.attached=1;port.next_bar=MEM;
    return 1;
}
/* A retrained link does not establish that the endpoint still owns the same queues.
 * After either layer drops, require reset and enumeration before the next access. */
int os_pcie_port_up(void)
{
    if(!port.open)return 0;
    const uint32_t link=os_owner_rd(LINK);
    if((link&3u)==3u)return 1;
    port.open=0;port.info.attached=0;
    note(F_LINK,link);
    return 0;
}
int os_pcie_port_close(void){return stop()?1:-1;}
uint32_t os_pcie_config_read(unsigned offset)
{return config_target(0)?os_owner_rd(CFG+offset):UINT32_MAX;}
void os_pcie_config_write(unsigned offset,uint32_t value){if(config_target(0))os_owner_wr(CFG+offset,value);}
void os_pcie_command(uint16_t value){if(config_target(0))os_owner_wr16(CFG+4,value);}
/* PCI Local Bus 3.0 6.2.5.1: with decode off, all ones written to a BAR read back with the size's low bits clear. Each
 * BAR is placed at its natural alignment after the previous one, inside the window. */
int os_pcie_bar(unsigned index,uintptr_t *base,uint32_t *bytes)
{
    const unsigned at=0x10u+4u*index;
    if(!port.open||index>5)return 0;
    const uint32_t old=os_pcie_config_read(at);
    const int wide=((old>>1)&3u)==2u;
    if((old&1u)||(wide&&index==5)){note(F_BAR,old);return 0;}
    os_pcie_config_write(at,UINT32_MAX);
    const uint32_t low=os_pcie_config_read(at)&~UINT32_C(15);
    uint32_t high=UINT32_MAX;
    const uint32_t old_high=wide?os_pcie_config_read(at+4):0;
    if(wide){os_pcie_config_write(at+4,UINT32_MAX);high=os_pcie_config_read(at+4);}
    const uint32_t size=~low+1u;
    /* A 64-bit BAR of 4 GiB or more has size bits in its upper half; the window is 96 MiB. */
    const uint32_t placed=(port.next_bar+size-1u)&~(size-1u);
    if(!low||high!=UINT32_MAX||size>MEM_BYTES||placed<port.next_bar||placed-MEM>MEM_BYTES-size){
        note(F_BAR,low);os_pcie_config_write(at,old);
        if(wide)os_pcie_config_write(at+4,old_high);
        return 0;}
    os_pcie_config_write(at,placed);
    if(wide)os_pcie_config_write(at+4,0);
    port.next_bar=placed+size;
    *base=placed;*bytes=size;
    return 1;
}
/* INTx: the pin from configuration byte 0x3d (1 to 4, INTA to INTD; a device directly below the port is not swizzled),
 * its stale status cleared, then unmasked at the SII block and the GIC line enabled. */
int os_pcie_intx(int on)
{
    if(!on){
        if(!os_owner_gic_disable(&line)){note(F_GIC,1);return 0;}
        atomic_store_explicit(&port.live,0,memory_order_release);
        if(port.open)os_owner_wr(SII_MASK,os_owner_rd(SII_MASK)&~port.intx);
        port.intx=0;return 1;
    }
    const unsigned pin=(os_pcie_config_read(0x3c)>>8)&0xffu;
    if(!port.open||pin<1||pin>4)return 0;
    port.intx=INTX_ASSERT(pin);
    os_owner_wr(SII_STATUS,port.intx);
    os_owner_wr(SII_MASK,os_owner_rd(SII_MASK)|port.intx);
    atomic_store_explicit(&port.live,1,memory_order_release);
    if(os_owner_gic_enable(&line))return 1;
    note(F_GIC,2);(void)os_pcie_intx(0);return 0;
}
static int open_op(void *unused)
{
    (void)unused;
    if(os_nvme_running()){note(F_BUSY,0);return -1;}
    return os_pcie_port_open();
}
struct config_args { unsigned function, offset; uint32_t *value; };
static int config_op(void *p)
{
    const struct config_args *a=p;
    if(!port.open||a->function>7||(a->function&&!(port.info.header_type&0x80u))||a->offset>4092||(a->offset&3))return -1;
    if(!config_target(a->function))return -1;
    *a->value=os_owner_rd(CFG+a->offset);
    return 1;
}
static int close_op(void *unused){(void)unused;const int nvme=os_nvme_stop();return stop()&&nvme?1:-1;}

enum { CALL_OPEN, CALL_CONFIG, CALL_CLOSE };
static int dispatch(unsigned call,void *arg)
{
    switch(call){
    case CALL_OPEN:return open_op(arg);
    case CALL_CONFIG:return config_op(arg);
    case CALL_CLOSE:return close_op(arg);
    }
    return call>=OS_NVME_CALLS?os_nvme_dispatch(call,arg):-1;
}
static void pcie_task(void *unused)
{
    (void)unused;
    OS_OWNER_SERVE(&os_pcie_owner,dispatch,close_op(NULL));
}
int os_pcie_task_privileged(void (*entry)(void *),void *context){return !context&&entry==pcie_task;}
/* PD22 PERST# and PD23 PCIE_PWREN_H of the FPC connector (schematic v1.2 sheets 9 and 16): the pins the port drives. */
int os_pcie_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    pins->authorized[A733_PIN_D]|=B(PERST)|B(PWREN);
    return 1;
}
int os_pcie_start(void)
{
    if(!os_owner_register(&os_pcie_owner,OS_QUIESCE_PCIE,OS_SERVICE_PCIE))return 0;
    os_pcie_owner.priority=OS_PRIORITY_PCIE;
    return 1;
}
int os_pcie_launch(void)
{
    StackType_t *stack;
    TaskHandle_t task=os_guarded_task_create_runtime(pcie_task,"os-pcie",4096,NULL,
        os_pcie_owner.priority,&owner_tcb,1,&stack);
    atomic_store_explicit(&os_pcie_owner.task,task,memory_order_release);
    return task!=NULL;
}

int ss_pcie_open(void)
{
    return os_owner_open(&os_pcie_owner,CALL_OPEN,NULL);
}
int ss_pcie_info(struct ss_pcie_info *info)
{
    if(!info)return -1;
    *info=port.info;
    return 1;
}
int ss_pcie_config_read(unsigned function,unsigned offset,uint32_t *value)
{
    if(!value)return -1;
    struct config_args a={function,offset,value};
    return os_owner_call(&os_pcie_owner,CALL_CONFIG,&a);
}
int ss_pcie_close(void)
{
    /* The close shuts a drive down first: the queue deletions and the shutdown, which the stop's bound (set at the drive's
     * open, apps/os/nvme.c) counts. */
    return os_owner_call_for(&os_pcie_owner,CALL_CLOSE,NULL,os_pcie_owner.quiesce.bound_us);
}
