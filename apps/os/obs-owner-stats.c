/* Advisory counters are sampled independently by the existing storage and DMA owners.
 * The SD loader publishes only after its close proof. Both snapshots perform no I/O. */
#include "sunstone_obs_owner.h"
#include "sunstone_storage.h"
#include "sunstone_dma.h"
#include "sunstone_app.h"
#include "a733_counter_time.h"

extern int ss_storage_owner_stats(struct ss_storage_owner_stats *) __attribute__((weak));
/* The sectors the card confirmed written since boot, counted by the SD owner's provider (apps/os/large_sd.c,
 * platform/qemu-os/sd_hw.c); kept out of ss_storage_owner_stats, whose layout is part of apps/large-region-test's result. */
extern uint64_t os_sd_write_sectors __attribute__((weak));
extern int os_dma_stats_snapshot(struct ss_dma_owner_stats *) __attribute__((weak));

#define FIELD(n,t,u,k,m) {.name=n,.type=t,.unit=u,.kind=k,.meaning=m}
#define COUNTER(n,u,m) FIELD(n,SS_OBS_U64,u,SS_OBS_COUNTER,m)
#define GAUGE(n,m) FIELD(n,SS_OBS_U64,"",SS_OBS_GAUGE,m)
#define FLAG(n,m) FIELD(n,SS_OBS_BOOL,"",SS_OBS_GAUGE,m)
static const struct ss_obs_field sd_fields[]={
    COUNTER("elapsed_us","us","Wall time since the owner opened the card"),
    COUNTER("asleep_us","us","Time waiting for work or completion"),
    COUNTER("wakes","wakes","Owner and hardware wait wakeups"),
    GAUGE("irq_cores","Mask of cores that handled the card interrupt"),
    GAUGE("owner_cores","Mask of cores that ran the card owner"),
    GAUGE("caller_cores","Mask of cores that posted requests"),
    COUNTER("irqs","interrupts","Total card interrupts across all cores"),
    COUNTER("stray","interrupts","Interrupts with no ready owner"),
    COUNTER("rechecks","waits","Interrupt waits that ended on the recheck timer"),
    COUNTER("written_sectors","sectors","Sectors written to the card since boot")
};
static const struct ss_obs_field dma_fields[]={
    COUNTER("waits","waits","Worker waits"),
    COUNTER("wakes","wakes","Worker wakeups"),
    COUNTER("idle_us","us","Time waiting for new work"),
    COUNTER("idle_notifications","wakes","Idle waits ended by notification"),
    COUNTER("idle_timeouts","wakes","Idle waits ended by timeout"),
    COUNTER("deadline_expiries","deadlines","Worker deadlines reached"),
    COUNTER("irqs","interrupts","DMA interrupt deliveries"),
    FLAG("waiting","Worker intends to wait indefinitely"),
    FLAG("retired","The RAM-copy owner completed retirement")
};

static int values(struct os_obs_output *out, const uint64_t *v, size_t n)
{
    for(size_t i=0;i<n;++i){
        int r=os_obs_set(out,i,(struct ss_obs_value){.present=true,.as.u64=v[i]});
        if(r)return r;
    }
    return 0;
}
static void timestamp(struct os_obs_output *out)
{
    out->row->frequency=a733_counter_time_frequency();
    out->row->ticks=ss_counter_ticks();
}
static int sd_stats(void *unused, struct os_obs_output *out)
{
    (void)unused;
    struct ss_storage_owner_stats s;
    timestamp(out);
    if(!ss_storage_owner_stats(&s))return 0;
    uint64_t irqs=0;
    for(size_t i=0;i<sizeof s.irq_entries/sizeof *s.irq_entries;++i)irqs+=s.irq_entries[i];
    uint64_t v[]={s.elapsed_us,s.asleep_us,s.wakes,s.irq_cores,s.owner_cores,s.caller_cores,irqs,s.irq_stray,s.irq_recheck,
                  &os_sd_write_sectors?__atomic_load_n(&os_sd_write_sectors,__ATOMIC_RELAXED):0};
    return values(out,v,sizeof v/sizeof *v);
}
static int dma_stats(void *unused, struct os_obs_output *out)
{
    (void)unused;
    struct ss_dma_owner_stats s;
    timestamp(out);
    if(!os_dma_stats_snapshot(&s))return 0;
    uint64_t v[]={s.waits,s.wakes,s.idle_us,s.idle_notifications,s.idle_timeouts,s.deadline_expiries,s.irqs};
    size_t n=sizeof v/sizeof *v;
    int r=values(out,v,n);
    if(!r)r=os_obs_set(out,n,(struct ss_obs_value){.present=true,.as.boolean=s.waiting!=0});
    if(!r)r=os_obs_set(out,n+1,(struct ss_obs_value){.present=true,.as.boolean=s.retired!=0});
    return r;
}
int os_obs_owner_stats_start(void)
{
    static struct ss_obs_writer sd,dma;
    const struct ss_obs_def s={"diag/sd0",{sd_fields,sizeof sd_fields/sizeof *sd_fields},sd_stats,NULL,NULL};
    const struct ss_obs_def d={"diag/dma0",{dma_fields,sizeof dma_fields/sizeof *dma_fields},dma_stats,NULL,NULL};
    return (!ss_storage_owner_stats || !os_obs_register(&s,&sd)) &&
           (!os_dma_stats_snapshot || !os_obs_register(&d,&dma));
}
