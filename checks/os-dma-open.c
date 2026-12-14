/* A register model for the EL3 step that opens the OS's DMA0 (apps/os/dma-open.c). The DMA registers take their reset
 * values while the controller is in reset and may be read only while it is open, as the fixture model
 * (checks/os-audio-return.c) requires. The security word's value after reset is a parameter: the manual's two readings
 * (13.1.7.1: 0xffff; 13.1.4.4: 0). No hardware is accessed. */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "os.h"
#include "dma-open.h"
#include "sunstone_session.h"

#define BUS 0x02002704u
#define MBUS 0x020025e4u
#define DMA 0x04601000u
#define AUDIO_GATE 0x0200391cu
#define AUDIO_GATE_STATUS 0x0200399cu
#define AUDIO_PLL 0x02002280u
#define I2S_BUS 0x0200320cu
#define I2S_MODULE 0x02003200u
#define E902_BGR 0x0701021cu
#define SPI_PENDING 0x03400210u

static uint32_t bus,mbus,e902,pending,gate,pll,i2s_bus;
static uint32_t dma[0x500/4],sec_reset;
static unsigned writes,ignore_security,keep_security,lifetime=A733_LIFETIME_RESIDENT,reset_entries;
static uint32_t devices;

unsigned os_lifetime(void){return lifetime;}
uint32_t os_session_devices(void){return devices;}
static uint64_t ticks,limit=UINT64_MAX;
uint64_t a733_smp_counter(void){return ticks+=24;}

static void reset_values(void)
{
    const uint32_t security=dma[0x20/4];
    memset(dma,0,sizeof(dma));
    dma[0x20/4]=keep_security?security:sec_reset;dma[0x34/4]=0xffff;dma[0x38/4]=0xffff;
}
uint32_t os_dma_open_test_read(uintptr_t a)
{
    if(a==BUS)return bus;
    if(a==MBUS)return mbus;
    if(a==E902_BGR)return e902;
    if(a==AUDIO_GATE)return gate;
    if(a==AUDIO_GATE_STATUS)return gate&(gate<<16);
    if(a==AUDIO_PLL)return pll;
    if(a==I2S_BUS)return i2s_bus;
    if(a==SPI_PENDING)return pending;
    if(a>=DMA&&a<DMA+sizeof(dma)){
        assert((bus&0x10001)==0x10001&&(mbus&1));
        return dma[(a-DMA)/4];
    }
    assert((a>=0x02003200u&&a<=0x020032c0u)||a==0x07010210u||a==0x07050008u||a==0x03400110u||a==0x03400310u);
    return 0;
}
void os_dma_open_test_write(uintptr_t a,uint32_t value)
{
    ++writes;
    if(a==BUS){
        if(!(value&0x10000)){if(bus&0x10000)++reset_entries;reset_values();}
        bus=value;return;
    }
    if(a==MBUS){mbus=value;return;}
    if(a==AUDIO_GATE){
        /* Manual 4.1.4.6: the gate is enabled before it is forced (mode), and the force is released first. */
        assert(!(value&6u)||(value&0x60000u));
        gate=value;return;
    }
    assert(a==DMA+0x20||a==DMA+0x28||a==DMA+0x34||a==DMA+0x38);
    assert((bus&0x10001)==0x10001&&(mbus&1));
    if(a!=DMA+0x20||!ignore_security)dma[(a-DMA)/4]=value;
}
static unsigned open_dma(void)
{
    unsigned r=os_dma_open_check();
    return r?r:os_dma_open_prepare(limit);
}
static void opened(void)
{
    assert((bus&0x10001)==0x10001&&(mbus&1));
    assert(dma[0x20/4]==0xffff&&dma[0x34/4]==0xffff&&dma[0x38/4]==0&&dma[0x28/4]==4);
}

int main(int argc,char **argv)
{
    assert(argc==2);
    const char *test=argv[1];
    reset_values();
    if(!strcmp(test,"secure-reset")){
        /* 13.1.4.4: every channel Secure after reset; the write sets them. */
        sec_reset=0;reset_values();
        assert(open_dma()==0);opened();
        const unsigned before=writes;
        assert(os_dma_open_restore(limit)==0&&writes==before);   /* resident: DMA0 stays open */
    }else if(!strcmp(test,"nonsecure-reset")){
        /* 13.1.7.1: every channel Non-secure after reset; the write is not needed and not made. */
        sec_reset=0xffff;reset_values();
        assert(open_dma()==0);opened();
    }else if(!strcmp(test,"supervised")){
        lifetime=A733_LIFETIME_SUPERVISED;
        assert(open_dma()==0);opened();
    }else if(!strcmp(test,"open-quiet")){
        /* boot0 left DMA0 open with every channel quiet and other routes: it goes back through reset first. */
        bus=0x10001;mbus=1;dma[0x34/4]=0x3;dma[0x38/4]=0xfffc;dma[0x28/4]=0;
        assert(open_dma()==0);opened();assert(reset_entries==1);
    }else if(!strcmp(test,"open-busy")){
        bus=0x10001;mbus=1;dma[0x30/4]=1;
        assert(open_dma()==1&&writes==0);
    }else if(!strcmp(test,"mixed-gates")){
        bus=0x10000;
        assert(open_dma()==1&&writes==0);
    }else if(!strcmp(test,"remote")){
        e902=1;assert(open_dma()==9&&writes==0);
    }else if(!strcmp(test,"pending")){
        pending=1u<<(143%32);assert(open_dma()==10&&writes==0);
    }else if(!strcmp(test,"i2s-live")){
        i2s_bus=1;assert(open_dma()==8&&writes==0);
    }else if(!strcmp(test,"audio")){
        devices=SS_DEVICE_AUDIO_I2S;
        assert(open_dma()==0);opened();assert((gate&0x60006u)==0x60006u);
    }else if(!strcmp(test,"no-audio")){
        assert(open_dma()==0);opened();assert(gate==0);
    }else if(!strcmp(test,"audio-pll-live")){
        devices=SS_DEVICE_AUDIO_I2S;pll=1u<<31;
        assert(open_dma()==7&&writes==0);
    }else if(!strcmp(test,"deadline")){
        limit=1;assert(open_dma()==3);
    }else if(!strcmp(test,"security")){
        ignore_security=1;assert(open_dma()==6);
    }else if(!strcmp(test,"return")){
        /* The returning lifetime: opened as in any session, closed again after EL1's retirement, the security word and
         * the audio gate back to what the ROM handed over. */
        lifetime=A733_LIFETIME_RETURN;sec_reset=0;reset_values();devices=SS_DEVICE_AUDIO_I2S;
        keep_security=1;   /* a reset that does not restore the security word */
        assert(open_dma()==0);opened();
        assert(os_dma_open_restore(limit)==0);
        assert(bus==0&&mbus==0&&gate==0);
        bus=0x10001;mbus=1;assert(dma[0x20/4]==0);   /* written back before the reset */
    }else if(!strcmp(test,"return-drift")){
        lifetime=A733_LIFETIME_RETURN;
        assert(open_dma()==0);dma[0x34/4]=1;
        assert(os_dma_open_restore(limit)==1&&(bus&0x10001)==0x10001);
    }else if(!strcmp(test,"return-busy")){
        lifetime=A733_LIFETIME_RETURN;
        assert(open_dma()==0);dma[(0x100+0x40)/4]=1;
        assert(os_dma_open_restore(limit)==1&&(bus&0x10001)==0x10001);
    }else if(!strcmp(test,"fixture-return")){
        /* The returning I2S fixture's lifetime: its own EL3 owns DMA0 (apps/os/audio-return.c); no MMIO here. */
        lifetime=A733_LIFETIME_RETURN;devices=SS_DEVICE_AUDIO_I2S;
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
        assert(open_dma()==0&&os_dma_open_restore(limit)==0&&writes==0&&bus==0);
#else
        abort();
#endif
    }else if(!strcmp(test,"fixture-resident")){
        /* The fixture image in a resident session: the OS owns DMA0 there too. */
        assert(open_dma()==0);opened();
    }else abort();
    return 0;
}
