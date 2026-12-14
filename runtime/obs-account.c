/* IRQ entry and scheduler updates run on their owning CPU. The registry only
 * reads the counters, including the unfinished slice of a running task. */
#include "sunstone_stack_callbacks.h"
#include "ss_account.h"
#include "os_obs_memory.h"
#include "sunstone_obs_owner.h"
#include "irq_table.h"
#include <errno.h>
#include "ss_obs_path.h"
#include <string.h>

#define LOAD(p) atomic_load_explicit((p), memory_order_relaxed)
#define STORE(p,v) atomic_store_explicit((p),(v),memory_order_relaxed)
#define PUBLISH(p,v) atomic_store_explicit((p),(v),memory_order_release)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
struct core {
    _Alignas(64) _Atomic unsigned seq;
    unsigned next_seq;
    _Atomic uint64_t task, start, irq_base, irq_total, irq_start, idle_total;
    _Atomic bool in_irq, idle;
};
_Static_assert(sizeof(struct core) == 64, "CPU timing fits one cache line");
static struct core cores[SS_ACCOUNT_CPUS];
static _Atomic uint64_t first_tick;
uint64_t ss_account_first_tick(void) { return LOAD(&first_tick); }
struct task_cell { _Alignas(64) _Atomic uint64_t ticks; };
struct ss_account_task {
    struct task_cell cell[SS_ACCOUNT_CPUS];
    struct ss_obs_writer writer;
    void *allocation;
    unsigned slot, initial_priority;
    uint64_t initial_affinity;
    _Atomic bool rt_possible;
    ss_obs_id id;
    _Atomic uint64_t incarnation;
    char name[];
};
static struct ss_account_irq private_irq[SS_ACCOUNT_CPUS][32];
#ifdef SS_ACCOUNT_HOST
extern uint64_t ss_account_test_ticks(void), ss_account_test_frequency(void);
extern unsigned ss_account_test_cpu(void);
#define now ss_account_test_ticks
#define frequency() ss_account_test_frequency()
#define this_core ss_account_test_cpu
static unsigned long mask_irq(void) { return 0; }
static void restore_irq(unsigned long flags) { (void)flags; }
static void disable_irq(void) {}
#else
static uint64_t now(void) { uint64_t t; __asm__ volatile("isb\n mrs %0,cntvct_el0":"=r"(t)::"memory"); return t; }
static uint64_t frequency(void) { uint64_t f; __asm__ volatile("mrs %0,cntfrq_el0":"=r"(f)); return f; }
static unsigned this_core(void) { unsigned long c; __asm__ volatile("mrs %0,tpidr_el1":"=r"(c)); return c & 255u; }
static unsigned long mask_irq(void)
{
    unsigned long flags;
    __asm__ volatile("mrs %0,daif\n msr daifset,#2":"=r"(flags)::"memory");
    return flags;
}
static void restore_irq(unsigned long flags) { __asm__ volatile("msr daif,%0"::"r"(flags):"memory"); }
static void disable_irq(void) { __asm__ volatile("msr daifset,#2":::"memory"); }
#endif

static bool task_time(unsigned core)
{
#ifdef SUNSTONE_SYSINFO_NO_RT_TASK_TIME
    return core == 0;
#else
    (void)core;
    return true;
#endif
}
static inline void begin(struct core *c)
{
    STORE(&c->seq, ++c->next_seq);
    atomic_thread_fence(memory_order_release);
}
static inline void end(struct core *c)
{ atomic_store_explicit(&c->seq, ++c->next_seq, memory_order_release); }
static inline bool valid(struct core *c, unsigned seq)
{
    atomic_thread_fence(memory_order_acquire);
    return !(seq & 1u) && LOAD(&c->seq) == seq;
}
static inline uint64_t slice(struct core *c, uint64_t t)
{
    uint64_t until = LOAD(&c->in_irq) ? LOAD(&c->irq_start) : t;
    return until - LOAD(&c->start) - (LOAD(&c->irq_total) - LOAD(&c->irq_base));
}

/* The local writer owns this CPU's line. If a relaxed reader sees any changed
 * payload word, the word's release store synchronizes with its acquire fence
 * in valid(). The odd mark therefore precedes its final sequence check.
 * The even release publishes the complete update to the next reader. */
static inline unsigned publish_begin(struct core *c)
{
    unsigned sequence = c->next_seq;
    STORE(&c->seq,sequence+1u);
    return sequence+2u;
}
static inline void publish_end(struct core *c,unsigned completed)
{
    c->next_seq=completed;
    PUBLISH(&c->seq,completed);
}

void ss_account_switch_out_masked(unsigned cpu, struct ss_account_task *task)
{
    if (!task_time(cpu)) return;
    struct core *c = &cores[cpu];
    unsigned completed = publish_begin(c);
    if (LOAD(&c->task)) {
        uint64_t used = slice(c, now());
        PUBLISH(&task->cell[cpu].ticks, LOAD(&task->cell[cpu].ticks) + used);
        if (LOAD(&c->idle)) PUBLISH(&c->idle_total, LOAD(&c->idle_total) + used);
        PUBLISH(&c->task, 0);
    }
    publish_end(c, completed);
}

void ss_account_switch_in_masked(unsigned cpu, struct ss_account_task *task, bool idle)
{
    if (!task_time(cpu)) return;
    struct core *c = &cores[cpu];
    unsigned completed = publish_begin(c);
    uint64_t t = now();
    if (!cpu && !LOAD(&first_tick)) STORE(&first_tick,t);
    PUBLISH(&c->start, t);
    PUBLISH(&c->irq_base, LOAD(&c->irq_total));
    PUBLISH(&c->task, task->id);
    PUBLISH(&c->idle, idle);
    publish_end(c, completed);
}

void ss_account_switch_out(unsigned cpu, struct ss_account_task *task)
{
    if (!task_time(cpu)) return;
    unsigned long flags = mask_irq();
    ss_account_switch_out_masked(cpu,task);
    restore_irq(flags);
}

void ss_account_switch_in(unsigned cpu, struct ss_account_task *task, bool idle)
{
    if (!task_time(cpu)) return;
    unsigned long flags = mask_irq();
    ss_account_switch_in_masked(cpu,task,idle);
    restore_irq(flags);
}

extern void vApplicationIRQHandler(uint64_t);
static inline uint64_t irq_time(void)
{
#ifdef SS_ACCOUNT_HOST
    return now();
#else
    /* The Arm CNTVCT_EL0 register orders reads of this counter on the same
     * PE. Both edges run on this CPU. This statistical interval does not
     * wait for unrelated loads and stores or timestamp an MMIO completion. */
    uint64_t t;
    __asm__ volatile("mrs %0,cntvct_el0":"=r"(t)::"memory");
    return t;
#endif
}

static __attribute__((always_inline)) inline void account_interrupt(uint64_t intid,uint64_t nesting,bool original)
{
    unsigned cpu = this_core();
    if (intid >= 1020u) { vApplicationIRQHandler(intid); return; }
    struct core *c = &cores[cpu];
    struct ss_account_irq *row;
    if (intid < 32u) row = &private_irq[cpu][intid];
    else {
        int index = a733_irq_table_row((unsigned)intid, cpu);
        row = index >= 0 ? &ss_account_spi[index] : NULL;
    }
    if (!nesting) {
        if (original) {
            begin(c);
            STORE(&c->irq_start,now());
            STORE(&c->in_irq,true);
            if (row) STORE(&row->count,LOAD(&row->count)+1u);
            end(c);
        } else {
            unsigned completed=publish_begin(c);
            PUBLISH(&c->irq_start,irq_time());
            PUBLISH(&c->in_irq,true);
            if (row) PUBLISH(&row->count,LOAD(&row->count)+1u);
            publish_end(c,completed);
        }
    } else if (row) {
        if (original) STORE(&row->count,LOAD(&row->count)+1u);
        else PUBLISH(&row->count,LOAD(&row->count)+1u);
    }
    vApplicationIRQHandler(intid);
    disable_irq(); /* handler may have admitted nested interrupts */
    if (!nesting) {
        if (original) {
            begin(c);
            uint64_t used=now()-LOAD(&c->irq_start);
            STORE(&c->irq_total,LOAD(&c->irq_total)+used);
            if (row) STORE(&row->outer_ticks,LOAD(&row->outer_ticks)+used);
            STORE(&c->in_irq,false);
            end(c);
        } else {
            unsigned completed=publish_begin(c);
            uint64_t used=irq_time()-LOAD(&c->irq_start);
            PUBLISH(&c->irq_total,LOAD(&c->irq_total)+used);
            if (row) PUBLISH(&row->outer_ticks,LOAD(&row->outer_ticks)+used);
            PUBLISH(&c->in_irq,false);
            publish_end(c,completed);
        }
    }
}

#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
/* Both paths share the same ELF, handlers, rows and reader. Initialization
 * chooses once before scheduling. Production contains only the new path. */
static _Atomic bool original_irq_accounting;
void ss_account_benchmark_irq_mode(bool original)
{ atomic_store_explicit(&original_irq_accounting,original,memory_order_relaxed); }
static __attribute__((noinline)) void irq_original(uint64_t id,uint64_t nesting)
{ account_interrupt(id,nesting,true); }
static __attribute__((noinline)) void irq_published(uint64_t id,uint64_t nesting)
{ account_interrupt(id,nesting,false); }
#endif

#if defined(__aarch64__) && !defined(SS_ACCOUNT_HOST)
__attribute__((section(".text.wake")))
#endif
void ss_account_irq_dispatch(uint64_t intid, uint64_t nesting)
{
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
    if (LOAD(&original_irq_accounting)) irq_original(intid,nesting);
    else irq_published(intid,nesting);
#else
    account_interrupt(intid,nesting,false);
#endif
}
unsigned ss_account_core0_generation(void)
{
    return atomic_load_explicit(&cores[0].seq, memory_order_acquire);
}

int ss_account_cpu(unsigned cpu, struct ss_account_cpu *out)
{
    if (cpu >= COUNT(cores) || !out) return -EINVAL;
    struct core *c = &cores[cpu];
    unsigned seq = atomic_load_explicit(&c->seq, memory_order_acquire);
    uint64_t t = now(), task = LOAD(&c->task);
    *out = (struct ss_account_cpu){ .ticks = t, .task_id = task,
        .idle_ticks = LOAD(&c->idle_total) + (task && LOAD(&c->idle) ? slice(c,t) : 0),
        .irq_ticks = LOAD(&c->irq_total) + (LOAD(&c->in_irq) ? t - LOAD(&c->irq_start) : 0),
        .task_time = task_time(cpu), .frequency = frequency() };
    return valid(c, seq) ? 0 : -EAGAIN;
}

static int number(struct os_obs_output *out, unsigned i, uint64_t value)
{ return os_obs_set(out, i, (struct ss_obs_value){ .present = true, .as.u64 = value }); }
static const char *const states[] = {"ready","running","blocked","suspended","dead","transferring"};
#define COUNTER(n,u,m) {.name=n,.type=SS_OBS_U64,.unit=u,.kind=SS_OBS_COUNTER,.meaning=m}
#define CORE_TICKS(c) COUNTER("run_ticks_" #c, "ticks", "Task time on CPU " #c)
static const struct ss_obs_field task_fields[] = {
    {.name="name",.type=SS_OBS_STRING,.meaning="Task name"},
    {.name="priority",.type=SS_OBS_U64,.meaning="Effective scheduler priority"},
    {.name="affinity",.type=SS_OBS_U64,.meaning="Allowed CPU bit mask"},
    {"state",SS_OBS_ENUM,NULL,SS_OBS_GAUGE,"Owner execution state",0,states,COUNT(states)},
    COUNTER("run_ticks", "ticks", "Task time across all CPUs"),
    CORE_TICKS(0), CORE_TICKS(1), CORE_TICKS(2), CORE_TICKS(3),
    CORE_TICKS(4), CORE_TICKS(5), CORE_TICKS(6), CORE_TICKS(7),
    {.name="initial_priority",.type=SS_OBS_U64,.meaning="Priority at admission"},
    {.name="initial_affinity",.type=SS_OBS_U64,.meaning="Allowed CPU bit mask at admission"}
};
static int task_read(void *ctx, struct os_obs_output *out)
{
    struct ss_account_task *task = ctx;
    unsigned priority, state;
    uint64_t affinity, incarnation = atomic_load_explicit(&task->incarnation, memory_order_acquire);
    if (!incarnation) return -EAGAIN;
    if (!ss_kernel_account_metadata(task->slot, incarnation, &priority, &affinity, &state)) return -ENOENT;
    int rc = os_obs_set(out, 0, (struct ss_obs_value){.present=true,
        .as.string={task->name,strlen(task->name)}});
    if (rc || (rc = number(out,1,priority)) || (rc = number(out,2,affinity)) ||
        (rc = number(out,3,state)) || (rc = number(out,13,task->initial_priority)) ||
        (rc = number(out,14,task->initial_affinity))) return rc;
    uint64_t total = 0;
    for (unsigned cpu = 0; cpu < COUNT(cores); ++cpu) {
        if (!task_time(cpu)) continue;
        struct core *c = &cores[cpu];
        unsigned seq = atomic_load_explicit(&c->seq, memory_order_acquire);
        uint64_t used = LOAD(&task->cell[cpu].ticks);
        if (LOAD(&c->task) == task->id) used += slice(c,now());
        if (!valid(c,seq)) return -EAGAIN;
        if ((rc = number(out,5+cpu,used))) return rc;
        total += used;
    }
    out->row->ticks = now();
    out->row->frequency = frequency();
    /* A task that could run on an unmeasured core has an unknown lifetime total. */
    return task_time(1) || !LOAD(&task->rt_possible) ? number(out,4,total) : 0;
}
/* The lower-rate radio report samples core 0 alone. Its open handle pins the
 * task name and cells even if the scheduler retires it during the scan. */
int ss_account_radio_task(struct ss_obs_reader *reader, const char **name, uint64_t *ticks)
{
    struct ss_account_task *task = os_obs_reader_context(reader,task_read);
    if (!task || !atomic_load_explicit(&task->incarnation,memory_order_acquire)) return -ENOENT;
    struct core *c = &cores[0];
    unsigned seq = atomic_load_explicit(&c->seq,memory_order_acquire);
    *ticks = LOAD(&task->cell[0].ticks);
    if (LOAD(&c->task) == task->id) *ticks += slice(c,now());
    *name = task->name;
    return valid(c,seq) ? 0 : -EAGAIN;
}
static void task_release(void *ctx) { os_obs_free(((struct ss_account_task *)ctx)->allocation); }
struct ss_account_task *ss_account_task_create(const char *name)
{
    os_obs_drain_retired();
    size_t length = strlen(name);
    void *allocation = os_obs_calloc(1, sizeof(struct ss_account_task) + 63 + length + 1);
    if (!allocation) return NULL;
    struct ss_account_task *task = (void *)(((uintptr_t)allocation + 63) & ~(uintptr_t)63);
    task->allocation = allocation;
    memcpy(task->name,name,length+1);
    struct ss_obs_field fields[COUNT(task_fields)];
    memcpy(fields,task_fields,sizeof(fields));
    fields[0].max_bytes = length ? length : 1;
    struct ss_obs_def def = {.path="task/", .schema={fields,COUNT(fields)}, .read=SS_STACK_BIND(ss_obs_def.read, task_read),
                             .ctx=task, .release=SS_STACK_BIND(ss_obs_def.release, task_release)};
    if (os_obs_register(&def,&task->writer)) { os_obs_free(allocation); return NULL; }
    return task;
}
void ss_account_task_affinity(struct ss_account_task *task, uint64_t affinity)
{
    if (affinity & ~UINT64_C(1)) STORE(&task->rt_possible,true);
}
void ss_account_task_bind(struct ss_account_task *task, unsigned slot, uint64_t incarnation,
                          unsigned priority, uint64_t affinity)
{
    task->initial_priority = priority;
    task->initial_affinity = affinity;
    ss_account_task_affinity(task,affinity);
    task->id = task->writer.id;
    task->slot = slot;
    atomic_store_explicit(&task->incarnation, incarnation, memory_order_release);
}
void ss_account_task_retire(struct ss_account_task *task)
{
    /* Idle can destroy a TCB. Revoke its observation without acquiring a task
     * mutex or freeing memory here. A registry caller reclaims it after pins close. */
    os_obs_defer_retire(&task->writer);
}

struct irq_binding { struct ss_account_irq *row; unsigned cpu; struct ss_obs_writer writer; };
static const struct ss_obs_field irq_fields[] = {
    COUNTER("count","interrupts","Acknowledged interrupts including nested delivery"),
    COUNTER("outer_ticks","ticks","Completed outer interrupts including nested service")
};
static int irq_read(void *ctx, struct os_obs_output *out)
{
    struct irq_binding *binding = ctx;
    struct core *c = &cores[binding->cpu];
    unsigned seq = atomic_load_explicit(&c->seq, memory_order_acquire);
    uint64_t count = LOAD(&binding->row->count), used = LOAD(&binding->row->outer_ticks);
    out->row->ticks = now();
    if (!valid(c,seq)) return -EAGAIN;
    out->row->frequency = frequency();
    int rc = number(out,0,count);
    return rc ? rc : number(out,1,used);
}
int ss_account_radio_irq(struct ss_obs_reader *reader, uint64_t *count, uint64_t *ticks)
{
    struct irq_binding *binding = os_obs_reader_context(reader,irq_read);
    if (!binding || binding->cpu) return -ENOENT;
    unsigned seq = atomic_load_explicit(&cores[0].seq,memory_order_acquire);
    *count = LOAD(&binding->row->count);
    *ticks = LOAD(&binding->row->outer_ticks);
    return valid(&cores[0],seq) ? 0 : -EAGAIN;
}
static int register_irq(unsigned cpu, unsigned intid, struct ss_account_irq *row)
{
    struct irq_binding *binding = os_obs_alloc(sizeof(*binding));
    if (!binding) return -ENOMEM;
    *binding = (struct irq_binding){.row=row,.cpu=cpu};
    char path[sizeof("irq/4294967295/4294967295")]="irq/";
    char *part=os_obs_append_u64(path+sizeof("irq/")-1,cpu);
    *part++='/';
    os_obs_append_u64(part,intid);
    struct ss_obs_def def = {.path=path,.schema={irq_fields,COUNT(irq_fields)},.read=SS_STACK_BIND(ss_obs_def.read, irq_read),
                             .ctx=binding,.release=SS_STACK_BIND(ss_obs_def.release, os_obs_free)};
    int rc = os_obs_register(&def,&binding->writer);
    if (rc) os_obs_free(binding);
    return rc;
}
/* One producer writes each measured path. The control ISR and its awakened
 * task have different rows. A stopped measurement keeps its last sample. */
struct rt_binding {
    _Alignas(64) _Atomic unsigned seq;
    _Atomic uint64_t epoch, ticks, count, worst, jitter, missed;
    struct ss_obs_writer writer;
    enum ss_account_rt_path path;
};
static struct rt_binding rt[SS_ACCOUNT_CPUS][SS_ACCOUNT_WAKE_BUSY + 1];
void ss_account_rt_publish(unsigned cpu, enum ss_account_rt_path path, uint64_t ticks,
                           uint64_t count, uint64_t worst, uint64_t jitter, uint64_t missed)
{
    struct rt_binding *r = &rt[cpu][path];
    unsigned seq = LOAD(&r->seq);
    STORE(&r->seq,seq+1);
    atomic_thread_fence(memory_order_release);
    if (count == 1) STORE(&r->epoch,ticks);
    STORE(&r->ticks,ticks);
    STORE(&r->count,count);
    STORE(&r->worst,worst);
    STORE(&r->jitter,jitter);
    STORE(&r->missed,missed);
    atomic_store_explicit(&r->seq,seq+2,memory_order_release);
}
static const struct ss_obs_field rt_fields[] = {
    {.name="epoch",.type=SS_OBS_U64,.unit="ticks",.meaning="First sample of this measurement"},
    COUNTER("samples","samples","Measured releases in this epoch"),
    {.name="worst_wake_ns",.type=SS_OBS_U64,.unit="ns",.kind=SS_OBS_MAXIMUM,.meaning="Worst release to entry time"},
    {.name="worst_jitter_ns",.type=SS_OBS_U64,.unit="ns",.kind=SS_OBS_MAXIMUM,.meaning="Worst absolute deviation from the expected period"},
    COUNTER("deadline_misses","deadlines","Declared releases skipped by the measurement timer")
};
static uint64_t nanoseconds(uint64_t ticks, uint64_t hz)
{ return (ticks / hz) * UINT64_C(1000000000) + (ticks % hz) * UINT64_C(1000000000) / hz; }
static int rt_read(void *ctx, struct os_obs_output *out)
{
    struct rt_binding *r = ctx;
    unsigned seq = atomic_load_explicit(&r->seq,memory_order_acquire);
    uint64_t epoch = LOAD(&r->epoch), count = LOAD(&r->count), ticks = LOAD(&r->ticks);
    uint64_t worst = LOAD(&r->worst), jitter = LOAD(&r->jitter), missed = LOAD(&r->missed);
    atomic_thread_fence(memory_order_acquire);
    if ((seq & 1u) || LOAD(&r->seq) != seq) return -EAGAIN;
    out->row->ticks = ticks;
    uint64_t hz = out->row->frequency = frequency();
    if (!count || !hz) return 0;
    int rc;
    if ((rc=number(out,0,epoch)) || (rc=number(out,1,count)) || (rc=number(out,2,nanoseconds(worst,hz)))) return rc;
    if (r->path > SS_ACCOUNT_CONTROL_TASK) return 0;
    if (count > 1 && (rc=number(out,3,nanoseconds(jitter,hz)))) return rc;
    return number(out,4,missed);
}
static int register_rt(void)
{
    static const char names[][sizeof("control-task")] = {"control-isr","control-task","wake-idle","wake-busy"};
    for (unsigned cpu=1; cpu<SS_ACCOUNT_CPUS; ++cpu) for (unsigned i=0; i<COUNT(names); ++i) {
        struct rt_binding *r = &rt[cpu][i];
        r->path = i;
        char path[sizeof("rt/4294967295/")-1+sizeof(names[i])]="rt/";
        char *part=os_obs_append_u64(path+sizeof("rt/")-1,cpu);
        *part++='/';
        memcpy(part,names[i],sizeof(names[i]));
        struct ss_obs_def def = {.path=path,.schema={rt_fields,COUNT(rt_fields)},.read=SS_STACK_BIND(ss_obs_def.read, rt_read),.ctx=r};
        int rc = os_obs_register(&def,&r->writer);
        if (rc) return rc;
    }
    return 0;
}
int ss_account_start(void)
{
    /* Enumerate implemented private interrupt handlers and the image's routed
     * device interrupts. The port owns SGIs 0-3 and timer PPIs 27 and 30. */
    static const unsigned private_ids[] = {0,1,2,3,27,30};
    for (unsigned cpu = 0; cpu < COUNT(cores); ++cpu)
        for (unsigned i = 0; i < COUNT(private_ids); ++i) {
            unsigned id = private_ids[i];
            int rc = register_irq(cpu,id,&private_irq[cpu][id]);
            if (rc) return rc;
        }
    for (unsigned i = 0; i < a733_irq_route_count; ++i) {
        int rc = register_irq(a733_irq_routes[i].core,a733_irq_routes[i].intid,&ss_account_spi[i]);
        if (rc) return rc;
    }
    return register_rt();
}
