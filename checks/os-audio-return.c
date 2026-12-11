/* A register model for the returning audio EL3 sequence. */
#include "audio-return.h"
#include "a733_board_application.h"
#include "sunstone_app.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

#define BUS 0x02002704u
#define MBUS 0x020025e4u
#define DMA 0x04601000u
#define AUDIO_GATE 0x0200391cu
#define AUDIO_GATE_STATUS 0x0200399cu
#define E902_BGR 0x0701021cu
#define SPI_PENDING 0x03400210u

static uint32_t bus,mbus=0x4,e902,pending,gate=0x20002,pll,i2s_module;
static uint32_t dma[0x500/4]={ [0x20/4]=0xa54a, [0x34/4]=0xffff, [0x38/4]=0xffff };
static unsigned dma_reads,writes,ignore_security;
static uint32_t devices=SS_DEVICE_AUDIO_I2S;

unsigned board_session_lifetime(void){return A733_LIFETIME_RETURN;}
uint32_t os_session_devices(void){return devices;}
uint64_t a733_smp_counter(void){static uint64_t ticks;return ticks+=24;}

uint32_t os_audio_return_test_read(uintptr_t a)
{
    if(a==BUS)return bus;
    if(a==MBUS)return mbus;
    if(a==E902_BGR)return e902;
    if(a==AUDIO_GATE)return gate;
    if(a==AUDIO_GATE_STATUS)return gate&(gate<<16);
    if(a==0x02002280u)return pll;
    if(a==0x02003200u)return i2s_module;
    if(a==SPI_PENDING)return pending;
    if(a>=DMA&&a<DMA+sizeof(dma)){
        assert((bus&0x10001)==0x10001&&(mbus&1));
        ++dma_reads;
        return dma[(a-DMA)/4];
    }
    assert((a>=0x0200320cu&&a<=0x020032c0u)||a==0x07010210u||a==0x07050008u||
           a==0x03400110u||a==0x03400310u);
    return 0;
}

void os_audio_return_test_write(uintptr_t a,uint32_t value)
{
    ++writes;
    if(a==BUS){bus=value;return;}
    if(a==MBUS){mbus=value;return;}
    if(a==AUDIO_GATE){gate=value;return;}
    assert(a==DMA+0x20||a==DMA+0x28||a==DMA+0x34||a==DMA+0x38);
    assert((bus&0x10001)==0x10001&&(mbus&1));
    if(a!=DMA+0x20||!ignore_security)dma[(a-DMA)/4]=value;
}

int main(int argc,char **argv)
{
    assert(argc==2);
    const char *test=argv[1];
    if(!strcmp(test,"no-grant")){
        devices=0;
        assert(!os_audio_return_check()&&!os_audio_return_prepare(0)&&!os_audio_return_restore(0));
        assert(!writes&&!dma_reads);
        return 0;
    }
    unsigned refused=0;
    if(!strcmp(test,"running")){bus=0x10001;refused=1;}
    if(!strcmp(test,"i2s-live")){i2s_module=1u<<31;refused=8;}
    if(!strcmp(test,"remote")){e902=0x10003;refused=9;}
    if(!strcmp(test,"pending")){pending=1u<<15;refused=10;}
    if(refused){
        assert(os_audio_return_check()==refused&&!writes&&!dma_reads);
        return 0;
    }
    assert(!os_audio_return_check()&&!writes&&!dma_reads);
    if(!strcmp(test,"deadline")){
        assert(os_audio_return_prepare(400)==3&&!writes&&!dma_reads);
        return 0;
    }
    if(!strcmp(test,"security")){
        ignore_security=1;
        assert(os_audio_return_prepare(24000)==6&&writes==4);
        assert(dma[0x20/4]==0xa54a&&dma[0x28/4]==0&&dma[0x34/4]==0xffff&&dma[0x38/4]==0xffff);
        return 0;
    }
    if(!strcmp(test,"audio-pll-live")){
        pll=1u<<31;
        assert(os_audio_return_prepare(24000)==7&&!writes&&gate==0x20002);
        return 0;
    }
    if(!strcmp(test,"busy-at-entry")){
        dma[0x30/4]=1u<<31;
        assert(os_audio_return_prepare(24000)==5&&writes==3);
        return 0;
    }
    assert(!os_audio_return_prepare(24000));
    assert(gate==0x60006);
    assert(dma[0x20/4]==0xa54b&&dma[0x28/4]==4&&dma[0x34/4]==1&&dma[0x38/4]==0);
    const unsigned old=writes;
    if(!strcmp(test,"busy-at-return")||!strcmp(test,"remote-at-return")||!strcmp(test,"route-drift")||!strcmp(test,"i2s-drift")){
        if(!strcmp(test,"busy-at-return"))dma[0x30/4]=1u<<31;
        if(!strcmp(test,"remote-at-return"))e902=0x10003;
        if(!strcmp(test,"route-drift"))dma[0x34/4]=3;
        if(!strcmp(test,"i2s-drift"))i2s_module=1;
        assert(os_audio_return_restore(24000)&&writes==old);
        return 0;
    }
    assert(!strcmp(test,"nominal"));
    assert(!os_audio_return_restore(24000));
    assert(gate==0x20002);
    assert(!bus&&mbus==0x4&&dma[0x20/4]==0xa54a&&dma[0x28/4]==0);
    assert(dma[0x34/4]==0xffff&&dma[0x38/4]==0xffff);
    return 0;
}
