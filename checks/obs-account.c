/* Synthetic ticks drive the production scheduler and IRQ accounting helpers.
 * The registry and its reference-counted retirement are the production code. */
#include "ss_account.h"
#include "core_load.h"
#include "sunstone_obs_owner.h"
#include "irq_table.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

void os_obs_directory_lock(void) {}
void os_obs_directory_unlock(void) {}
bool os_obs_app_lifetime_ended(void) { return false; }
const char *os_obs_app_name(void) { return "account-test"; }
static uint64_t t;
static unsigned cpu;
static struct ss_obs_reader collision_irq;
static unsigned collision_edges, in_counter_read;
uint64_t ss_account_test_ticks(void)
{
    /* Stop each outer writer just after it marks its line odd. A reader on
     * another CPU may attempt both snapshots without waiting for the writer. */
    if (collision_edges && !in_counter_read) {
        in_counter_read=1;
        struct ss_account_cpu sample;
        assert(ss_account_cpu(cpu,&sample)==-EAGAIN);
        _Alignas(max_align_t) char bytes[1024];
        struct ss_obs_buf b={.data=bytes,.capacity=sizeof(bytes)};
        assert(ss_obs_read(&collision_irq,&b)==-EAGAIN);
        in_counter_read=0;
        --collision_edges;
    }
    return t;
}
uint64_t ss_account_test_frequency(void) { return 24000000; }
unsigned ss_account_test_cpu(void) { return cpu; }
bool ss_kernel_account_metadata(unsigned slot, uint64_t incarnation, unsigned *priority,
                                uint64_t *affinity, unsigned *state)
{
    assert(slot == 4 && incarnation == 5);
    *priority=3; *affinity=3; *state=1;
    return true;
}
static struct ss_obs_reader task;
const struct a733_irq_route a733_irq_routes[]={{71,1,0xd8,NULL}};
const unsigned a733_irq_route_count=1;
struct ss_account_irq ss_account_spi[1];
int a733_irq_table_row(unsigned id, unsigned c) { return id==71 && c==1 ? 0 : -1; }

/* Retain the requested byte count next to each allocation. This measures the
 * native 64-bit registry layout independently of a host malloc implementation. */
void *__real_malloc(size_t);
void __real_free(void *);
union allocation { size_t bytes; max_align_t alignment; };
static size_t retained;
void *__wrap_malloc(size_t n)
{
    union allocation *p=__real_malloc(sizeof(*p)+n);
    if (!p) return NULL;
    p->bytes=n; retained+=n;
    return p+1;
}
void *__wrap_calloc(size_t a, size_t b)
{
    if (a && b>SIZE_MAX/a) return NULL;
    size_t n=a*b;
    void *p=__wrap_malloc(n);
    if (p) memset(p,0,n);
    return p;
}
void __wrap_free(void *data)
{
    if (!data) return;
    union allocation *p=(union allocation *)data-1;
    retained-=p->bytes;
    __real_free(p);
}
#ifdef SS_OBS_TEST_PORT_HEAP
#include "FreeRTOS.h"
#include "task.h"
_Alignas(16) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
/* This fixture drives all eight simulated owners from a single host thread. */
void vTaskSuspendAll(void) {}
BaseType_t xTaskResumeAll(void) { return pdFALSE; }
void vPortEnterCritical(void) {}
void vPortExitCritical(void) {}
void host_assert_failed(const char *file,unsigned line)
{ fprintf(stderr,"kernel assertion at %s:%u\n",file,line); abort(); }
static size_t used(void)
{
    assert(!retained); /* the OS-owned rows must allocate exclusively from heap_4 */
    return configTOTAL_HEAP_SIZE-xPortGetFreeHeapSize();
}
#else
static size_t used(void) { return retained; }
#endif
static struct ss_obs_reader find(const char *class_name,const char *path)
{
    struct ss_obs_cursor cur={0};
    char text[64];
    struct ss_obs_entry e={.path={.data=text,.capacity=sizeof(text)}};
    while (ss_obs_next(&cur,class_name,&e)==1) if (!path || !strcmp(path,text)) {
        struct ss_obs_reader r={0};
        assert(!ss_obs_open(e.id,&r));
        return r;
    }
    assert(0); return (struct ss_obs_reader){0};
}
static struct ss_obs_cell cell(struct ss_obs_reader *r,unsigned field)
{
    _Alignas(max_align_t) char bytes[1024];
    struct ss_obs_buf b={.data=bytes,.capacity=sizeof(bytes)};
    assert(!ss_obs_read(r,&b));
    const struct ss_obs_row *row=b.data;
    assert(row->frequency==24000000 && field<row->count);
    return ss_obs_cells(row)[field];
}
static uint64_t val(struct ss_obs_reader *r,unsigned field)
{
    struct ss_obs_cell value=cell(r,field);
    assert(value.present);
    return value.value;
}
void vApplicationIRQHandler(uint64_t id)
{
    /* Live reads below observe the stable open IRQ, between the two edges. */
    unsigned detect_exit=collision_edges;
    collision_edges=0;
    if (id==71) {
        t=144;
        struct ss_account_cpu sample;
        assert(!ss_account_cpu(1,&sample) && sample.irq_ticks==4);
#ifndef SUNSTONE_SYSINFO_NO_RT_TASK_TIME
        assert(val(&task,6)==40);
#endif
        ss_account_irq_dispatch(1,1);
        t=160;
    } else if (id==1) t=151;
    collision_edges=detect_exit;
}
int main(void)
{
#ifdef SS_ACCOUNT_TEST_ORIGINAL
    ss_account_benchmark_irq_mode(true);
#endif
#ifdef SS_OBS_TEST_PORT_HEAP
    void *first=pvPortMalloc(1); /* heap_4 initializes its free list on first use */
    assert(first); vPortFree(first);
#endif
    const size_t start=used();
    assert(!ss_account_start());
    printf("48 private IRQ, 1 routed IRQ and 28 RT rows occupy %zu bytes\n",used()-start);
    size_t rows=used();
    struct ss_account_task *a=ss_account_task_create("control");
    assert(a && (uintptr_t)a%64==0);
    printf("task with 7-byte name occupies %zu bytes\n",used()-rows);
    ss_account_task_bind(a,4,5,3,3);
    task=find("task",NULL);
    struct ss_obs_reader irq=find("irq","irq/1/71"), nested=find("irq","irq/1/1");
    t=100; cpu=1;
    ss_account_switch_in(cpu,a,false);
    t=130;
#ifdef SUNSTONE_SYSINFO_NO_RT_TASK_TIME
    assert(!cell(&task,6).present && !cell(&task,4).present);
#else
    assert(val(&task,6)==30 && val(&task,4)==30);
#endif
    t=140;
    collision_irq=find("irq","irq/1/71");
    collision_edges=2;
    ss_account_irq_dispatch(71,0);
    assert(!collision_edges);
    ss_obs_close(&collision_irq);
    ss_account_irq_dispatch(1023,0);
    assert(val(&irq,0)==1 && val(&irq,1)==20);
    assert(val(&nested,0)==1 && val(&nested,1)==0);
    t=180; ss_account_switch_out(cpu,a);
    t=190; cpu=0;
    collision_irq=find("irq","irq/0/0");
    collision_edges=1;
    ss_account_switch_in_masked(cpu,a,true);
    assert(!collision_edges);
    t=205;
    assert(val(&task,5)==15);
    const char *name=NULL; uint64_t ticks=0;
    assert(!ss_account_radio_task(&task,&name,&ticks) && !strcmp(name,"control") && ticks==15);
    struct ss_account_cpu sample;
    assert(!ss_account_cpu(0,&sample) && sample.idle_ticks==15 && sample.task_id);
#ifndef SUNSTONE_SYSINFO_NO_RT_TASK_TIME
    assert(val(&task,4)==75 && val(&task,6)==60);
#endif
    t=220; collision_edges=1;
    ss_account_switch_out_masked(cpu,a);
    assert(!collision_edges);
    ss_obs_close(&collision_irq);
    struct ss_obs_reader rt=find("rt","rt/1/control-task");
    assert(!cell(&rt,1).present);
    ss_account_rt_publish(1,SS_ACCOUNT_CONTROL_TASK,195,1,24,0,0);
    assert(val(&rt,2)==1000 && !cell(&rt,3).present);
    ss_account_rt_publish(1,SS_ACCOUNT_CONTROL_TASK,212,2,24,12,1);
    assert(val(&rt,0)==195 && val(&rt,3)==500 && val(&rt,4)==1);
    struct core_load_cursor timeline={0}, other={0};
    struct core_load_report load;
    t=240;
    core_load_take(&timeline,&load);
    assert(load.tasks==1 && load.task[0].first && load.task[0].us==1);
    ss_account_switch_in(0,a,false);
    t+=72;
    core_load_take(&timeline,&load);
    assert(load.tasks==1 && !load.task[0].first && load.task[0].us==3);
    core_load_take(&other,&load);
    assert(load.task[0].first && load.task[0].us==4);
    ss_account_switch_out(0,a);
    ss_account_task_retire(a);
    struct ss_obs_buf b={0};
    assert(ss_obs_read(&task,&b)==-ENOENT);
    ss_obs_close(&task);
    ss_obs_close(&irq); ss_obs_close(&nested); ss_obs_close(&rt);
    /* Prune retired task cursors. IRQ baselines belong to each timeline. */
    core_load_take(&timeline,&load);
    assert(!load.tasks);
    core_load_take(&other,&load);
    assert(!load.tasks);
    core_load_close(&timeline); core_load_close(&other);
    assert(used()==rows);
    puts("continuous runtime, nested IRQ exclusion, migration, retirement and RT publication passed");
}
