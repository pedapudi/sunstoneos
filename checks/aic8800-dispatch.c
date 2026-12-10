/* The receive dispatcher on the native transport, runtime and Wi-Fi workers. Firmware execution and RF are explicit
 * model inputs: the scan results the card returns are built here. No previous firmware upload workload is replayed,
 * and no network is linked; the network task has its own checks (checks/net-task.py). */
#define AIC8800_RUNTIME_FIXTURE_MAIN dispatch_runtime_unused_main
#include "aic8800-runtime.c"
#undef AIC8800_RUNTIME_FIXTURE_MAIN
#include "FreeRTOS.h"
#include "task.h"
#include "aic8800_data.h"
#include "aic8800_dispatch.h"
#include "platform.h"
/* The kernel heap (heap_4.c) owns this arena; the radio model links no network allocator. */
_Alignas(16) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
static struct aic8800_wifi wifi;
static struct aic8800_data data;
static StaticTask_t app_task;static StackType_t app_stack[4096];
static const uint8_t peer_mac[]={2,17,34,51,68,85};
static struct aic8800_dispatch bootstrap_dispatch;
static int mode; /* 1 events, 2 deadline, 3 active CFM, 4 ambiguous. */
static unsigned le16(const uint8_t *p){return (unsigned)p[0]|(unsigned)p[1]<<8;}
static unsigned scan_commands;
static unsigned control(uint8_t *p,uint16_t id,const uint8_t *bytes,unsigned n)
{
    unsigned total=(16+n+3)&~3u;memset(p,0,total);
    p[0]=(uint8_t)(12+n);p[1]=(uint8_t)((12+n)>>8);p[2]=0x91;
    p[4]=(uint8_t)id;p[5]=(uint8_t)(id>>8);p[10]=(uint8_t)n;p[11]=(uint8_t)(n>>8);
    if(n)memcpy(p+16,bytes,n);return total;
}
static uint64_t clock_base=100;
static int dispatch_clock(void *context,uint64_t *now)
{m.now=clock_base+xTaskGetTickCount();return now_cb(context,now);}
static unsigned scan_result_packet(uint8_t *p,unsigned number,unsigned vif)
{
    uint8_t body[53]={0};body[0]=41;body[4]=0x6c;body[5]=9;body[8]=(uint8_t)vif;body[9]=(uint8_t)-40;
    body[12]=0x80;memcpy(body+28,peer_mac,6);body[33]=(uint8_t)number;
    body[48]=0;body[49]=3;body[50]='a';body[51]='p';body[52]=(uint8_t)('0'+number);
    return control(p,0x1004,body,sizeof(body));
}
static int dispatch_write(void *ctx,uint32_t off,uint32_t value)
{
    int ok=write_cb(ctx,off,value);
    if(off==0x200&&m.write&&m.position==m.bytes){
        assert(m.transmitted[2]==0x11&&m.transmitted[8]==0&&m.transmitted[9]==0x10);++scan_commands;
        memset(receive,0,sizeof(receive));unsigned at=0;
        if(mode==3){control(receive,0x1009,NULL,0);receive[10]=0xff;receive[11]=0xff;}
        else if(mode==4){receive[0]=4;receive[2]=0x11;}
        else{
            at+=scan_result_packet(receive+at,0,2);
            /* This interface's result on 2417 MHz, a channel the scan did not ask for: the worker skips it and
             * consumes it, so the dispatcher never sees it unclaimed or claimed. */
            {const unsigned n=scan_result_packet(receive+at,9,1);receive[at+20]=0x71;at+=n;}
            const uint8_t foreign_done[]={2,0,5};at+=control(receive+at,0x1001,foreign_done,3);
            /* Lengths as the reference reads them (rwnx_cmds.c, rwnx_msg_rx.c): an SM_CONNECT_IND longer than the
             * 852 bytes read and an SM_DISCONNECT_IND of the 5 bytes read are judged by their fields, not claimed
             * as malformed; the SCANU_START_CFM below carries a byte past the 3 read. */
            uint8_t stale[900]={0};stale[9]=1;at+=control(receive+at,0x1802,stale,sizeof(stale));
            const uint8_t loss[]={3,0,1,0,0};at+=control(receive+at,0x1805,loss,5);
            for(unsigned i=0;i<5;++i)at+=scan_result_packet(receive+at,i,1);
            const uint8_t done[]={1,0,5,0};at+=control(receive+at,0x1001,done,4);
            at+=control(receive+at,0x1001,done,4); /* Duplicate before pending CFM. */
            at+=control(receive+at,0x1009,NULL,0);
        }
        m.card[1][4]=(uint8_t)(((at?at:16)+511)/512);
        if(!m.card[1][4])m.card[1][4]=1;
    }
    return ok;
}
/* The runtime, Wi-Fi and data workers at a completed bootstrap boundary, with the link down: a scan is the only
 * activity. */
static void dispatch_checkpoint(void)
{
    reset_model();host.state=SUNXI_SDIO_READY;host.card_hz=375000;host.config.ops.read32=transport_read;
    host.config.ops.write32=dispatch_write;host.config.ops.now=dispatch_clock;
    card.host=&host;card.initialized=1;card.state=SDIO_CARD_READY;card.function_count=2;card.capabilities=2;
    card.functions[1].has_manufacturer=1;card.functions[1].manufacturer=0xc8a1;card.functions[1].device=0x0082;
    card.functions[2].has_manufacturer=1;card.functions[2].manufacturer=0xc8a1;card.functions[2].device=0x0182;
    card.functions[1].max_block_bytes=512;card.functions[1].enable_timeout_ms=100;m.card[1][3]=3;
    struct aic8800_transport_config tc={.variant=AIC8800_TRANSPORT_D80_BOOTSTRAP,.pad=AIC8800_PAD_KEEP,
        .ticks_per_ms=1,.command_timeout=2000,.poll_interval=1};assert(aic8800_transport_init(&transport,&card,&tc));
    firmware.initialized=1;firmware.owner=&transport;firmware.state=AIC8800_FW_START_CONFIRMED;
    transport.firmware=&firmware;transport.state=AIC8800_TRANSPORT_START_CONFIRMED;
    struct aic8800_runtime_config rc={.read_platform_id=platform_id,.context=&m,.binding_timeout=3000};
    assert(aic8800_runtime_init(&runtime,&rc));
    assert(aic8800_transport_start_runtime(&transport,&runtime,m.now+60000));
    /* The runtime's start sequence runs on the model clock, which the scheduler's tick then continues. */
    host.config.ops.now=now_cb;
    for(unsigned i=0;i<200&&transport.power.starting;++i)step();
    assert(!transport.power.starting);clock_base=m.now-xTaskGetTickCount();host.config.ops.now=dispatch_clock;
    struct aic8800_wifi_config wc={.rf_profile_record=1,.channel_policy_record=2,.profile=1,.channel_count=1,.channels={{2412,0,1,17}}};
    assert(aic8800_wifi_init(&wifi,&wc));assert(aic8800_transport_start_wifi(&transport,&wifi,m.now+50000));
    wifi.state=AIC8800_WIFI_READY;wifi.vif=1;wifi.max_stations=8;wifi.max_vifs=4;wifi.ap_index=3;
    wifi.association_generation=1;wifi.link=AIC8800_WIFI_LINK_DOWN;
    memcpy(wifi.mac,(uint8_t[]){2,1,2,3,4,5},6);memcpy(wifi.target.bssid,peer_mac,6);
    assert(aic8800_data_init(&data));assert(aic8800_transport_start_data(&transport,&data));
}
static void dispatcher_step(void)
{aic8800_dispatch_poll(&bootstrap_dispatch);vTaskDelay(1);}
static void scan_application(void)
{
    assert(aic8800_dispatch_init(&bootstrap_dispatch,&transport));
    assert(!aic8800_dispatch_init(&bootstrap_dispatch,&transport));
    uint64_t deadline=m.now+(mode==2?400:3000);
    assert(aic8800_transport_scan(&transport,deadline));
    int identity_checked=0;
    for(unsigned i=0;i<3500;++i){
        const uint8_t *record;size_t available;
        if(!identity_checked&&aic8800_transport_receive_view(&transport,&bootstrap_dispatch,&record,&available)){
            assert(available>=16);unsigned before=m.accesses;
            aic8800_transport_poll(&transport);assert(m.accesses==before);
            assert(!aic8800_transport_retire_record(&transport,&data,record,16));
            assert(!aic8800_transport_retire_record(&transport,&bootstrap_dispatch,record+4,16));
            assert(!aic8800_transport_retire_record(&transport,&bootstrap_dispatch,record,1));identity_checked=1;
        }
        dispatcher_step();
        if(bootstrap_dispatch.faulted||(bootstrap_dispatch.event_count==4&&transport.held))break;
    }
    assert(identity_checked&&scan_commands==1);
    if(mode>=3){
        /* The transport's parser refused the record; the dispatcher only follows, so it names no line of its own. */
        assert(bootstrap_dispatch.faulted&&!bootstrap_dispatch.fault_line&&transport.state==AIC8800_TRANSPORT_FAULT&&!wifi.summary.accepted);
        assert(!bootstrap_dispatch.retired_records&&transport.cursor<transport.rx_bytes);
        unsigned accesses=m.accesses;dispatcher_step();assert(accesses==m.accesses);
        platform_puts("PASS dispatcher: ambiguous or active malformed confirmation retains terminal ownership\n");return;
    }
    assert(!bootstrap_dispatch.faulted&&bootstrap_dispatch.event_count==4&&wifi.held&&transport.held);
    assert(!aic8800_transport_consume(&transport));
    /* A held record reports no transport work at any time; only the consumer's drain can publish the pass that
     * places it (apps/board/radio.c, board run 1794712987077481541-5b26ea3e). */
    assert(!aic8800_transport_event_work(&transport,UINT64_MAX));
    if(mode==2){
        while(!bootstrap_dispatch.faulted)dispatcher_step();
        assert(transport.state==AIC8800_TRANSPORT_FAULT&&transport.held&&!wifi.summary.accepted);
    }
    uint64_t last=0;
    for(unsigned i=0;i<5;++i){
        struct aic8800_dispatch_event e;
        for(unsigned j=0;j<100&&!bootstrap_dispatch.event_count;++j)dispatcher_step();
        assert(aic8800_dispatch_take_event(&bootstrap_dispatch,&e));
        assert(e.kind==AIC8800_DISPATCH_SCAN&&e.sequence>last&&e.bytes==41&&!e.metadata.scan.frame);
        assert(e.payload[40]==(uint8_t)('0'+i));last=e.sequence;
        if(mode!=2)for(unsigned j=0;j<4;++j)dispatcher_step();
    }
    if(mode==2){
        assert(transport.held&&!bootstrap_dispatch.event_count&&bootstrap_dispatch.terminal_event_record);
        unsigned accesses=m.accesses;dispatcher_step();assert(accesses==m.accesses);
        platform_puts("PASS dispatcher: event backpressure deadline retains raw and ordered copied events\n");return;
    }
    for(unsigned i=0;i<200&&wifi.state!=AIC8800_WIFI_SCAN_DONE;++i)dispatcher_step();
    assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.summary.accepted&&wifi.summary.received==5);
    assert(wifi.summary.skipped==1&&wifi.skips.by_reason[AIC8800_WIFI_SKIP_CHANNEL]==1&&!bootstrap_dispatch.fault_line);
    assert(bootstrap_dispatch.retired_records==5&&bootstrap_dispatch.discarded_diagnostics==1);
    /* The result for another interface (vif 2) is the one scan result retired without an event. */
    assert(bootstrap_dispatch.unclaimed_scan_results==1);
    assert(bootstrap_dispatch.record_count==4&&!bootstrap_dispatch.event_count);
    platform_puts("PASS dispatcher: foreign and stale events retire before actual scan completion; FIFO backpressure preserves results\n");
}
static void dispatch_application(void *context)
{(void)context;scan_application();platform_exit(0);}
static void dispatch_arguments(void)
{
    char command[128]={0};uint64_t block[2]={(uintptr_t)command,sizeof(command)};
    register uint64_t op __asm__("x0")=0x15;register uint64_t *arg __asm__("x1")=block;
    __asm__ volatile("hlt #0xf000":"+r"(op):"r"(arg):"memory");
    if(!op)for(unsigned i=0;i+9<sizeof(command);++i){
        if(!memcmp(command+i,"events",6))mode=1;
        if(!memcmp(command+i,"deadline",8))mode=2;
        if(!memcmp(command+i,"cfm",3))mode=3;
        if(!memcmp(command+i,"ambiguous",9))mode=4;
    }
}
_Noreturn void __assert_func(const char *file,int line,const char *function,const char *expression)
{(void)function;(void)expression;platform_panic(file,(unsigned)line);}
void vApplicationStackOverflowHook(TaskHandle_t task,char *name){(void)task;platform_panic(name,0);}
void kernel_main(void)
{
    platform_init();dispatch_arguments();assert(mode);dispatch_checkpoint();
    TaskHandle_t app=xTaskCreateStatic(dispatch_application,"dispatch-app",4096,NULL,5,app_stack,&app_task);assert(app);
    vTaskStartScheduler();platform_panic("scheduler",0);
}
