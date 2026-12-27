/* Production resident supervision with modeled service progress and WDT0.
 * The FreeRTOS shim supplies task context; no hardware is accessed. The
 * application's completion does not stop the OS: renewal goes on after it. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_rtos.h"
#include "os.h"
#include "boot-timeline.h"
#include "application.h"
#include "sd_hw.h"
#include "sd-file-region.h"
#include "storage.h"
#include "sunstone_storage.h"
#include "sunstone_usb_service.h"
#include "owner-memory.h"
#include "a733_storage_fence.h"
#include "a733_storage_bounds.h"
static uint64_t ticks=12000000;
static unsigned reloads,finished,succeeded;
uint64_t a733_fault_pending;
int os_watchdog_reload(void *owner){assert(owner==&ticks);++reloads;return 1;}
/* The GP2 policy word (apps/os/watchdog.c): the running value is asked for once every service has reported (the
 * watchdog unit writes the card's word only on a card boot). */
static int policy_word;static unsigned policy_writes;
int os_watchdog_policy(void *owner,int running)
{assert(owner==&ticks);if(running!=policy_word){++policy_writes;policy_word=running;}return 1;}
int os_application_finished(void){return finished;}
int os_application_stopped(void){return finished;}
int os_npu_complete(void){return 0;}
static void model_main(void){}
const struct ss_application ss_application={.name="model",.main=model_main};
const struct os_task_row os_task_rows[OS_TASKS]={
    {"pmic",1000000},{"usb0",1000000},{"typec",1000000},
    {"power",1000000},{"usb2",1000000},{"application",0},OS_TASK_TABLE};
/* Every image links the GPU queue; with no GPU fault and no waiting recognizer its state is idle (0). */
unsigned os_gpu_queue_state(void){return 0;}
/* The supervisor's pass at the instant an open reads the clock for its services' first report. */
int board_resident_renew(void *,uint64_t);
static int supervise_in_open,race_open;
static unsigned counter_reads;
static void open_usb(void *unused)
{
    assert(os_service_open(OS_SERVICE_USB_HOST)==0);
    assert(os_services_healthy(host_time_us())==1);
}
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{
    static struct { struct ss_input_event event; uint8_t instance; } input;
    assert(bytes==sizeof(input.event)+1&&access==SS_MEMORY_READ);
    *base=&input;
    return SS_MEMORY_OK;
}
static uint64_t open_counter(void)
{
    ++counter_reads;
    if(race_open){race_open=0;host_run_now(open_usb,NULL);}
    if(supervise_in_open){supervise_in_open=0;assert(board_resident_renew(&ticks,0)==1);}
    return host_counter();
}
#define a733_smp_counter open_counter
#include SERVICES_SOURCE
#undef a733_smp_counter
/* The storage service's startup pass, which services.c declares weak: when it settled, in the supervisor's
 * microseconds; 0 before (mode 7). */
static uint64_t volume_settled_us=1;
uint64_t os_storage_settled_us(void){return volume_settled_us;}
static TaskHandle_t main_task;
TaskHandle_t os_application_main_task(void){return main_task;}
static BaseType_t app_tag(void *arg){(void)arg;return pdPASS;}
static struct ss_worker_watch watch[2];
static uint32_t token[2];
static void arm_worker(void *arg)
{
    unsigned i=(uintptr_t)arg;
    struct ss_worker_watch *w=&watch[i];
    assert(!ss_worker_watch_arm(w,20000)); /* Untagged OS task. */
    vTaskSetApplicationTaskTag(NULL,app_tag);
    uint32_t old=ss_worker_watch_arm(w,20000);
    static struct ss_worker_watch duplicate;
    assert(old&&!ss_worker_watch_arm(w,20000)&&!ss_worker_watch_arm(&duplicate,20000));
    assert(!ss_worker_watch_disarm(w,old));
    token[i]=ss_worker_watch_arm(w,20000);
    assert(token[i]&&ss_worker_progress(w,old)<0&&ss_worker_watch_disarm(w,old)<0);
}
static unsigned completed,healthy;
static struct a733_boot_timeline timeline;

/* The volume worker serializes one call. The real SD owner runs against
 * two slot headers and a partition table, through the real write fence. */
static struct os_boot boot={.boot_source=A733_BOOT_SOURCE_CARD,.slot=1,.generation=2,.card_sectors=200000,
    .trial={.unit=16384,.cid={1,2,3,4}}};
const struct os_boot *os_boot(void){return &boot;}
static struct slot_header slots[2];
static struct a733_storage_bounds bounds;
static uint8_t blobs[3][A733_STORAGE_FENCE_BYTES];
static unsigned reads,writes,fences,scenario,stopping;
static int read_sector(void *ctx,uint64_t sector,uint32_t count,uint8_t *data)
{
    assert(count==1);
    ++reads;
    if(!sector){
        static const uint8_t mbr[512]={[450]=12,[455]=0x20,[456]=2,[459]=0x10,[510]=0x55,[511]=0xaa};
        memcpy(data,mbr,512);
    }else{
        assert(sector==49152||sector==16384);
        memcpy(data,&slots[sector==16384],512);
        if(writes&&scenario==14)data[0]^=1;
    }
    return 1;
}
static int write_sector(uint64_t sector,uint32_t count,const uint8_t *data)
{
    assert(healthy&&!stopping&&sector==16384&&count==1&&!writes);
    assert(a733_storage_bounds_allows(&bounds,sector,count)&&!a733_storage_bounds_allows(&bounds,49152,1));
    memcpy(&slots[1],data,512);
    ++writes;
    return 1;
}
static void observe(void *unused)
{
    healthy=board_resident_renew(&ticks,0);
    if(scenario==12)stopping=1;
    if(scenario==13)host_advance_us(40000);
}
static int bind_fence(const uint8_t *blob,size_t n)
{
    assert(fences<3&&n<=sizeof blobs[0]);
    const uint8_t *copy=memcpy(blobs[fences++],blob,n);
    if(fences==1)return a733_storage_bounds_parse(&bounds,copy,n)&&a733_storage_bounds_verify(&bounds,NULL,NULL);
    if(fences==2)host_run_at(host_time_us()+100,observe,NULL);
    if(fences==3&&scenario==15)return 0;
    return a733_storage_bounds_renew(&bounds,copy,n);
}
static int yes(void){return 1;}
static int allocation(uint32_t *active,uint32_t *unit){*active=*unit=16384;return 1;}
const struct os_sd_hw *os_sd_open_owner(void)
{
    static const struct os_sd_device device={.sync.read=read_sector,.buffer_sectors=1};
    static const struct os_sd_hw hw={.device=&device,.cid=boot.trial.cid,.sectors=200000,.sector_addressed=1,
        .write_admitted=yes,.allocation_unit=allocation,.live=yes,.fence=bind_fence,.fence_renew=bind_fence,.write_piece=write_sector};
    assert(sunstone_deadline_register());
    return &hw;
}
uint64_t os_sd_diag[4];
uint32_t os_sd_bank_first[3],os_sd_bank_reopen[3];
int os_stop_requested(void){return stopping;}
int os_application_live(void){return !finished;}
void board_fail_note(uint32_t site,uint32_t value,const void *caller){abort();}
void *os_guarded_task_stack(uint32_t words){return &ticks;}
TaskHandle_t os_task_create_static(const void *space,TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb)
{return host_task_create(name,entry,arg,priority);}
int os_application_wake_task_locked(TaskHandle_t t){abort();}
void os_application_wake_task(TaskHandle_t t){abort();}
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *ctx){abort();}
int os_application_wait_unless(uint64_t until,int (*ready)(void)){abort();}
int os_sd_start(void);
struct work { int (*run)(struct os_volume *,void *); void *context; int result; };
static void serve(void *p)
{
    struct work *w=p;
    assert(os_sd_card_open()&&os_sd_file_writable()&&reads==1);
    w->result=w->run(NULL,w->context);
}
int os_storage_exclusive_until(int (*run)(struct os_volume *,void *),void *context,uint64_t until)
{
    struct work w={run,context};
    assert(until>host_time_us()&&until!=UINT64_MAX);
    host_call(host_server_create("storage",3),serve,&w);
    return w.result;
}
static void confirm(unsigned mode)
{
    scenario=mode;
    assert(ss_card_boot_confirm()==0&&!reads&&!writes);
    boot.trial.attempt=1;
    for(unsigned i=0;i<2;++i){
        struct slot_header *h=&slots[i];
        h->slot=i;h->generation=1+i;h->flags=SLOT_FLAG_AUTONOMOUS|(i?SLOT_FLAG_PENDING:0);
        h->extent[0].first_sector=65536+i*32768;
        storage_digest_bytes(h,offsetof(struct slot_header,sha256),h->sha256);
        memcpy(i?boot.trial.candidate:boot.trial.fallback,h->sha256,32);
    }
    if(mode==11)slots[0].entry^=1;
    assert(os_sd_start());
    int result=ss_card_boot_confirm();
    assert((mode==10?result==1:result<0)&&ss_card_boot_confirm()<0);
    assert(writes==(mode==10||mode==14||mode==15)&&reads<=6);
    if(mode==10)assert(reads==6&&slots[1].flags==SLOT_FLAG_AUTONOMOUS);
    if(mode==15)assert(!os_sd_file_writable());
    else assert(!a733_storage_bounds_allows(&bounds,16384,1));
}
static void advance_worker(void *arg)
{
    unsigned i=(uintptr_t)arg;
    assert(!ss_worker_progress(&watch[i],token[i]));
    ++completed;
}
static void task(void *argument)
{
    unsigned mode=*(unsigned *)argument;
    host_advance_us(1000000);ticks=host_counter();
    if(mode==0){ /* board_live refusal bypasses renewal entirely. */
        assert(board_resident_stop_detail()==0);
        return;
    }
    if(mode==1){ /* Completion cannot hide selected services that never report. */
        finished=succeeded=1;
        assert(board_resident_renew(&ticks,4*24000000)==1);
        assert(!reloads&&!policy_writes);return;
    }
    if(mode==6){ /* An optional service opened after the first expiry is watched only once its windows run. */
        static const uint8_t follows[OS_TASKS]=OS_TASK_SERVICES;
        for(unsigned i=0;i<OS_TASKS;++i)if(follows[i]>=OS_SERVICE_COUNT||service_class[follows[i]]==OS_CORE)board_service_progress(i);
        assert(board_resident_renew(&ticks,0)==1);
        assert(os_service_status(OS_SERVICE_THERMAL)==OS_READY && os_service_status(OS_SERVICE_RADIO)==OS_UNSTARTED);
        supervise_in_open=1;
        assert(os_service_open(OS_SERVICE_RADIO)==0&&!supervise_in_open);
        assert(os_service_status(OS_SERVICE_RADIO)==OS_REQUESTED);
        /* A fault reported while the owner brings the service up is final. */
        os_service_absent(OS_SERVICE_RADIO);os_service_ready(OS_SERVICE_RADIO);
        assert(os_service_failed(OS_SERVICE_RADIO)&&os_service_open(OS_SERVICE_RADIO)==-1);

        /* Interrupt the first open at its counter read with a second opener. */
        os_service_owner(OS_SERVICE_USB_HOST,xTaskGetCurrentTaskHandle());
        race_open=1;
        assert(ss_input_open(1)==1&&!race_open&&ulTaskNotifyTake(pdTRUE,0)==1);
        os_service_ready(OS_SERVICE_USB_HOST);
        os_usb_service_connected(OS_USB_KEYBOARD);
        struct ss_input_event key={.attachment=1,.kind=SS_INPUT_KEY,.usage=4,.value=1},event;
        assert(os_usb_service_input(0,&key)==1);
        const unsigned before=counter_reads;
        assert(ss_input_event(&event)==1&&event.usage==4&&counter_reads==before);
        return;
    }
    if(mode==7){ /* The radio's tasks wait for the volume: a mount slower than their window does not stop the renewal. */
        static const uint8_t follows[OS_TASKS]=OS_TASK_SERVICES;
        volume_settled_us=0;
        for(unsigned i=0;i<OS_TASKS;++i)if(follows[i]>=OS_SERVICE_COUNT||service_class[follows[i]]==OS_CORE)board_service_progress(i);
        assert(board_resident_renew(&ticks,0)==1);
        assert(os_service_open(OS_SERVICE_RADIO)==0);
        const unsigned before=reloads;
        /* 2.4 s of card open and mount, twice the radio's window, with every other task reporting. */
        for(unsigned step=0;step<4;++step){
            host_advance_us(600000);ticks=host_counter();
            for(unsigned i=0;i<OS_TASKS;++i)if(i!=OS_TASK_RADIO&&i!=OS_TASK_NETWORK)board_service_progress(i);
            assert(board_resident_renew(&ticks,0)==1);
        }
        assert(reloads>=before+2);   /* renewed once per OS_RENEW_US */
        /* The windows start at the settlement: 0.6 s after it the radio's silence is inside them, 1.2 s after it not. */
        volume_settled_us=host_counter()/24;
        for(unsigned step=0;step<2;++step){
            host_advance_us(600000);ticks=host_counter();
            for(unsigned i=0;i<OS_TASKS;++i)if(i!=OS_TASK_RADIO&&i!=OS_TASK_NETWORK)board_service_progress(i);
            assert(board_resident_renew(&ticks,0)==!step);
        }
        assert(board_resident_stop_detail()==OS_TASK_RADIO+1u);
        return;
    }
    for(unsigned i=0;i<OS_TASKS;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==1);
    assert(policy_word==1&&policy_writes==1);
    if(mode>=8){
        main_task=xTaskGetCurrentTaskHandle();
        vTaskSetApplicationTaskTag(NULL,app_tag);
        assert(!ss_worker_watch_arm(&watch[0],20000));
        assert(board_service_deadline_register(OS_TASK_APPLICATION));
        TaskHandle_t a=host_server_create("stalled",3),b=host_server_create("live",3);
        host_call(a,arm_worker,NULL);
        host_call(b,arm_worker,(void *)1);
        host_advance_us(20000);
        assert(board_resident_renew(&ticks,0)==1); /* Exactly at the window. */
        host_call(b,advance_worker,(void *)1);
        if(mode>=10)host_call(a,advance_worker,NULL);
        assert(ss_worker_progress(&watch[0],token[0])<0);
        assert(ss_worker_watch_disarm(&watch[0],token[0])<0);
        host_advance_us(1000);
        board_service_progress(OS_TASK_APPLICATION);
        finished=mode==9;
        if(finished)healthy=board_resident_renew(&ticks,0);
        else confirm(mode);
        if(mode>10)return;
        if(mode==10){assert(healthy==1&&completed==2);return;}
        assert(!healthy&&completed==1);
        uint64_t record=board_resident_stop_record();
        assert((uint32_t)record==token[0]&&record>>60==8&&((record>>32)&0xffffff)==21);
        assert(board_resident_stop_detail()==OS_TASK_APPLICATION+1);
        uint32_t rtc[]={
            [SUNSTONE_CRUMB_FAULT/4]=(uint32_t)SUNSTONE_CRUMB_FAULT_MAGIC<<24|SUNSTONE_CRUMB_FAIL_LEVEL<<16|4u<<8,
            [SUNSTONE_CRUMB_ESR/4]=SUNSTONE_CRUMB_BOARD_STOP,
            [SUNSTONE_CRUMB_ELR/4]=record>>32,[SUNSTONE_CRUMB_FAR/4]=(uint32_t)record
        };
        timeline.retained_stop=board_read_retained_stop((uint32_t)A733_CARD_LOOP_MAGIC<<24|1u,rtc);
        assert(timeline.retained_stop==record);
        assert(board_resident_halt_renew(&ticks)==1);
        return;
    }
    finished=1;succeeded=mode!=2;
    if(mode==3)a733_fault_pending=1;
    if(mode==4){host_advance_us(2000000);ticks=host_counter();} /* Stale service. */
    unsigned before=reloads;
    int result=board_resident_renew(&ticks,4*24000000);
    if(mode==3||mode==4){
        assert(result==0&&reloads==before);
        if(mode==4)assert(board_resident_stop_detail()!=0);
        return;
    }
    assert(result==1);
    host_advance_us(1000000);ticks=host_counter();
    for(unsigned i=0;i<OS_TASKS;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==before+1);
}
int main(int argc,char **argv)
{
    assert(argc==2||argc==5);
    unsigned mode=(unsigned)atoi(argv[1]);
    if(argc==5){
        timeline.slot=argv[2][0]-'A';
        timeline.generation=strtoull(argv[3],NULL,10);
    }
    host_rtos_run(task,&mode,2,10000000);
    if(argc==5)
        printf("%c %llu %s %u %u %u\n",'A'+(int)timeline.slot,(unsigned long long)timeline.generation,
               argv[4],completed,healthy,(uint32_t)timeline.retained_stop);
    else puts("PASS resident completion");
    return 0;
}
