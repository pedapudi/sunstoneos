/* Actual PMIC, rail, pin, clock, SDIO and card composition on modeled MMIO. */
#define PMIC_MODEL_NO_MAIN
#include "a733-pmic.c"
#include <stdlib.h>
#include <string.h>
#include "a733_radio_platform_native.h"
#include "a733_radio_result.h"
#include "a733_fault_order.h"
struct radio_model {
    struct pmic_model power;
    struct a733_radio_platform radio;
    uint32_t sdc[256];
    uint8_t card[3][0x20000];
    uint32_t cmd5_argument; /* the last CMD5's */
    /* The data path through the FIFO: words the card sent and not yet read; a CMD53 write's bytes as they arrive.
     * At a bus point (index: 0 25 MHz, 1 50 MHz, 2 150 MHz, 3 200 MHz) the card's tuning block reads correctly at sample
     * delays window[point][0..1]; at tune_hang delays CMD19 never completes; bad_read, bad_write and lost_read make the
     * CMD53 data at that point arrive changed, be refused by the card's CRC check, or never arrive. no_f0 makes the card
     * refuse CMD53 to function 0; s18a makes it answer S18A. */
    uint32_t fifo[1024];unsigned fifo_head,fifo_count;uint64_t tune_hang;
    uint8_t written[512];unsigned write_fn,write_address,write_bytes,write_seen;
    unsigned window[4][2],bad_read,bad_write,lost_read,no_f0,s18a,tune_commands;
    unsigned commands,ready_queries,accesses,register_retained,fail_write,fail_command,fail_pm1;
    uint64_t pins_at,enabled_at,module_at,first_host_at;
    uint64_t pins_ticks,enabled_ticks;
    unsigned fraction,gpio_cost;
};
static struct radio_model r;
/* Every PMIC register data write, with the PM1 level and time at which it happened. */
static struct {uint8_t reg,value;unsigned pm1;uint64_t at;} pmic_log[16];
static unsigned pmic_log_count,stuck_enable,guard_config;
static unsigned retained_note_calls,retained_note_line,retained_note_clocks_failed;
void a733_radio_platform_retained_note(const struct a733_radio_platform *p,unsigned line,const void *here)
{
    (void)here;
    if(p==&r.radio){
        ++retained_note_calls;
        retained_note_line=line;
        retained_note_clocks_failed=atomic_load_explicit(&r.power.clocks.failed,memory_order_acquire);
    }
}
static void pmic_logged(void *v,uint8_t reg,uint8_t value)
{
    struct radio_model *m=v;assert(pmic_log_count<16);
    pmic_log[pmic_log_count].reg=reg;pmic_log[pmic_log_count].value=value;
    pmic_log[pmic_log_count].pm1=!!(*pmic_model_word(&m->power,0x07025040)&2);
    pmic_log[pmic_log_count++].at=m->power.now;
    if(stuck_enable&&reg==0x21)m->power.pmic[0x21]&=(uint8_t)~4u; /* The output refuses to turn on. */
}
/* One line per record for the host decoder check: RESULT name hex. */
static void *report_allocate(void *context,size_t bytes){++*(unsigned *)context;return malloc(bytes);}
static void report_release(void *context,void *memory){(void)context;free(memory);}
static void emit_result(const char *name,const struct a733_radio_platform *p,unsigned scan)
{
    static unsigned allocations;
    struct a733_radio_report report;
    const struct a733_radio_allocator memory={report_allocate,report_release,&allocations};
    assert(a733_radio_report_init(&report,&memory));
    a733_radio_report_platform(&report,p);
    if(scan){
        static const uint8_t bssid_a[6]={0x02,0x11,0x22,0x33,0x44,0x55},bssid_b[6]={0x02,0xaa,0xbb,0xcc,0xdd,0xee};
        a733_radio_report_firmware(&report);a733_radio_report_identity(&report,0x00080001,0x20);
        a733_radio_report_ap(&report,bssid_a,2437,-61);
        a733_radio_report_ap(&report,bssid_b,5180,-48);
        a733_radio_report_ap(&report,bssid_a,2437,-55);
        a733_radio_report_scan_done(&report,3);
    }
    if(scan==2){ /* Far more access points than any fixed list: 300, then the record is longer than its head. */
        for(unsigned i=0;i<300;++i){
            uint8_t bssid[6]={2,0,0,0,(uint8_t)(i>>8),(uint8_t)i};
            a733_radio_report_ap(&report,bssid,(uint16_t)(2412+5*(i%11)),(int8_t)(-30-(int)(i%60)));
        }
        a733_radio_report_scan_done(&report,303);
    }
    size_t bytes=a733_radio_report_bytes(&report);
    uint8_t *record=malloc(bytes);
    assert(!a733_radio_report_encode(&report,record,bytes-1)); /* Too small a buffer writes nothing. */
    assert(a733_radio_report_encode(&report,record,bytes)==bytes);
    printf("RESULT %s ",name);
    for(size_t i=0;i<bytes;++i)printf("%02x",record[i]);
    printf("\n");
    free(record);a733_radio_report_release(&report);
}
static int radio_pin_write(void *v,uintptr_t a,uint32_t value)
{
    unsigned rising=a==0x07025040&&(value&2)&&!(*pmic_model_word(v,a)&2);
    if(rising&&((struct radio_model *)v)->fail_pm1)return 0; /* The pin manager's write fails. */
    if(rising)r.power.now+=r.gpio_cost;
    int result=pmic_model_pin_write(v,a,value);
    if(rising){r.enabled_ticks=r.power.now*24+r.fraction;
        assert(r.enabled_ticks-r.pins_ticks>=10000*24);r.enabled_at=r.power.now;}
    return result;
}
/* Owner checks and clock reads, counted: the clock read that skips the owner check (now_owned) is taken only inside a
 * controller call whose owner the platform has checked. */
static unsigned owner_checks,owned_now_reads,checked_now_reads;
static int radio_now(void *v,uint64_t *out)
{++checked_now_reads;*out=((struct radio_model *)v)->power.now;return 1;}
static int radio_current(void *v){++owner_checks;return !((struct radio_model *)v)->power.worker;}
static int radio_now_owned(void *v,uint64_t *out)
{
    struct radio_model *m=v;
    assert(m->radio.host.entered&&m->radio.checked_call==m->radio.host.calls&&!m->power.worker);
    ++owned_now_reads;*out=m->power.now;return 1;
}
static int radio_enter(void *v,uint64_t deadline)
{struct radio_model *m=v;return pmic_model_pin_enter(&m->power,deadline);}
static void radio_leave(void *v){pmic_model_pin_leave(&((struct radio_model *)v)->power);}
/* As a733_platform_lock_retain: the faulted holder gives the lock back; register_retained records that it did. */
static void radio_retain(void *v)
{struct radio_model *m=v;assert(m->power.register_held);m->register_retained=1;pmic_model_pin_leave(&m->power);}
static void host_accessible(struct radio_model *m)
{
    /* Only widening holds the register lock, for its module-clock change. */
    assert(m->radio.pin_lease.id);
    assert(!m->power.register_held || m->radio.host.state==SUNXI_SDIO_WIDENING || m->radio.host.state==SUNXI_SDIO_RETIMING);
    assert(a733_rail_status(&m->power.rails,&m->radio.rail)==A733_RAIL_READY);
    assert(m->enabled_at && m->power.now-m->enabled_at>=50000);
    assert((*pmic_model_word(&m->power,0x02002d1c)&0x10001)==0x10001);
    uint32_t module=*pmic_model_word(&m->power,0x02002d10)&0x87001f1f;
    assert(module==0x8000001d || (m->radio.four_bit && (module==0x81000007 || module==0x81000003 || module==0x81000000 || module==0x82000000)));
    if(!m->first_host_at)m->first_host_at=m->power.now;
}
/* The bus point the module clock gives. */
static unsigned model_point(struct radio_model *m)
{
    uint32_t module=*pmic_model_word(&m->power,0x02002d10)&0x07001f1f;
    return module==0x01000000?3:module==0x02000000?2:module==0x01000003?1:0;
}
static void fifo_push(struct radio_model *m,const uint8_t *bytes,unsigned n)
{
    for(unsigned i=0;i<n;i+=4){
        assert(m->fifo_count<1024);
        m->fifo[(m->fifo_head+m->fifo_count++)%1024]=bytes[i]|bytes[i+1]<<8|bytes[i+2]<<16|(uint32_t)bytes[i+3]<<24;
    }
}
static int radio_read(void *v,uintptr_t a,uint32_t *out)
{
    struct radio_model *m=v;++m->accesses;
    assert(a733_radio_platform_native_address(a,0));
    if(a>=0x04021000 && a<=0x04021300) {
        host_accessible(m);unsigned off=a-0x04021000;
        if(!off){if(m->sdc[0]&7u)m->fifo_count=0;m->sdc[0]&=~7u;}
        if(off==0x3c){*out=m->fifo_count<<17|(m->fifo_count?0:4u);return 1;}
        if(off==0x200){
            if(!m->fifo_count){*out=0xdeadbeef;return 1;}
            *out=m->fifo[m->fifo_head];m->fifo_head=(m->fifo_head+1)%1024;--m->fifo_count;return 1;
        }
        *out=m->sdc[off/4];return 1;
    }
    assert(m->power.register_held);*out=*pmic_model_word(&m->power,a);return 1;
}
/* The plain accessors: only SDC1, only inside a controller call whose entry passed host_time. */
static int radio_read(void *,uintptr_t,uint32_t *);
static int radio_write(void *,uintptr_t,uint32_t);
static unsigned owned_accesses;
static int radio_read_owned(void *v,uintptr_t a,uint32_t *out)
{
    struct radio_model *m=v;
    assert(a>=0x04021000&&a<=0x04021300&&m->radio.host.entered&&m->radio.host_checked);++owned_accesses;
    return radio_read(v,a,out);
}
static int radio_write_owned(void *v,uintptr_t a,uint32_t value)
{
    struct radio_model *m=v;
    assert(a>=0x04021000&&a<=0x04021300&&m->radio.host.entered&&m->radio.host_checked);++owned_accesses;
    return radio_write(v,a,value);
}
static int radio_write(void *v,uintptr_t a,uint32_t value)
{
    struct radio_model *m=v;++m->accesses;
    assert(a733_radio_platform_native_address(a,1));
    if(a>=0x04021000 && a<=0x04021300) {
        host_accessible(m);unsigned off=a-0x04021000;
        if(off==0x38){assert(!(value&(1u<<16)));m->sdc[off/4]&=~value;return 1;}
        if(off==0x200){
            assert(m->write_seen<m->write_bytes);
            for(unsigned b=0;b<4;++b)m->written[m->write_seen++]=(uint8_t)(value>>(8*b));
            if(m->write_seen<m->write_bytes)return 1;
            if(m->bad_write&(1u<<model_point(m))){m->sdc[0x38/4]|=1u<<7;return 1;} /* The card's CRC status is negative. */
            for(unsigned i=0;i<m->write_bytes;++i)m->card[m->write_fn][m->write_address+i]=m->written[i];
            m->sdc[0x38/4]|=8;return 1;
        }
        if(!off&&(value&2))m->fifo_count=0;
        m->sdc[off/4]=value;if(off!=0x18)return 1;
        if(value&(1u<<21)){m->sdc[off/4]&=~(1u<<31);return 1;}
        m->sdc[off/4]&=~(1u<<31); /* The controller has loaded the command. */
        unsigned command=value&63;uint32_t arg=m->sdc[0x1c/4];
        assert(command==3 || command==5 || command==7 || command==19 || command==52 || command==53);
        m->commands+=command!=19;m->sdc[0x38/4]|=4;m->sdc[0x20/4]=0; /* commands: all but a sweep's CMD19s, counted apart */
        if(command==m->fail_command){m->sdc[0x38/4]=(m->sdc[0x38/4]&~4u)|0x100;return 1;} /* No response. */
        /* The card's bus speed select covers the clock of every command: SDR104 at 150 and 200 MHz, high speed or
         * faster at 50 MHz. */
        {unsigned point=model_point(m),select=(m->card[0][0x13]>>1)&7;assert(point<2||select==3);assert(point!=1||select>=1);}
        if(command==19) {
            /* Four-bit tuning block; outside the window an even delay fails its CRC and an odd one reads changed. */
            static const uint8_t pattern[64]={0xff,0x0f,0xff,0x00,0xff,0xcc,0xc3,0xcc,0xc3,0x3c,0xcc,0xff,0xfe,0xff,0xfe,0xef,
                0xff,0xdf,0xff,0xdd,0xff,0xfb,0xff,0xfb,0xbf,0xff,0x7f,0xff,0x77,0xf7,0xbd,0xef,0xff,0xf0,0xff,0xf0,0x0f,0xfc,0xcc,0x3c,
                0xcc,0x33,0xcc,0xcf,0xff,0xef,0xff,0xee,0xff,0xfd,0xff,0xfd,0xdf,0xff,0xbf,0xff,0xbb,0xff,0xf7,0xff,0xf7,0x7f,0x7b,0xde};
            unsigned point=model_point(m),delay=m->sdc[0x144/4]&63;++m->tune_commands;
            assert((m->sdc[0x144/4]&0x80)&&!(m->sdc[0x5c/4]&0x80000000u)&&m->sdc[0x10/4]==64&&m->sdc[0x14/4]==64&&!arg);
            if(m->tune_hang&(UINT64_C(1)<<delay)){m->sdc[0x38/4]&=~4u;return 1;}
            uint8_t block[64];memcpy(block,pattern,64);
            if(delay<m->window[point][0]||delay>m->window[point][1]){
                if(!(delay&1)){m->sdc[0x38/4]|=1u<<7;return 1;}
                block[delay]^=0x10;
            }
            fifo_push(m,block,64);m->sdc[0x38/4]|=8;return 1;
        }
        if(command==53) {
            unsigned fn=(arg>>28)&7,address=(arg>>9)&0x1ffff,count=arg&511,point=model_point(m);
            assert(arg&(1u<<26)&&!(arg&(1u<<27))&&m->sdc[0x14/4]==(count?count:512));
            /* At an SDR104 point reads sample in the old timing mode at the tuned delay; writes in the new mode with
             * phases 0 and delay 0. */
            if(point>=2)assert((arg>>31)?(m->sdc[0x5c/4]&0x80000331u)==0x80000000u&&m->sdc[0x144/4]==0x80:
                !(m->sdc[0x5c/4]&0x80000331u)&&m->sdc[0x144/4]==(0x80u|m->radio.host.sample_delay));
            if(!fn&&m->no_f0){m->sdc[0x20/4]=0x200;return 1;} /* FUNCTION_NUMBER: the card refuses */
            m->sdc[0x20/4]=0x1000;
            if(arg>>31){m->write_fn=fn;m->write_address=address;m->write_bytes=count?count:512;m->write_seen=0;return 1;}
            if(m->lost_read&(1u<<point))return 1;
            uint8_t data[512];memcpy(data,m->card[fn]+address,count?count:512);
            if(m->bad_read&(1u<<point))data[3]^=1;
            fifo_push(m,data,count?count:512);m->sdc[0x38/4]|=8;return 1;
        }
        if(command==5) {
            m->sdc[0x20/4]=(2u<<28)|0x00ff8000|(m->s18a?1u<<24:0);m->cmd5_argument=arg; /* S18A clear: the I/O is already at 1.8 V */
            if(arg && ++m->ready_queries>1)m->sdc[0x20/4]|=1u<<31;
        } else if(command==3)m->sdc[0x20/4]=0x12340000;
        else if(command==7)assert(arg==0x12340000);
        else {
            unsigned fn=(arg>>28)&7,address=(arg>>9)&0x1ffff;assert(fn<3);
            if(arg>>31)m->card[fn][address]=(uint8_t)arg;
            m->sdc[0x20/4]=m->card[fn][address];
        }
        return 1;
    }
    assert(m->power.register_held);
    if(a==0x03400198){assert(value==4);*pmic_model_word(&m->power,0x03400118)&=~4u;}
    else {
        assert(a==0x02002d10 || a==0x02002d1c);
        if(a==0x02002d10 && (value&(1u<<31))) {
            assert(m->enabled_at && m->power.now-m->enabled_at>=50000);m->module_at=m->power.now;
            assert(m->power.now*24+m->fraction-m->enabled_ticks>=50000*24);
        }
        if(a==0x02002d1c && (value&(1u<<16)))assert(m->module_at && m->power.now-m->module_at>=10);
        *pmic_model_word(&m->power,a)=value;
        if(m->fail_write)return 0;
    }
    return 1;
}
static int radio_barrier(void *v){(void)v;return 1;}
static void radio_cis(struct radio_model *m,unsigned function)
{
    unsigned address=0x1000+function*0x100;
    for(unsigned i=0;i<3;++i)m->card[0][function*256+9+i]=(uint8_t)(address>>(8*i));
    m->card[0][function*256]=7;uint8_t *p=m->card[0]+address;
    *p++=0x20;*p++=4;*p++=0xa1;*p++=0xc8;*p++=0x82;*p++=function==2?1:0; /* c8a1:0182 on function 2, c8a1:0082 elsewhere */
    *p++=0x22;
    if(function){*p++=42;p[0]=1;p[13]=2;p[28]=function==1?0:50;p+=42;}
    else {*p++=4;*p++=0;*p++=0;*p++=2;*p++=0x32;}
    *p=0xff;
}
static int radio_try_setup(enum a733_radio_rail supply)
{
    /* Each setup represents a separate simulated board lifetime, with its own fault order. */
    memset(&r,0,sizeof(r));pmic_model_setup(&r.power);atomic_store(&a733_fault_order_counter,0u);
    r.power.pins.operations.write=radio_pin_write;
    *pmic_model_word(&r.power,0x02002000)=0xf8000000u|(99u<<16)|(99u<<8);
    *pmic_model_word(&r.power,0x02002580)=1u<<31;
    *pmic_model_word(&r.power,0x02002588)=1u<<31;
    *pmic_model_word(&r.power,0x020025c0)=1u<<24;
    *pmic_model_word(&r.power,0x020025e0)=1u<<30;
    *pmic_model_word(&r.power,0x0200259c)=0x30001;
    r.sdc[0x300/4]=0x03050530;r.sdc[0x5c/4]=0x81710000;
    pmic_log_count=0;
    r.power.pmic_written=pmic_logged;r.power.observer=&r;
    for(unsigned i=0;i<3;++i)radio_cis(&r,i);
    r.card[0][0]=0x43;r.card[0][1]=3;r.card[0][8]=2;r.card[0][0x13]=1; /* SHS: the card supports high speed */
    r.card[0][0x14]=7;r.card[0][0x15]=0x31; /* SDR50, SDR104, DDR50; driver types A, C and D, type A selected */
    r.card[0][0x10]=0x40;r.card[0][0x12]=1; /* function 0 block size 64; SMPC */
    r.window[2][0]=10;r.window[2][1]=50;r.window[3][0]=20;r.window[3][1]=45;
    /* The vendor wlan and bt power helpers enable BLDO5 (VCC-PG) and CLDO1
     * (VCC-PM) at 1.8V from VBAT's always-on DCDC1; DCDC8 is not in that path. */
    struct a733_radio_platform_config config={.owner=42,.handoff=200,
        .deadline_us=3000000,
        .topology={201,A733_RADIO_DCDC1,supply,A733_RADIO_CLDO1,supply},
        .fabric={0,1u<<31,1u<<31},.fabric_hz={24000000,24000000,24000000},
        .card={.supported_ocr=0x00300000,.command_timeout=20000,.ready_poll_interval=100}};
    for(unsigned i=0;i<8;++i)config.desired[i].function=i<6?2:i==6?0:1;
    const struct a733_radio_platform_ops ops={radio_now,radio_current,radio_enter,
        radio_leave,radio_retain,radio_read,radio_write,radio_barrier,NULL,NULL,radio_read_owned,radio_write_owned,radio_now_owned};
    int ok=a733_radio_platform_init(&r.radio,&config,&ops,&r,&r.power.clocks,
        &r.power.pins,&r.power.rails,&r.power.provider);
    if(ok&&guard_config)assert(a733_radio_platform_first_run_guard(&r.radio)&&!a733_radio_platform_first_run_guard(&r.radio));
    return ok;
}
static void radio_setup(void){assert(radio_try_setup(A733_RADIO_BLDO5));}
static enum a733_radio_platform_result radio_step(void)
{
    r.power.now+=100;
    assert(pmic_model_step(&r.power)!=A733_PMIC_RETAINED);
    unsigned was_enabled=*pmic_model_word(&r.power,0x07025040)&2;
    unsigned had_pins=r.radio.pin_lease.id!=0;
    enum a733_radio_platform_result result=a733_radio_platform_poll(&r.radio);
    if(!had_pins && r.radio.pin_lease.id){r.pins_at=r.power.now;r.pins_ticks=r.power.now*24+r.fraction;}
    unsigned enabled=*pmic_model_word(&r.power,0x07025040)&2;
    if(!was_enabled && enabled){assert(r.pins_at && r.power.now-r.pins_at>=10000);r.enabled_at=r.power.now;}
    assert(!(*pmic_model_word(&r.power,0x07025040)&4)); /* PM2 level preserved. */
    return result;
}
/* PERI0 at 2400 MHz with its 400 MHz branch (divider 6) enabled and gated on; gated 2 also its 300 MHz branch. */
static void radio_peri0(unsigned gated)
{
    *pmic_model_word(&r.power,0x020020a0)=0xff000000u|(1u<<20)|(99u<<8);
    uint32_t branch=(1u<<11)|(1u<<2)|(1u<<1)|(gated==2?(1u<<9)|(1u<<5)|(1u<<4):0u);
    *pmic_model_word(&r.power,0x02003908)=gated?branch|(branch<<16):0;
    *pmic_model_word(&r.power,0x02003988)=branch<<16;
}
static void four_bit_ready(void)
{
    enum a733_radio_platform_result status=A733_RADIO_PENDING;
    for(unsigned i=0;i<40000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
    assert(status==A733_RADIO_READY && r.radio.host.wide && r.radio.host.state==SUNXI_SDIO_READY);
}
static void retained_without_io(void)
{
    unsigned accesses=r.accesses,writes=r.power.writes;
    assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_RETAINED);
    assert(r.accesses==accesses && r.power.writes==writes);
    assert(a733_clock_token_status(&r.power.clocks,&r.radio.clock)==A733_CLOCK_INVALID);
    /* The radio keeps its own clock and rail leases; the shared registry is not failed by the radio's fault. */
    assert(!atomic_load_explicit(&r.power.clocks.failed,memory_order_acquire)||r.power.provider.failed);
    assert(!r.radio.rail.id||r.radio.rail_retained);
}
static void minimum_power_intervals(void)
{
    for(unsigned costly=0;costly<2;++costly){
        radio_setup();r.fraction=23;r.gpio_cost=costly?17:0;
        for(unsigned i=0;i<2000&&r.radio.stage!=12;++i)assert(radio_step()!=A733_RADIO_RETAINED);
        assert(r.radio.stage==12&&r.radio.pin_lease.id);
        r.power.now=r.radio.wait_since+10000;r.fraction=0;
        assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_PENDING&&r.radio.stage==12&&!r.enabled_at);
        ++r.power.now;assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_PENDING&&r.radio.stage==13);
        r.fraction=23;assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_PENDING&&r.radio.stage==14);
        assert(r.enabled_at&&r.radio.wait_since==r.enabled_at);
        r.power.now=r.radio.wait_since+50000;r.fraction=0;
        assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_PENDING&&r.radio.stage==14&&!r.module_at);
        ++r.power.now;assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_PENDING&&r.radio.stage==15);
        r.power.now=r.radio.config.deadline_us;
        assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_RETAINED&&!r.module_at);
    }
}
int main(void)
{
    minimum_power_intervals();
    radio_setup();
    enum a733_radio_platform_result status=A733_RADIO_PENDING;
    for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
    assert(status==A733_RADIO_READY && r.radio.card.function_count==2 && r.radio.host.card_hz==400000);
    emit_result("ready",&r.radio,0);emit_result("ready-scanned",&r.radio,1);emit_result("ready-many",&r.radio,2);
    assert(r.radio.rail_count==3 && r.radio.rail_index==3 && !r.radio.pmic_request.id && !r.radio.power_on);
    assert(r.radio.snapshots[0].programmed_uv==3300000 && r.radio.snapshots[1].programmed_uv==1800000 &&
        r.radio.snapshots[2].programmed_uv==1800000);
    assert(!pmic_log_count); /* Supplies already on at 1.8V are never written. */
    assert(r.first_host_at>=r.enabled_at+50000 && r.power.provider.pin.id && r.radio.pin_lease.id);
    struct a733_clock_token collision={0};
    assert(a733_clock_acquire(&r.power.clocks,99,0,A733_CLOCK_SDC1,1000000,&collision)==A733_CLOCK_BUSY);
    assert(a733_clock_acquire(&r.power.clocks,99,0,A733_CLOCK_RADIO_MODULE,1000000,&collision)==A733_CLOCK_BUSY);
    struct a733_rail_token rail_collision={0};
    assert(a733_rail_acquire(&r.power.rails,99,0,A733_RAIL_BIT(A733_RAIL_BLDO5),1000000,&rail_collision)==A733_RAIL_BUSY);
    struct a733_radio_borrow token;struct sdio_card *card=0;
    assert(!a733_radio_platform_borrow(&r.radio,80,(void *)&r.power.pins,&card));
    assert(a733_radio_platform_borrow(&r.radio,80,&token,&card) && card==&r.radio.card);
    assert(!a733_radio_platform_borrow(&r.radio,81,&token,&card));
    struct a733_radio_borrow forged=token;++forged.generation;unsigned level=9;
    assert(a733_radio_platform_wake(&r.radio,&forged,r.power.now+1000,&level)==A733_RADIO_INVALID&&level==9);
    uint64_t deadline=r.power.now+1000;
    struct sunxi_sdio_request request;struct sunxi_sdio_result result;
    assert(sdio_card_cmd52(card,1,0x40,1,1,0x7a,&request));
    assert(sunxi_sdio_submit(&r.radio.host,&request,deadline));
    /* One owner check per controller call, at its first time read; every read of the call then takes the owned clock. */
    owner_checks=owned_now_reads=checked_now_reads=0;unsigned polls=0;
    for(unsigned i=0;i<20 && r.radio.host.state!=SUNXI_SDIO_DONE;++i){++r.power.now;sunxi_sdio_poll(&r.radio.host);++polls;}
    assert(sunxi_sdio_take_result(&r.radio.host,&result) && !result.error && result.response==0x7a);
    assert(owner_checks==polls&&!checked_now_reads&&owned_now_reads>polls);
    r.power.now=deadline+1;deadline=r.power.now+1000;
    *pmic_model_word(&r.power,0x07025040)|=1;
    assert(a733_radio_platform_wake(&r.radio,&token,deadline,&level)==A733_RADIO_READY && level==1);
    assert(a733_radio_platform_wake(&r.radio,&token,deadline,(void *)&r.power.rails)==A733_RADIO_INVALID);
    /* A request whose own deadline passes before the controller driver polls again is stopped by the clock check, and
     * captured once with the controller's live registers (struct a733_radio_host_timeout). */
    assert(!r.radio.host_timeout.at_us);
    const uint64_t accepted=r.radio.host.last_now;
    assert(sunxi_sdio_submit(&r.radio.host,&request,deadline-500));r.power.now=deadline-250;
    r.sdc[0x48/4]=0x1234;r.sdc[0x90/4]=0x5678;const uint32_t raw=r.sdc[0x38/4];
    sunxi_sdio_poll(&r.radio.host);
    assert(r.radio.host.state==SUNXI_SDIO_FAULT&&r.radio.host.result.error==SUNXI_SDIO_TIMEOUT&&r.radio.fault);
    {const struct a733_radio_host_timeout *c=&r.radio.host_timeout;
     assert(c->submitted_us==accepted&&c->deadline_us==deadline-500&&c->at_us==deadline-250&&c->seen_us==accepted);
     assert(!c->stop_deadline_us&&c->rint==raw&&c->tbc0==0x1234&&c->chda==0x5678);
     assert((c->state&255u)==SUNXI_SDIO_QUEUED&&(c->state&16384u)&&!(c->state&256u)&&c->state>>16==RSTAGE_READY);}
    assert(a733_radio_platform_wake(&r.radio,&token,deadline+1000,&level)==A733_RADIO_RETAINED);
    retained_without_io();
    /* DCDC8 is not in the vendor radio power path: it never becomes a radio supply. */
    assert(!radio_try_setup(A733_RADIO_DCDC8));
    assert(!radio_try_setup(A733_RADIO_CLDO1)); /* PG is BLDO5. */
    /* Vendor order with BLDO5 off at handoff and a different selector: PM1 low,
     * selector then enable written under an exclusive lease, every supply read
     * back strictly, 10ms before PM1 rises, 50ms before the module clock. */
    radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a; /* off, code 26, bits 7:5 = 1 */
    status=A733_RADIO_PENDING;
    for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
    assert(status==A733_RADIO_READY && pmic_log_count==2);
    assert(pmic_log[0].reg==0x2e && pmic_log[0].value==0x20+13 && !pmic_log[0].pm1);
    assert(pmic_log[1].reg==0x21 && pmic_log[1].value==0xff && !pmic_log[1].pm1);
    assert(r.power.pmic[0x2e]==0x2d && (r.power.pmic[0x21]&4) && r.power.pmic[0x2f]==13);
    assert(r.radio.power_on && r.radio.rail_verify && r.enabled_at>=pmic_log[1].at+10000);
    assert(r.first_host_at>=r.enabled_at+50000);
    assert(r.radio.snapshots[1].rail==A733_RAIL_BLDO5 && r.radio.snapshots[1].enabled && r.radio.snapshots[1].programmed_uv==1800000);
    /* Shutdown with a readback at every step, in order: PM1 low, controller quiesce, module and bus
     * clocks off, BLDO5 off. Only the borrow holder may ask, and nothing is usable afterwards. */
    {
        struct a733_radio_borrow down_token={0},none={0};struct sdio_card *down_card=0;
        assert(!a733_radio_platform_shutdown(&r.radio,&down_token,r.power.now+400000)); /* Not borrowed yet. */
        assert(a733_radio_platform_borrow(&r.radio,80,&down_token,&down_card));
        struct a733_radio_borrow forged=down_token;++forged.generation;
        assert(!a733_radio_platform_shutdown(&r.radio,&none,r.power.now+400000));
        assert(!a733_radio_platform_shutdown(&r.radio,&forged,r.power.now+400000));
        assert(!a733_radio_platform_shutdown(&r.radio,&down_token,r.power.now)); /* Deadline in the past. */
        assert(a733_radio_platform_shutdown(&r.radio,&down_token,r.power.now+400000));
        assert(!a733_radio_platform_shutdown(&r.radio,&down_token,r.power.now+400000));
        unsigned order[16],n=0,last=r.radio.stage;enum a733_radio_platform_result down=A733_RADIO_PENDING;order[n++]=last;
        for(unsigned i=0;i<400&&down!=A733_RADIO_DOWN;++i){
            down=radio_step();assert(down!=A733_RADIO_RETAINED);
            if(r.radio.stage!=last&&n<16){order[n++]=last=r.radio.stage;}
        }
        assert(down==A733_RADIO_DOWN&&n==7);
        assert(order[0]==RSTAGE_SHUTDOWN_PM1);
        assert(order[n-1]==RSTAGE_DOWN&&r.radio.stage==RSTAGE_DOWN);
        for(unsigned i=1;i<n;++i)assert(order[i]>order[i-1]); /* Steps never run out of order. */
        assert(!(*pmic_model_word(&r.power,0x07025040)&2));                    /* PM1 low. */
        assert(r.sdc[0x04/4]==0&&r.sdc[0x30/4]==0&&r.sdc[0x8c/4]==0);           /* Card clock stopped, interrupts masked. */
        assert(!(*pmic_model_word(&r.power,0x02002d10)&(1u<<31)));              /* Module clock gate off. */
        assert(!(*pmic_model_word(&r.power,0x02002d1c)&0x10001));               /* Bus gate off, reset asserted. */
        assert(pmic_log_count==3&&pmic_log[2].reg==0x21&&pmic_log[2].value==0xfb&&!pmic_log[2].pm1); /* BLDO5 off after PM1 low. */
        assert(r.power.pmic[0x2e]==0x2d&&!(r.power.pmic[0x21]&4)&&r.power.pmic[0x2f]==13);
        assert(r.radio.host.state==SUNXI_SDIO_QUIESCED&&!r.radio.pmic_request.id);
        {unsigned down_level=9;assert(a733_radio_platform_wake(&r.radio,&down_token,r.power.now+1000,&down_level)==A733_RADIO_INVALID);}
        assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_DOWN);
    }
    /* First-run guard: observes DCDC8 and the pad power words before any write and
     * proceeds only if BLDO5 is off (or on at 1.8V), PG does not read 3.3 V, CLDO1 is 1.8V and DCDC1 is code 23. */
    guard_config=1;
    radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
    *pmic_model_word(&r.power,0x02000048)=1u<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
    status=A733_RADIO_PENDING;
    for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
    assert(pmic_log_count==2 && r.radio.rail_count==4 && r.radio.guard_done);
    emit_result("guard-ready",&r.radio,0);
    assert(((r.radio.pad_power[1]>>12)&3)==1 && ((r.radio.pad_power[3]>>2)&3)==3);
    {unsigned seen=0;for(unsigned i=0;i<4;++i)if(r.radio.snapshots[i].rail==A733_RAIL_DCDC8){
        seen=1;assert(r.radio.snapshots[i].selector==100 && !r.radio.snapshots[i].decoded);}
     assert(seen);}
    /* PG at 1.8 V (11) or Invalid (00, 01) with BLDO5 off: the guard passes and the power-on goes ahead. */
    for(unsigned pg=0;pg<4;++pg) {
        if(pg==2)continue;
        radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
        *pmic_model_word(&r.power,0x02000048)=pg<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
        assert(r.radio.guard_done&&r.radio.power_on&&!r.radio.refused&&!r.radio.already_on&&pmic_log_count==2);
        assert(((r.radio.pad_power[1]>>12)&3)==pg);
        if(pg==3)emit_result("guard-pg-1v8",&r.radio,0);
    }
    for(unsigned mismatch=0;mismatch<4;++mismatch) {
        if(mismatch==1)continue; /* BLDO5 already on at 1.8 V is no longer a refusal: see the already-on case below. */
        radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
        if(mismatch==0)*pmic_model_word(&r.power,0x02000048)=2u<<12; /* PG supplied at 3.3V */
        if(mismatch==2)r.power.pmic[0x2f]=14;                        /* CLDO1 at 1.9V */
        if(mismatch==3)r.power.pmic[0x12]=22;                        /* DCDC1 at code 22 */
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<2000 && status!=A733_RADIO_RETAINED;++i)status=radio_step();
        /* Every observation is kept and nothing is written, PM1 stays low. */
        assert(status==A733_RADIO_RETAINED && !pmic_log_count && !r.first_host_at && !r.radio.pin_lease.id);
        assert(!(*pmic_model_word(&r.power,0x07025040)&2));
        if(mismatch==0)emit_result("guard-pg-supplied",&r.radio,0);
        /* A guard refusal changes nothing: the register lock is left, not retained, and the leases stay live. */
        if(mismatch==0){
            assert(r.radio.refused&&!r.register_retained&&r.radio.fail_stage==RSTAGE_GUARD&&(r.radio.fail_line>>8)==4);
            assert(a733_clock_token_status(&r.power.clocks,&r.radio.clock)==A733_CLOCK_OK);
            assert(a733_rail_status(&r.power.rails,&r.radio.rail)!=A733_RAIL_RETAINED);
            assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_RETAINED&&!r.register_retained);
        }
        if(mismatch==0)assert(r.radio.fail_line==(0x400u|2u<<4|1u)); /* PG at 3.3 V, PG condition only. */
        if(mismatch>=2)assert(!r.radio.refused); /* The rail checks before the guard still retain. */
        if(mismatch==0){assert(r.radio.guard_done && ((r.radio.pad_power[1]>>12)&3)==2);}
        if(mismatch==3)assert(!r.radio.guard_done); /* The earlier DCDC1 check refuses first. */
        if(mismatch==2)assert(!r.radio.guard_done);
    }
    /* Failure after the power-on writes: PM1 low, then the SDC1 clocks, then BLDO5 off (the bring-up's off steps),
     * each read back, and only then the retention. No response to CMD5, an error on CMD3 or CMD7, and a failing PM1
     * write after power-on, which leaves BLDO5 on: it goes off only once PM1 reads low. */
    for(unsigned failure=0;failure<4;++failure) {
        radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
        *pmic_model_word(&r.power,0x02000048)=1u<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
        if(failure==0)r.fail_command=5;
        if(failure==1)r.fail_command=3;
        if(failure==2)r.fail_command=7;
        if(failure==3)r.fail_pm1=1;
        status=A733_RADIO_PENDING;unsigned aborted_first=0;
        for(unsigned i=0;i<4000&&status!=A733_RADIO_RETAINED;++i) {
            r.power.now+=100;(void)pmic_model_step(&r.power);status=a733_radio_platform_poll(&r.radio);
            if(r.radio.aborting&&!aborted_first){aborted_first=1;assert(!r.radio.fault);} /* Not retained yet. */
        }
        assert(status==A733_RADIO_RETAINED&&aborted_first&&r.radio.abort_done&&r.radio.fault);
        assert(!(*pmic_model_word(&r.power,0x07025040)&2));                       /* PM1 low. */
        if(failure!=3) {                                                           /* BLDO5 off after PM1 low, */
            assert(!(r.power.pmic[0x21]&4)&&r.power.pmic[0x2e]==0x2d&&pmic_log_count==3);
            assert(pmic_log[2].reg==0x21&&pmic_log[2].value==0xfb&&!pmic_log[2].pm1);
        } else assert((r.power.pmic[0x21]&4)&&pmic_log_count==2);                 /* on while PM1 did not go low. */
        assert(!(*pmic_model_word(&r.power,0x02002d10)&(1u<<31)));                /* SDC1 module gate off, */
        assert(!(*pmic_model_word(&r.power,0x02002d1c)&0x10001));                 /* bus gate off, reset asserted. */
        assert(r.radio.contained==A733_RADIO_CONTAINED&&r.radio.fault_order==1&&!r.power.register_held);
        if(failure!=3)assert((r.radio.abort_flags&16u)&&(r.radio.abort_flags&14u)==14u); /* Every readback matched. */
        else assert(!(r.radio.abort_flags&16u)&&(r.radio.abort_flags&4u)&&!(r.radio.abort_flags&8u)); /* PM1 failed; SDC1 still reset. */
        assert(!r.first_host_at||failure!=3);
        emit_result("failure-shutdown",&r.radio,0);
    }
    /* The station fails after READY, or during transport setup (the platform is READY in both): an outside retain
     * starts the failure shutdown, later retains never cut it short, and the polls complete it with PM1 low,
     * SDC1 reset and gated and BLDO5 off. The platform records no failure line of its own for it. A step that hangs past the deadline ends
     * in the ordinary retention with the shutdown unfinished. */
    for(unsigned hang=0;hang<2;++hang) {
        radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
        *pmic_model_word(&r.power,0x02000048)=3u<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
        assert(r.radio.stage==RSTAGE_READY&&r.radio.power_on&&(r.power.pmic[0x21]&4));
        assert(a733_radio_platform_retain(&r.radio)==A733_RADIO_PENDING&&r.radio.aborting&&!r.radio.fault);
        for(unsigned again=0;again<3;++again)
            assert(a733_radio_platform_retain(&r.radio)==A733_RADIO_PENDING&&r.radio.aborting&&!r.radio.fault&&!r.radio.abort_done);
        assert(!r.radio.fail_line); /* An outside retain is not a platform failure site. */
        retained_note_calls=0;retained_note_line=0;retained_note_clocks_failed=1;
        if(hang) {
            r.power.now+=3000000; /* Past the abort's deadline. */
            status=a733_radio_platform_poll(&r.radio);
            assert(status==A733_RADIO_RETAINED&&r.radio.fault&&!r.radio.abort_done&&(r.power.pmic[0x21]&4));
            assert(!a733_radio_platform_clean(&r.radio)&&a733_clock_token_status(&r.power.clocks,&r.radio.clock)==A733_CLOCK_INVALID);
            /* The retained-note hook ran, and the radio's fault left the shared clock registry healthy. */
            assert(retained_note_calls==1&&retained_note_line&&!retained_note_clocks_failed);
            /* The unfinished shutdown still ends contained: PM1 low, SDC1 reset and gated, the lock given back. */
            assert(r.radio.contained==A733_RADIO_CONTAINED&&r.radio.fault_order==1&&!r.power.register_held);
            assert(!(*pmic_model_word(&r.power,0x07025040)&2)&&!(*pmic_model_word(&r.power,0x02002d10)&(1u<<31))&&
                   !(*pmic_model_word(&r.power,0x02002d1c)&0x10001));
            continue;
        }
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<4000&&status!=A733_RADIO_RETAINED;++i) {
            r.power.now+=100;(void)pmic_model_step(&r.power);status=a733_radio_platform_poll(&r.radio);
            assert(!r.radio.fault||status==A733_RADIO_RETAINED);
        }
        assert(status==A733_RADIO_RETAINED&&r.radio.abort_done&&r.radio.fault&&(r.radio.abort_flags&16u));
        assert(!(*pmic_model_word(&r.power,0x07025040)&2));            /* PM1 low. */
        assert(!(r.power.pmic[0x21]&4)&&r.power.pmic[0x2e]==0x2d);      /* BLDO5 off, its selector as programmed. */
        assert(!(*pmic_model_word(&r.power,0x02002d1c)&0x10001)&&r.radio.contained==A733_RADIO_CONTAINED);
        assert(!r.radio.fail_line&&!r.radio.refused);
        /* A completed failure shutdown leaves the module off: the failure is clean, nothing is retained, and the
         * record carries it. */
        assert(a733_radio_platform_clean(&r.radio)&&!r.register_retained&&!retained_note_calls);
        assert(a733_clock_token_status(&r.power.clocks,&r.radio.clock)==A733_CLOCK_OK);
        assert(a733_rail_status(&r.power.rails,&r.radio.rail)!=A733_RAIL_RETAINED);
    }
    /* The radio as a knock-on (composition item 2): another owner took an earlier fault number, so the radio's own
     * number is the later one, which its note carries for the image to order; the radio still ends contained, with SDC1
     * reset and gated and PM1 low. Its shutdown is cut off by the deadline here, before the BLDO5 step, so every rail
     * stays as programmed. */
    {
        radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
        *pmic_model_word(&r.power,0x02000048)=3u<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
        uint32_t earlier=0;(void)a733_fault_order_take(&earlier);
        uint8_t rails[256];memcpy(rails,r.power.pmic,sizeof(rails));
        retained_note_calls=0;
        assert(a733_radio_platform_retain(&r.radio)==A733_RADIO_PENDING&&r.radio.fault_order==earlier+1);
        r.power.now+=3000000;
        assert(a733_radio_platform_poll(&r.radio)==A733_RADIO_RETAINED&&r.radio.fault&&retained_note_calls==1);
        assert(r.radio.contained==A733_RADIO_CONTAINED&&!memcmp(rails,r.power.pmic,sizeof(rails)));
        assert(!(*pmic_model_word(&r.power,0x07025040)&2)&&!(*pmic_model_word(&r.power,0x02002d10)&(1u<<31))&&
               !(*pmic_model_word(&r.power,0x02002d1c)&0x10001));
        puts("PASS radio fault: SDC1 reset and gated, PM1 low, every rail as programmed, the fault order taken; a knock-on's note carries the later number");
    }
    /* An outside retain after an idle period longer than ABORT_US (2 s) must refresh last_now before
     * setting the abort deadline; otherwise abort_poll immediately expires and retains the clock registry. */
    {
        radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;r.power.pmic[0x2e]=0x3a;
        *pmic_model_word(&r.power,0x02000048)=3u<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
        assert(r.radio.stage==RSTAGE_READY&&r.radio.power_on&&(r.power.pmic[0x21]&4));
        retained_note_calls=0;
        r.power.now+=2500000; /* Idle > ABORT_US without polling the platform. */
        assert(a733_radio_platform_retain(&r.radio)==A733_RADIO_PENDING&&r.radio.aborting&&!r.radio.fault);
        status=A733_RADIO_PENDING;
        for(unsigned i=0;i<4000&&status!=A733_RADIO_RETAINED;++i) {
            r.power.now+=100;(void)pmic_model_step(&r.power);status=a733_radio_platform_poll(&r.radio);
        }
        assert(status==A733_RADIO_RETAINED&&r.radio.abort_done&&a733_radio_platform_clean(&r.radio)&&!retained_note_calls);
        assert(a733_clock_token_status(&r.power.clocks,&r.radio.clock)==A733_CLOCK_OK);
    }
    /* A reset left BLDO5 on at 1.8V and PG reads 1.8V: the guard accepts, the writes are skipped, the waits stay,
     * and the shutdown still turns BLDO5 off. */
    radio_setup();*pmic_model_word(&r.power,0x02000048)=3u<<12;*pmic_model_word(&r.power,0x07025348)=3u<<2;
    status=A733_RADIO_PENDING;
    for(unsigned i=0;i<4000 && status!=A733_RADIO_READY;++i){status=radio_step();assert(status!=A733_RADIO_RETAINED);}
    assert(r.radio.already_on&&!r.radio.power_on&&!pmic_log_count&&r.first_host_at>=r.enabled_at+50000);
    {
        struct a733_radio_borrow token={0};struct sdio_card *card=0;
        assert(a733_radio_platform_borrow(&r.radio,80,&token,&card));
        assert(a733_radio_platform_shutdown(&r.radio,&token,r.power.now+400000));
        enum a733_radio_platform_result down=A733_RADIO_PENDING;
        for(unsigned i=0;i<400&&down!=A733_RADIO_DOWN;++i){down=radio_step();assert(down!=A733_RADIO_RETAINED);}
        assert(down==A733_RADIO_DOWN&&pmic_log_count==1&&pmic_log[0].reg==0x21&&pmic_log[0].value==0xfb&&!pmic_log[0].pm1);
    }
    emit_result("already-on",&r.radio,0);
    guard_config=0;
    /* A rail that refuses to turn on stops before PM1 rises; no host access follows. */
    radio_setup();r.power.pmic[0x21]&=(uint8_t)~4u;stuck_enable=1;
    status=A733_RADIO_PENDING;
    for(unsigned i=0;i<2000 && status!=A733_RADIO_RETAINED;++i) {
        r.power.now+=100;(void)pmic_model_step(&r.power);status=a733_radio_platform_poll(&r.radio);
    }
    assert(status==A733_RADIO_RETAINED && r.power.provider.failed && !r.first_host_at);
    assert(!(*pmic_model_word(&r.power,0x07025040)&2));
    assert(pmic_log_count==2 && r.radio.pmic_request.id);
    stuck_enable=0;
    /* Only BLDO5 can be powered on, only to 1.8V, only under an exclusive lease. */
    radio_setup();{
        struct a733_rail_token t={0};struct a733_pmic_request q={0};
        assert(a733_rail_acquire(&r.power.rails,7,A733_RAIL_BIT(A733_RAIL_BLDO5),0,1000000,&t)==A733_RAIL_PENDING);
        assert(a733_pmic_submit_power_on(&r.power.provider,7,&t,A733_RAIL_BLDO5,13,1000000,&q)==A733_PMIC_INVALID);
        assert(a733_rail_release(&r.power.rails,&t,1000000)==A733_RAIL_READY);
        assert(a733_rail_acquire(&r.power.rails,7,0,A733_RAIL_BIT(A733_RAIL_CLDO1)|A733_RAIL_BIT(A733_RAIL_BLDO5),
            1000000,&t)==A733_RAIL_PENDING);
        assert(a733_pmic_submit_power_on(&r.power.provider,7,&t,A733_RAIL_CLDO1,13,1000000,&q)==A733_PMIC_INVALID);
        assert(a733_pmic_submit_power_on(&r.power.provider,7,&t,A733_RAIL_BLDO5,14,1000000,&q)==A733_PMIC_INVALID);
        assert(a733_pmic_submit_power_on(&r.power.provider,7,&t,A733_RAIL_BLDO5,12,1000000,&q)==A733_PMIC_INVALID);
        assert(!pmic_log_count && !q.id);
    }
    /* Wrong observed rail voltage stops before module or controller writes. */
    radio_setup();r.power.pmic[0x2e]=12;
    status=A733_RADIO_PENDING;
    for(unsigned i=0;i<500 && status!=A733_RADIO_RETAINED;++i)status=radio_step();
    /* The containment's two reads of SDC1's clock words, which the radio leased first, find them off: no write. */
    assert(status==A733_RADIO_RETAINED && r.accesses==2 && !r.radio.pin_lease.id && !pmic_log_count);
    assert(r.radio.contained==A733_RADIO_CONTAINED && r.radio.fault_order==1);
    assert(r.radio.pmic_request.id); /* The request stays with the failed radio; the rail ledger is not faulted. */
    retained_without_io();
    /* A clock write with uncertain completion retains the common lock. */
    radio_setup();r.fail_write=1;status=A733_RADIO_PENDING;
    for(unsigned i=0;i<1500 && status!=A733_RADIO_RETAINED;++i)status=radio_step();
    assert(status==A733_RADIO_RETAINED && r.register_retained && r.radio.pin_lease.id && !r.first_host_at);
    retained_without_io();
    /* Four-bit request: CCCR width with read-after-write, module switch under the
     * register lock, controller verification and a CCCR reread at 25 MHz, then the bus
     * check there as the reference. A card with neither high speed (CCCR 0x13 SHS) nor
     * SDR104 stays at 25 MHz. */
    radio_setup();radio_peri0(1);r.card[0][0x13]=0;r.card[0][0x14]=0;
    assert(a733_radio_platform_four_bit(&r.radio) && !a733_radio_platform_four_bit(&r.radio));
    four_bit_ready();
    assert(r.radio.host.wide && r.radio.host.card_hz==25000000 && r.radio.settled_hz==25000000 && !r.tune_commands);
    assert((r.card[0][7]&3)==2 && r.card[0][0x13]==0 && r.sdc[0xc/4]==1 && r.sdc[0x4/4]==(1u<<16));
    assert(((r.sdc[0x140/4]>>16)&3)==3 && r.sdc[0x144/4]==(1u<<7) && !(r.sdc[0x5c/4]&0x80000000u));
    assert((*pmic_model_word(&r.power,0x02002d10)&0x87001f1f)==0x81000007 && !r.power.register_held);
    assert(r.radio.checks && r.radio.tried==1 && r.radio.passed==1 && !r.radio.fail_step && !r.radio.host.trial);
    /* High speed without SDR104: the select (BSS 1) is written before the clock, PERI0 / 4, the new timing mode with
     * sample phase 1 (the other NTSR bits kept), and the bus check at 50 MHz, which writes CCCR 0x10..0x13 back. */
    radio_setup();radio_peri0(1);r.card[0][0x14]=0;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.host.card_hz==50000000 && r.radio.settled_hz==50000000 && r.radio.host.timing==SUNXI_SDIO_HIGH_SPEED);
    assert(r.card[0][0x13]==3 && r.sdc[0x144/4]==(1u<<7) && r.sdc[0x5c/4]==0x81710110u && r.sdc[0x8/4]==UINT32_MAX);
    assert((*pmic_model_word(&r.power,0x02002d10)&0x87001f1f)==0x81000003 && !r.power.register_held);
    assert(r.radio.tried==3 && r.radio.passed==3 && r.card[0][0x10]==0x40 && r.card[0][0x12]==1);
    /* SDR104: S18A clear and CCCR 0x14 bit 1. BSS 3 at 25 MHz, PERI0 400 MHz / 1, the sweep (two delays whose CMD19
     * never completes fail on the attempt bound), the middle of the window 20..45, then the bus check at 200 MHz, whose
     * write runs in the new timing mode and returns to the tuned delay. */
    radio_setup();radio_peri0(1);r.tune_hang=3;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.host.card_hz==200000000 && r.radio.settled_hz==200000000 && r.radio.host.timing==SUNXI_SDIO_TUNED);
    assert(r.radio.host.tune_start==20 && r.radio.host.tune_width==26 && r.radio.host.sample_delay==33);
    assert(r.radio.host.tune_map==((UINT64_C(1)<<46)-(UINT64_C(1)<<20)));
    assert(r.card[0][0x13]==7 && r.sdc[0x144/4]==(0x80u|33) && r.sdc[0x5c/4]==0x01710000u && r.sdc[0x8/4]==UINT32_MAX);
    assert((*pmic_model_word(&r.power,0x02002d10)&0x87001f1f)==0x81000000 && !r.power.register_held);
    assert(r.radio.tried==9 && r.radio.passed==9 && r.radio.tune_start[1]==20 && r.radio.tune_width[1]==26 && !r.radio.tune_width[0]);
    assert(r.tune_commands>=26*SUNXI_SDIO_TUNE_REPEATS);
    /* CCCR 0x14 and 0x15 are read for the record, the CMD5 that finished enumeration carried S18R, and the report
     * carries the decision. */
    assert(r.radio.bus_speed==7 && r.radio.uhs_support==7 && r.radio.drive_strength==0x31 && r.radio.card.s18r &&
           r.cmd5_argument==(0x00300000u|1u<<24) && !(r.radio.card.ocr&(1u<<24)));
    {struct a733_radio_report report={0};a733_radio_report_platform(&report,&r.radio);
     assert(report.head.wide==(1u|7u<<8|7u<<16|0x31u<<24) && report.head.card_hz==200000000);
     assert(report.head.function_count==(2u|20u<<8|26u<<16) && report.head.cccr_revision==(r.radio.card.cccr_revision|9u<<16|9u<<20|3u<<24|1u<<26));
     assert(report.head.sdio_revision==r.radio.card.sdio_revision && report.head.sd_revision==r.radio.card.sd_revision);}
    emit_result("sdr104",&r.radio,0);
    /* A narrow window at 200 MHz (6 delays) gives way to 150 MHz on PERI0 300 MHz / 1, swept again. */
    radio_setup();radio_peri0(2);r.window[3][0]=30;r.window[3][1]=35;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.settled_hz==150000000 && r.radio.host.sample_delay==30 && r.card[0][0x13]==7);
    assert((*pmic_model_word(&r.power,0x02002d10)&0x87001f1f)==0x82000000);
    assert(r.radio.tried==13 && r.radio.passed==5 && r.radio.tune_width[1]==6 && r.radio.tune_start[0]==10 && r.radio.tune_width[0]==41);
    /* Without the 300 MHz branch, a 200 MHz check whose read never completes ends on the trial bound; high speed
     * follows: the clock first, then BSS 1. */
    radio_setup();radio_peri0(1);r.lost_read=8;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.settled_hz==50000000 && r.card[0][0x13]==3 && r.sdc[0x5c/4]==0x81710110u);
    assert(r.radio.tried==11 && r.radio.passed==3 && r.radio.fail_point==3 && r.radio.fail_step==1 &&
           r.radio.fail_error==SUNXI_SDIO_TIMEOUT);
    /* A write the card refuses at 200 MHz and data changed at 150 MHz: high speed, the first failure recorded. */
    radio_setup();radio_peri0(2);r.bad_write=8;r.bad_read=4;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.settled_hz==50000000 && r.radio.tried==15 && r.radio.passed==3);
    assert(r.radio.fail_point==3 && r.radio.fail_step==3 && r.radio.fail_error==SUNXI_SDIO_CONTROLLER_ERROR &&
           (r.radio.fail_interrupts&(1u<<7)));
    /* A card that refuses CMD53 to function 0: no checks, the sweep alone decides. */
    radio_setup();radio_peri0(1);r.no_f0=1;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.settled_hz==200000000 && !r.radio.checks && r.radio.passed==0 && r.radio.fail_point==0 &&
           r.radio.fail_step==1 && r.radio.fail_error==SUNXI_SDIO_RESPONSE_ERROR);
    /* S18A set: no CMD11, high speed. */
    radio_setup();radio_peri0(1);r.s18a=1;
    assert(a733_radio_platform_four_bit(&r.radio));four_bit_ready();
    assert(r.radio.settled_hz==50000000 && (r.radio.card.ocr&(1u<<24)) && !r.tune_commands && r.radio.tried==3);
    assert(r.radio.shared&A733_CLOCK_PERI0);
    assert(a733_radio_platform_borrow(&r.radio,80,&token,&card) && card==&r.radio.card);
    /* A controller call by another task, after one by the owner, is checked again at its own first time read: it takes
     * neither the owned clock nor a register, and the controller stops. */
    {struct sunxi_sdio_request request;
     assert(sdio_card_cmd52(card,1,0x40,1,1,0x7a,&request)&&sunxi_sdio_submit(&r.radio.host,&request,r.power.now+1000));
     owner_checks=0;++r.power.now;sunxi_sdio_poll(&r.radio.host);assert(owner_checks==1&&owned_now_reads);
     const unsigned reads=owned_now_reads,accesses=r.accesses,owned=owned_accesses;
     r.power.worker=1;++r.power.now;sunxi_sdio_poll(&r.radio.host);r.power.worker=0;
     assert(owner_checks==2&&owned_now_reads==reads&&r.accesses==accesses&&owned_accesses==owned&&
            r.radio.host.state==SUNXI_SDIO_FAULT);}
    /* Too late after the first poll; a missing 400 MHz branch stops before any
     * module or controller write. */
    assert(!a733_radio_platform_four_bit(&r.radio));
    radio_setup();radio_peri0(0);assert(a733_radio_platform_four_bit(&r.radio));
    status=A733_RADIO_PENDING;
    for(unsigned i=0;i<1500 && status!=A733_RADIO_RETAINED;++i)status=radio_step();
    assert(status==A733_RADIO_RETAINED && !r.first_host_at && !r.radio.initial_module);
    retained_without_io();
    assert(!a733_radio_platform_native_address(0x04021078,1));
    /* The IDMAC registers are the radio owner's: it moves CMD53 data by descriptor DMA. */
    assert(a733_radio_platform_native_address(0x04021084,1)&&a733_radio_platform_native_address(0x04021088,1));
    assert(!a733_radio_platform_native_address(0x04021090,1)&&a733_radio_platform_native_address(0x04021090,0));
    assert(!a733_radio_platform_native_address(0x04020000,1));
    assert(!a733_radio_platform_native_address(0x020025c0,1));
    assert(!a733_radio_platform_native_address(0x07025040,1));
    assert(owned_accesses); /* the borrowed controller's polls used the plain accessors */
    puts("PASS actual radio/PMIC/rail/pin/clock/card composition, power settling, exclusive lifetime, bounded borrowing, four-bit widening, the bus speed decision and retained faults");
    return 0;
}
