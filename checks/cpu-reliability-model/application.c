/* Model-only OS API fixtures. This executable is never a board image. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include <string.h>
static const struct ss_grant grant={.main_core=6,.worker_cores=0xbf,.finish_by_us=10000000};
static StaticTask_t main_state;
static StackType_t main_stack[2048];
void cpu_reliability_init(void);
void cpu_reliability_main(const struct ss_grant *);
const struct ss_grant *ss_grant(void){return &grant;}
int ss_live(void){return 1;}
void ss_progress(void){}
int ss_throttled(void){return 0;}
int ss_clock_ready(void){return 1;}
void ss_activity_begin(void){}
void ss_activity_end(int success){configASSERT(success);}
int ss_clock_info(char *line,size_t bytes)
{
    const char text[]="CLOCK cpu_l_mhz=1794 cpu_b_mhz=2002 cpu_l_mv=1000 cpu_b_mv=1050 transitions=3";
    configASSERT(bytes>=sizeof(text));memcpy(line,text,sizeof(text));return sizeof(text)-1;
}
_Noreturn void ss_fail(uint32_t detail){platform_exit(detail);for(;;);}
_Noreturn void ss_finish(const void *result,size_t bytes){(void)result;(void)bytes;platform_exit(0);for(;;);}
/* The main task's placement that the init hook asks for (ss_main_task): this model creates the task itself, on core 6 with the
 * stack above, and checks that the hook asks for the same. */
static unsigned requested_priority;
static uint32_t requested_stack,requested_affinity;
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity)
{requested_priority=priority;requested_stack=stack_bytes;requested_affinity=affinity;return 0;}
/* The kit's task creation (include/sunstone_app.h) on this model image, which has no application address space. */
void *ss_task_create_static_affinity_set(void (*entry)(void *),const char *name,uint32_t stack_words,void *arg,
    unsigned long priority,void *stack,void *tcb,unsigned long affinity)
{
    return xTaskCreateStaticAffinitySet(entry,name,stack_words,arg,(UBaseType_t)priority,(StackType_t *)stack,
        (StaticTask_t *)tcb,(UBaseType_t)affinity);
}
static void main_entry(void *unused){(void)unused;cpu_reliability_main(&grant);}
void a733_smp_diagnostic_start(void)
{
    configASSERT(xTaskCreateStaticAffinitySet(main_entry,"cpu-rel-main",2048,NULL,2,
        main_stack,&main_state,1UL<<6));
    cpu_reliability_init();
    configASSERT(requested_priority==2&&requested_stack==sizeof(main_stack)&&requested_affinity==(1u<<6));
    vTaskStartScheduler();platform_exit(99);
}
void vApplicationStackOverflowHook(TaskHandle_t task,char *name)
{(void)task;platform_panic(name,2);}
