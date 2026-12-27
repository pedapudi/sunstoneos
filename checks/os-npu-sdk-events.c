/* Actual SDK adapter and owner loop; runtime and RTOS effects are modeled. */
#include "../apps/os/npu-client.c"
#include "../runtime/npu_app.c"
#include "npu-queue-unlinked.c"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
int ss_npu_service_ready(void){return 1;}
struct board_application board;
static void model_main(void){}
const struct ss_application ss_application={.name="model",.main=model_main};
const unsigned os_npu_client_model=0;
static char input[4]="abc",output[4],tensor_input[4],tensor_output[4];
static unsigned loads,submits,ready,closed,waits,progresses,notifications;
static jmp_buf ended;
int os_npu_progress(void){++progresses;return 1;}
int os_npu_open(void){return 1;}
/* The open has constructed the runtime (apps/os/npu.c); the application uses the mailbox, not the queue. */
int os_npu_client_await(void){return 1;}
int os_npu_queued(void){return 0;}
static const struct os_boot boot_record={.epoch=1,.generation=2,.ready=1};
const struct os_boot *os_boot(void){return &boot_record;}
int board_service_deadline_register(unsigned service){assert(service==OS_TASK_NPU);return 1;}
int os_npu_wait(void){(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);return 1;}
void os_npu_publish_wakes(void){}
/* The stop case: the STOP comes while a job runs, and the job's own wait for its reply (apps/os/npu.c call) takes the
 * STOP's notification. The application is suspended, so no request follows and nothing else wakes the owner. */
static unsigned stop_in_job,stopping;
int os_npu_stopping(void){return (int)stopping;}
unsigned os_npu_stopped(void){return closed;}
int os_npu_load(unsigned model){assert(!model);++loads;ready=1;return 1;}
int os_npu_tensor(enum nbg_section_id kind,unsigned index,struct npu_runtime_tensor *t)
{
    assert(kind==NBG_INPUT||kind==NBG_OUTPUT);
    if(!ready||index)return 0;
    *t=(struct npu_runtime_tensor){.data=kind==NBG_INPUT?tensor_input:tensor_output,.bytes=4};
    return 1;
}
struct os_npu_fault_info os_npu_last_fault;
int os_npu_register(const void *model,size_t bytes,unsigned *entry){(void)model;(void)bytes;(void)entry;return 0;}
int os_npu_submit(uint64_t timeout)
{assert(timeout==(submits==4?UINT64_C(3000000):100));++submits;memcpy(tensor_output,tensor_input,4);stopping=stop_in_job;return 1;}
int os_npu_close(void){closed=1;return 1;}
/* After CLOSE and the stop, a run starts the NPU again; the slot keeps its loaded graph (ready stays). */
static unsigned reopens;
int os_npu_reopen(void){assert(closed);closed=0;++reopens;return 1;}
int board_live(void *v){assert(!v);return 1;}
void board_service_progress(unsigned service){(void)service;}
void os_application_wake_main(void){}   /* the application's end wait (apps/os/application.c); no application runs here */
int os_npu_quiesce_fault(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;assert(0);return 0;}
void board_fail_note(uint32_t s,uint32_t v,const void *p){(void)s;(void)v;(void)p;assert(0);}
void board_fail(void *v){(void)v;assert(0);}
void vTaskSuspend(TaskHandle_t task){assert(!task);longjmp(ended,1);}
static void notify(void *unused){(void)unused;++notifications;}
/* The runtime's plans are in the OS's EL1-private memory: the application's EL0 task cannot read them. While the application
 * runs (between the owner's waits) their pages are inaccessible, so an SDK call that reads a plan in the caller's context
 * faults here as it does on the board (board run 1793932845997995103-2af374bc, sdk_info at EL0). */
static void *el1_private;static size_t el1_private_bytes;
static void application(int running)
{assert(!mprotect(el1_private,el1_private_bytes,running?PROT_NONE:PROT_READ|PROT_WRITE));}
static struct ss_npu_model described;
uint32_t ulTaskGenericNotifyTake(UBaseType_t index,BaseType_t clear,TickType_t wait)
{
    assert(!index&&clear==pdTRUE&&wait==portMAX_DELAY);
    if(stopping){puts("the owner slept through the STOP");exit(1);}
    ++waits;
    if(waits==1)return 1; /* Thermal health update while idle. */
    if(stop_in_job) {
        assert(waits==2);application(1);
        assert(ss_npu_run(0,input,4,output,4,100)==0);
        application(0);return 1;
    }
    application(1);
    if(waits==2)assert(ss_npu_model_info(0,&described)==0);   /* described by the owner, from its plan */
    else if(waits==3) {
        assert(ss_npu_model_info(0,&described)==1&&described.inputs==1&&described.outputs==1&&
               described.input_bytes==4&&described.output_bytes==4);
        assert(ss_npu_run(0,input,4,output,4,100)==0);
    } else if(waits==4) {
        assert(ss_npu_run(0,input,4,output,4,100)==1&&!memcmp(input,output,4));
        assert(ss_npu_close()==0);
    } else if(waits==5) {
        /* Closed and stopped; the owner serves the mailbox until the application retires it, so a run starts the NPU again. */
        assert(ss_npu_close()==1&&closed&&!reopens);
        memset(output,0,4);assert(ss_npu_run(0,input,4,output,4,3000000)==0);
    } else if(waits==6) {
        assert(ss_npu_run(0,input,4,output,4,3000000)==1&&!memcmp(input,output,4)&&reopens==1&&!closed);
        assert(ss_npu_close()==0);
    } else if(waits==7) {
        assert(ss_npu_close()==1&&closed&&ss_npu_service_retire()==1);
    } else assert(0);
    application(0);
    return 1;
}
void storage_digest_init(struct storage_digest *s){(void)s;assert(0);}
int storage_digest_add(struct storage_digest *s,const void *data,size_t bytes)
{(void)s;(void)data;(void)bytes;assert(0);return 0;}
void storage_digest_end(const struct storage_digest *s,uint8_t out[32])
{(void)s;(void)out;assert(0);}
int main(int argc,char **argv)
{
    (void)argv;stop_in_job=argc>1;
    el1_private_bytes=4096;
    el1_private=mmap(NULL,el1_private_bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(el1_private!=MAP_FAILED);
    struct nbg_assembly_layout *plan_storage=el1_private;
    struct nbg_allocation_requirement *plan_table=(void *)(plan_storage+1);
    assert((uint8_t *)(plan_table+NBG_LAYOUT_ENTRIES(1,1))<=(uint8_t *)el1_private+el1_private_bytes);
    plan_storage[0].buffers=plan_table;plan_storage[0].capacity=NBG_LAYOUT_ENTRIES(1,1);
    struct npu_runtime runtime={.count=1,.plans=plan_storage};
    struct nbg_assembly_layout *plan=&runtime.plans[0];
    plan->inputs=1;plan->outputs=1;
    plan->buffers[NBG_ALLOC_INPUT].payload_bytes=4;
    plan->buffers[NBG_ALLOC_INPUT+1].payload_bytes=4;
    assert(ss_npu_service_bind_event(notify,NULL)&&os_npu_sdk_bind(&runtime));
    if(stop_in_job) {
        if(!setjmp(ended))os_npu_client_task(NULL);
        assert(waits==2&&submits==1&&closed&&os_npu_complete());
        puts("PASS a STOP during a job: the owner closes the NPU after it without another wake");return 0;
    }
    /* First use loads; another use of the same READY model reuses it. */
    assert(sdk_run(0,input,4,output,4,100)==1&&loads==1&&submits==1);
    assert(sdk_run(0,input,4,output,4,100)==1&&loads==1&&submits==2);
    /* A lost READY window requires a new LOAD even for the same model. */
    ready=0;assert(sdk_run(0,input,4,output,4,100)==1&&loads==2&&submits==3);
    assert(sdk_run(1,input,4,output,4,100)==0&&loads==2&&submits==3);
    assert(sdk_run(0,input,3,output,4,100)==0&&loads==2&&submits==3);
    if(!setjmp(ended))os_npu_client_task(NULL);
    /* One progress for each pass of the owner's loop; one notification for each request: the description, run, close, run, close and the retirement. */
    assert(waits==7&&progresses==9&&notifications==6&&loads==2&&submits==5&&reopens==1);
    assert(ss_npu_close()==1&&os_npu_complete());
    puts("PASS SDK READY-model reuse, a description served by the owner with the plans unreadable to the application, owner indefinite wait, health wake, request wake, close, a run after close that restarts with the graph kept, and retirement");
}
