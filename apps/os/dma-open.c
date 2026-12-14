/* The OS owns DMA0 from startup, in every session: Secure EL3 opens it before any core enters EL1, sets every channel's
 * security explicitly and routes every channel to the CPU, and EL1 adopts it (cold 0) for the RAM-copy service and,
 * when the session grants it, the I2S stream, which share it through one owner (apps/os/dma.c, apps/os/audio.c). The
 * one exception is the returning I2S fixture's lifetime, whose own EL3 step owns DMA0 (apps/os/audio-return.c).
 *
 * Why EL3 sets the security word: DMA_SEC_REG (+0x20) decides whether a channel may reach Non-secure memory, and the
 * manual gives two readings of its value after reset: 13.1.7.1 tabulates 0x0000ffff (every channel Non-secure),
 * 13.1.4.4 says the DMAC is Secure when TrustZone is enabled. Non-secure EL1 may not read the word (docs/dma.md);
 * Secure EL3 may. It writes 0xffff, every channel Non-secure, and reads it back, so the channels are Non-secure by
 * this write whichever reading holds. Under 13.1.7.1 the word reads 0xffff before the write and the write changes
 * nothing; under 13.1.4.4 it reads 0 and the write sets every channel. The vendor's BL31 writes the same 0xffff on
 * every cold boot (include/a733_el3_security.h), and the returning I2S fixture's EL3 sets its channel the same way
 * (apps/os/audio-return.c, board-qualified on 3-3).
 *
 * Why the controller may be opened here: the facts EL1 adopts (OS_AUDIO_DMA_ESTABLISHED, apps/os/os.h: 0x3f, 0x5f in
 * the supervised lifetime) are made true by this step before any other writer exists. DMA0 is either gated and in
 * reset, or open with every channel quiet (boot0 may leave it so on a card boot; stage 2 admits that state,
 * boot/a733/stage2/admission.c); an open controller is put back through its reset, so every register starts from its
 * reset value (drained). The E902, the only remote DMA0 writer, is held (MCU quiet). The DMA interrupt (SPI 143) is
 * neither enabled, pending nor active, and every channel's interrupt enable is clear (interrupts masked). No core runs
 * EL1 yet (CPU quiet). The I2S bus and module are closed (producers quiet). Recovery is the lifetime's: the watchdog,
 * or manual power removal in the supervised lifetime.
 *
 * The routes and auto gate are what EL1's adoption reads back (drivers/dma/a733_dma_platform.c controller): CPU route
 * 0xffff, MCU route 0, auto gate 4 (OS_DMA0_CPU_ROUTE). With the I2S device the audio gate is enabled and forced on, as
 * the returning fixture does, because the audio parent waits for its effective status after it enables PLL_AUDIO1
 * (manual 4.1.4.6). In the returning lifetime EL3 closes DMA0 again after EL1 has retired it (os_dma_open_restore),
 * so the ROM gets the controller back gated and in reset, as it handed it over. This step writes no rail and no PLL;
 * the gates it opens are DMA0's own. */
#include "dma-open.h"
#include "os.h"
#include "a733_dma_regs.h"

#define CCU UINT32_C(0x02002000)
#define DMA UINT32_C(0x04601000)
#define SEC (DMA+0x20u)
#define DMA_BUS (CCU+0x704u)
#define MBUS (CCU+0x5e4u)
#define AUDIO_PLL (CCU+0x280u)
#define AUDIO_GATE (CCU+0x191cu)
#define AUDIO_GATE_MODE UINT32_C(6)
#define AUDIO_GATE_ENABLE (AUDIO_GATE_MODE<<16)
#define AUDIO_GATE_MASK (AUDIO_GATE_MODE|AUDIO_GATE_ENABLE)
#define AUDIO_GATE_STATUS (CCU+0x199cu)
#define I2S_BUS (CCU+0x120cu)
#define I2S_MODULE (CCU+0x1200u)
#define RESET_RELEASE (UINT32_C(1)<<16)
#define BUS_GATE UINT32_C(1)
#define BUS_MASK (RESET_RELEASE|BUS_GATE)
#define MBUS_GATE UINT32_C(1)
#define CHANNELS UINT32_C(0xffff)
#define AUTO_GATE UINT32_C(4)
#define BIT(n) (UINT32_C(1)<<(n))
#define GICD UINT32_C(0x03400000)
#define SPI 143u
#define SPI_WORD ((SPI/32u)*4u)
#define SPI_BIT BIT(SPI%32u)
#define RESET_HOLD_TICKS (20u*24u)   /* the DMA platform's 20 us reset hold, in 24 MHz counter ticks */

uint64_t a733_smp_counter(void);

static struct {
    unsigned audio, requested, active;
    uint32_t security, gates;   /* the values the open replaced, for the returning lifetime's restore */
} open_state __attribute__((section(".bss.a733_smp_monitor")));

#ifdef __aarch64__
#include "a733_mmio.h"
static uint32_t rd(uintptr_t address){return a733_mmio_read32_dsb_sy_both(address);}
static void wr(uintptr_t address,uint32_t value){a733_mmio_write32_dsb_sy_both(address,value);}
#else
/* Host checks supply a register model (checks/os-dma-open.c). */
uint32_t os_dma_open_test_read(uintptr_t);
void os_dma_open_test_write(uintptr_t,uint32_t);
#define rd os_dma_open_test_read
#define wr os_dma_open_test_write
#endif

static int e902_held(void)
{
    /* The always-on registers only, as in platform/a733/remote_writers.c: the E902 page is not read while gated. */
    return !(rd(0x0701021c)&0x10003)&&!(rd(0x07010210)&BIT(31))&&!(rd(0x07050008)&1u);
}
static int spi_quiet(void)
{
    return !((rd(GICD+0x100u+SPI_WORD)|rd(GICD+0x200u+SPI_WORD)|rd(GICD+0x300u+SPI_WORD))&SPI_BIT);
}
static int i2s_closed(void)
{
    return !(rd(I2S_BUS)&BUS_MASK)&&!(rd(I2S_MODULE)&BIT(31));
}
static int audio_consumers_closed(void)
{
    static const unsigned offsets[]={0x1200,0x1210,0x1220,0x1224,0x1230,0x1240,0x1280,0x12c0};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(*offsets);++i)
        if(rd(CCU+offsets[i])&BIT(31))return 0;
    return 1;
}
/* 0: gated and in reset; 1: open (bus gate, reset released and MBUS gate); -1: any other mix. */
static int dma_state(void)
{
    const uint32_t bus=rd(DMA_BUS)&BUS_MASK,mbus=rd(MBUS)&MBUS_GATE;
    if(!bus&&!mbus)return 0;
    if(bus==BUS_MASK&&mbus)return 1;
    return -1;
}
static int dma_quiet(void)
{
    static const unsigned registers[]={A733_DMA_QUIET_REGISTERS};
    if(rd(DMA+A733_DMA_REG_BUSY))return 0;
    for(unsigned ch=0;ch<16;++ch){
        const uintptr_t base=DMA+A733_DMA_REG_CHANNELS+ch*A733_DMA_REG_CHANNEL_STRIDE;
        for(unsigned i=0;i<sizeof(registers)/sizeof(*registers);++i)
            if(rd(base+registers[i]))return 0;
    }
    return rd(DMA+A733_DMA_REG_BUSY)==0;
}
static int update(uintptr_t address,uint32_t mask,uint32_t value)
{
    const uint32_t old=rd(address),wanted=(old&~mask)|value;
    if(old!=wanted)wr(address,wanted);
    return rd(address)==wanted;
}
static unsigned baseline(void)
{
    const int state=dma_state();
    if(state<0||(state==1&&!dma_quiet()))return 1;
    if(!i2s_closed())return 8;
    if(!e902_held())return 9;
    if(!spi_quiet())return 10;
    return 0;
}

unsigned os_dma_open_check(void)
{
    if(!os_dma_owned())return 0;
    open_state.audio=!!(os_session_devices()&SS_DEVICE_AUDIO_I2S);
    /* The generic security setup that follows writes DMA_SEC_REG of an open controller; stop before it touches one that
     * is not quiet. */
    const unsigned refused=baseline();
    if(refused)return refused;
    open_state.requested=1;
    return 0;
}

unsigned os_dma_open_prepare(uint64_t deadline)
{
    if(!open_state.requested)return 0;
    if(open_state.active)return 2;
    const unsigned refused=baseline();
    if(refused)return refused;
    if(open_state.audio&&((rd(AUDIO_PLL)&(BIT(31)|BIT(29)|BIT(27)))||!audio_consumers_closed()))return 7;
    /* An open, quiet controller (boot0's, on a card boot) goes back through its reset, so the routes, auto gate and
     * security word below start from their reset values and no earlier configuration survives. */
    if(dma_state()==1&&(!update(MBUS,MBUS_GATE,0)||!update(DMA_BUS,BUS_GATE,0)||!update(DMA_BUS,RESET_RELEASE,0)||
       dma_state()!=0))return 12;
    const uint64_t start=a733_smp_counter();
    if(start>=deadline||deadline-start<=RESET_HOLD_TICKS)return 3;
    while(a733_smp_counter()-start<RESET_HOLD_TICKS){}
    if(a733_smp_counter()>=deadline||dma_state()!=0||
       !update(DMA_BUS,RESET_RELEASE,RESET_RELEASE)||!update(DMA_BUS,BUS_GATE,BUS_GATE)||
       !update(MBUS,MBUS_GATE,MBUS_GATE)||dma_state()!=1)return 4;
    if(!dma_quiet())return 5;
    /* Every channel Non-secure, by this Secure write and its read-back. The value it replaces is the reset value; the
     * returning lifetime writes it back before reset, so the ROM gets it whether or not the reset restores it. */
    open_state.security=rd(SEC)&CHANNELS;
    open_state.gates=rd(AUDIO_GATE)&AUDIO_GATE_MASK;
    if(!update(SEC,CHANNELS,CHANNELS)||
       !update(DMA+A733_DMA_REG_AUTO_GATE,UINT32_MAX,AUTO_GATE)||
       !update(DMA+A733_DMA_REG_MCU_ROUTE,CHANNELS,0)||
       !update(DMA+A733_DMA_REG_CPU_ROUTE,CHANNELS,OS_DMA0_CPU_ROUTE))return 6;
    /* Manual 4.1.4.6: enable before forcing No-Auto. */
    if(open_state.audio&&(!update(AUDIO_GATE,AUDIO_GATE_ENABLE,AUDIO_GATE_ENABLE)||
       !update(AUDIO_GATE,AUDIO_GATE_MODE,AUDIO_GATE_MODE)))return 6;
    if(!dma_quiet()||!e902_held()||!spi_quiet()||a733_smp_counter()>=deadline)return 6;
    open_state.active=1;
    return 0;
}

unsigned os_dma_open_restore(uint64_t deadline)
{
    if(!open_state.requested||os_lifetime()!=A733_LIFETIME_RETURN)return 0;
    /* EL1 has verified its retirement (a733_dma_platform_verify_adopted): every channel quiet, the routes as opened. */
    if(!open_state.active||a733_smp_counter()>=deadline||dma_state()!=1||!dma_quiet()||!e902_held()||!spi_quiet()||
       !i2s_closed()||(rd(SEC)&CHANNELS)!=CHANNELS||(rd(DMA+A733_DMA_REG_CPU_ROUTE)&CHANNELS)!=OS_DMA0_CPU_ROUTE||
       (rd(DMA+A733_DMA_REG_MCU_ROUTE)&CHANNELS))return 1;
    if(open_state.audio){
        /* The audio gate goes back to what the ROM handed over; a branch that was forced has a defined status, bounded
         * as in the returning I2S fixture (apps/os/audio-return.c). */
        if(!audio_consumers_closed()||!update(AUDIO_GATE,AUDIO_GATE_MASK,open_state.gates))return 3;
        const uint32_t forced=(open_state.gates&AUDIO_GATE_MODE)<<16;
        const uint64_t now=a733_smp_counter(),bound=100000u*24u;
        if(now>=deadline)return 3;
        const uint64_t gate_deadline=deadline-now>bound?now+bound:deadline;
        while((rd(AUDIO_GATE_STATUS)&forced)!=(open_state.gates&forced))
            if(a733_smp_counter()>=gate_deadline)return 3;
    }
    if(!update(SEC,CHANNELS,open_state.security)||!update(MBUS,MBUS_GATE,0)||!update(DMA_BUS,BUS_GATE,0)||
       !update(DMA_BUS,RESET_RELEASE,0)||dma_state()!=0||!e902_held()||a733_smp_counter()>=deadline)return 2;
    open_state.active=0;
    return 0;
}
