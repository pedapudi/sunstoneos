/* Establish one cold DMA0 capture handoff at Secure EL3, after generic
 * security setup and before the OS or any secondary enters EL1. */
#include "audio-return.h"
#include "a733_board_application.h"
#include "a733_dma_regs.h"
#include "sunstone_app.h"

#define CCU UINT32_C(0x02002000)
#define DMA UINT32_C(0x04601000)
#define SEC (DMA+0x20u)
#define DMA_BUS (CCU+0x704u)
#define MBUS (CCU+0x5e4u)
#define AUDIO_PLL (CCU+0x280u)
#define AUDIO_GATE (CCU+0x191cu)
#define AUDIO_GATE_STATUS (CCU+0x199cu)
#define AUDIO_GATE_MODE UINT32_C(6)
#define AUDIO_GATE_ENABLE (AUDIO_GATE_MODE<<16)
#define AUDIO_GATE_MASK (AUDIO_GATE_MODE|AUDIO_GATE_ENABLE)
#define I2S_BUS (CCU+0x120cu)
#define I2S_MODULE (CCU+0x1200u)
#define RESET_RELEASE (UINT32_C(1)<<16)
#define BUS_GATE UINT32_C(1)
#define BUS_MASK (RESET_RELEASE|BUS_GATE)
#define MBUS_GATE UINT32_C(1)
#define CHANNELS UINT32_C(0xffff)
#define RX_CHANNEL UINT32_C(1)
#define AUTO_GATE UINT32_C(4)
#define BIT(n) (UINT32_C(1)<<(n))
#define GICD UINT32_C(0x03400000)
#define SPI 143u
#define SPI_WORD ((SPI/32u)*4u)
#define SPI_BIT BIT(SPI%32u)

unsigned board_session_lifetime(void);
uint32_t os_session_devices(void);
uint64_t a733_smp_counter(void);

static struct {
    uint32_t cpu, mcu, autogate, security;
    uint32_t pll, gates, i2s_bus, i2s_module;
    unsigned requested, active;
} saved __attribute__((section(".bss.a733_smp_monitor")));

#ifdef __aarch64__
#include "a733_mmio.h"
static uint32_t rd(uintptr_t address){return a733_mmio_read32_dsb_sy_both(address);}
static void wr(uintptr_t address,uint32_t value){a733_mmio_write32_dsb_sy_both(address,value);}
#else
/* Host tests supply a register model and cannot make a physical grant. */
uint32_t os_audio_return_test_read(uintptr_t);
void os_audio_return_test_write(uintptr_t,uint32_t);
#define rd os_audio_return_test_read
#define wr os_audio_return_test_write
#endif

static int e902_held(void)
{
    /* Read the always-on registers only, as in platform/a733/remote_writers.c.
     * Do not access the E902 configuration page while its bus is gated. */
    return !(rd(0x0701021c)&0x10003)&&!(rd(0x07010210)&BIT(31))&&!(rd(0x07050008)&1u);
}

static int spi_quiet(void)
{
    return !((rd(GICD+0x100u+SPI_WORD)|rd(GICD+0x200u+SPI_WORD)|
        rd(GICD+0x300u+SPI_WORD))&SPI_BIT);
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

static int dma_gates(int enabled)
{
    /* The returning standalone probe proved Secure writes to the single
     * DMA0 gate. Other bits in this CCU word belong to other devices. */
    return (rd(DMA_BUS)&BUS_MASK)==(enabled?BUS_MASK:0)&&
        (rd(MBUS)&MBUS_GATE)==(enabled?MBUS_GATE:0);
}

static int dma_quiet(void)
{
    static const unsigned registers[]={A733_DMA_QUIET_REGISTERS};
    if(rd(DMA+A733_DMA_REG_BUSY))return 0;
    for(unsigned ch=0;ch<16;++ch){
        uintptr_t base=DMA+A733_DMA_REG_CHANNELS+ch*A733_DMA_REG_CHANNEL_STRIDE;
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

static unsigned cold_baseline(void)
{
    if(!dma_gates(0))return 1;
    if(!i2s_closed())return 8;
    if(!e902_held())return 9;
    if(!spi_quiet())return 10;
    return 0;
}

unsigned os_audio_return_check(void)
{
    if(board_session_lifetime()!=A733_LIFETIME_RETURN||os_session_devices()!=SS_DEVICE_AUDIO_I2S)return 0;
    /* Generic security setup skips DMA0 only in this gated, reset baseline.
     * Stop before that setup can touch an unexpectedly running controller. */
    const unsigned baseline=cold_baseline();
    if(baseline)return baseline;
    saved.requested=1;
    return 0;
}

unsigned os_audio_return_prepare(uint64_t deadline)
{
    if(!saved.requested)return 0;
    if(saved.active)return 2;
    const unsigned baseline=cold_baseline();
    if(baseline)return baseline;
    /* Hold the already asserted reset for the DMA platform's 20 us minimum. */
    saved.pll=rd(AUDIO_PLL);
    if((saved.pll&(BIT(31)|BIT(29)|BIT(27)))||!audio_consumers_closed())return 7;
    saved.gates=rd(AUDIO_GATE)&AUDIO_GATE_MASK;
    saved.i2s_bus=rd(I2S_BUS);
    saved.i2s_module=rd(I2S_MODULE);
    const uint64_t start=a733_smp_counter(),hold=20u*24u;
    if(start>=deadline||deadline-start<=hold)return 3;
    while(a733_smp_counter()-start<hold){}
    if(a733_smp_counter()>=deadline||!dma_gates(0)||
       !update(DMA_BUS,RESET_RELEASE,RESET_RELEASE)||!update(DMA_BUS,BUS_GATE,BUS_GATE)||
       !update(MBUS,MBUS_GATE,MBUS_GATE)||!dma_gates(1))return 4;
    if(!dma_quiet())return 5;
    saved.security=rd(SEC)&CHANNELS;
    saved.cpu=rd(DMA+A733_DMA_REG_CPU_ROUTE)&CHANNELS;
    saved.mcu=rd(DMA+A733_DMA_REG_MCU_ROUTE)&CHANNELS;
    saved.autogate=rd(DMA+A733_DMA_REG_AUTO_GATE);
    /* The standalone I2S returning image establishes the same Secure channel
     * bit before EL1. All other security bits keep their observed values. */
    if(!update(SEC,RX_CHANNEL,RX_CHANNEL)||
       !update(DMA+A733_DMA_REG_AUTO_GATE,UINT32_MAX,AUTO_GATE)||
       !update(DMA+A733_DMA_REG_MCU_ROUTE,CHANNELS,0)||
       !update(DMA+A733_DMA_REG_CPU_ROUTE,CHANNELS,RX_CHANNEL)||
       /* Manual 4.1.4.6: enable before forcing No-Auto. The audio parent
        * waits for effective gate status after it enables PLL_AUDIO1. */
       !update(AUDIO_GATE,AUDIO_GATE_ENABLE,AUDIO_GATE_ENABLE)||
       !update(AUDIO_GATE,AUDIO_GATE_MODE,AUDIO_GATE_MODE)||!dma_quiet()||!e902_held()||!spi_quiet()||a733_smp_counter()>=deadline)return 6;
    saved.active=1;
    return 0;
}

unsigned os_audio_return_restore(uint64_t deadline)
{
    if(!saved.requested)return 0;
    if(!saved.active||a733_smp_counter()>=deadline||!spi_quiet()||!i2s_closed()||!e902_held()||
       !dma_gates(1)||!dma_quiet())return 1;
    if((rd(SEC)&CHANNELS)!=(saved.security|RX_CHANNEL)||
       (rd(DMA+A733_DMA_REG_CPU_ROUTE)&CHANNELS)!=RX_CHANNEL||
       (rd(DMA+A733_DMA_REG_MCU_ROUTE)&CHANNELS)||rd(DMA+A733_DMA_REG_AUTO_GATE)!=AUTO_GATE)return 2;
    if(rd(I2S_BUS)!=saved.i2s_bus||rd(I2S_MODULE)!=saved.i2s_module||
       ((rd(AUDIO_PLL)^saved.pll)&~BIT(28))||!audio_consumers_closed()||
       (rd(AUDIO_GATE)&AUDIO_GATE_MASK)!=AUDIO_GATE_MASK)return 4;
    if(!update(AUDIO_GATE,AUDIO_GATE_MASK,saved.gates))return 5;
    /* The previously forced branches have defined status. Auto branches
     * depend on demand. Use the bound from the returning I2S probe. */
    const uint32_t forced=(saved.gates&AUDIO_GATE_MODE)<<16;
    if(forced){
        const uint64_t now=a733_smp_counter(),bound=100000u*24u;
        if(now>=deadline)return 5;
        const uint64_t gate_deadline=deadline-now>bound?now+bound:deadline;
        while((rd(AUDIO_GATE_STATUS)&forced)!=(saved.gates&forced))
            if(a733_smp_counter()>=gate_deadline)return 5;
    }
    if(!update(DMA+A733_DMA_REG_CPU_ROUTE,CHANNELS,saved.cpu)||
       !update(DMA+A733_DMA_REG_MCU_ROUTE,CHANNELS,saved.mcu)||
       !update(DMA+A733_DMA_REG_AUTO_GATE,UINT32_MAX,saved.autogate)||
       !update(SEC,RX_CHANNEL,saved.security&RX_CHANNEL)||
       !update(DMA_BUS,BUS_MASK,0)||!update(MBUS,MBUS_GATE,0)||!dma_gates(0)||
       !e902_held()||a733_smp_counter()>=deadline)return 3;
    saved.active=0;
    return 0;
}
