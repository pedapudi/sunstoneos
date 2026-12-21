/* Model owner transitions on a clock the test advances, read through the SDK. */
#include "sunstone_accel_obs.h"
#include "sunstone_obs.h"
#include "sunstone_storage.h"
#include "sunstone_dma.h"
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

static uint64_t now;
uint64_t ss_counter_ticks(void) { return now; }
uint64_t a733_counter_model_frequency(void) { return 24000000; }
void os_obs_directory_lock(void) {}
void os_obs_directory_unlock(void) {}
bool os_obs_app_lifetime_ended(void) { return false; }
const char *os_obs_app_name(void) { return "observer"; }

static int available;
int ss_storage_owner_stats(struct ss_storage_owner_stats *s)
{
    if(!available)return 0;
    *s=(struct ss_storage_owner_stats){.elapsed_us=51,.irq_entries={[3]=12,[4]=19}};
    return 1;
}
uint64_t os_sd_write_sectors=1531;
int os_dma_stats_snapshot(struct ss_dma_owner_stats *s)
{
    if(!available)return 0;
    *s=(struct ss_dma_owner_stats){.waits=17,.waiting=1};
    return 1;
}
static struct ss_obs_cell cell(const char *path, const char *name)
{
    char buf[64];
    struct ss_obs_entry e={.path={.data=buf,.capacity=sizeof buf}};
    struct ss_obs_cursor c={0};
    while(ss_obs_next(&c,NULL,&e)==1){
        if(strcmp(buf,path))continue;
        struct ss_obs_reader reader={0};
        assert(!ss_obs_open(e.id,&reader));
        struct ss_obs_buf schema={0},row={0};
        assert(ss_obs_schema(&reader,&schema)==-ENOSPC && ss_obs_read(&reader,&row)==-ENOSPC);
        schema.data=malloc(schema.capacity=schema.needed);
        row.data=malloc(row.capacity=row.needed);
        assert(!ss_obs_schema(&reader,&schema) && !ss_obs_read(&reader,&row));
        const struct ss_obs_row *sample=row.data;
        const struct ss_obs_field_info *fields=ss_obs_fields(schema.data);
        assert(sample->ticks==now && sample->frequency==24000000);
        size_t i=0;
        while(i<sample->count && strcmp(name,ss_obs_text(schema.data,fields[i].name)))++i;
        assert(i<sample->count);
        struct ss_obs_cell result=ss_obs_cells(sample)[i];
        ss_obs_close(&reader); free(row.data); free(schema.data);
        return result;
    }
    abort();
}
static void equals(const char *path,const char *name,uint64_t value)
{
    struct ss_obs_cell c=cell(path,name);
    assert(c.present && c.value==value);
}
int main(void)
{
    const char *gpu="accel/gpu0",*dec="accel/video-decode0",*dma="accel/dma0";
    struct os_accel_queue_stats primary={0}, peer={0};
    assert(os_obs_accels_start());
    equals(gpu,"admitted",0); assert(!cell(gpu,"occupancy_ticks").present);
    os_accel_event(OS_ACCEL_COMPUTE,OS_ACCEL_ADMIT,0);
    os_accel_compute_event(&primary,OS_ACCEL_FENCE_BASE,16);
    now=10; os_accel_compute_event(&primary,OS_ACCEL_FENCE_SUBMIT,17);
    now=20; os_accel_event(OS_ACCEL_RENDER,OS_ACCEL_SUBMIT,0);
    now=30; os_accel_compute_event(&primary,OS_ACCEL_FENCE_SUBMIT,18);
    now=40; os_accel_compute_event(&primary,OS_ACCEL_FENCE_DONE,18);
    now=50; equals(gpu,"active",1); equals(gpu,"occupancy_ticks",40);
    os_accel_event(OS_ACCEL_RENDER,OS_ACCEL_COMPLETE,0);
    now=100; equals(gpu,"occupancy_ticks",40); equals(gpu,"completions",3);
    os_accel_compute_event(&primary,OS_ACCEL_FENCE_DONE,19);
    os_accel_compute_event(&primary,OS_ACCEL_FENCE_SUBMIT,19);
    equals(gpu,"active",0); equals(gpu,"submissions",4); equals(gpu,"completions",4);
    /* Two contexts submit serial 20. Resetting one leaves the other in flight. */
    os_accel_compute_event(&peer,OS_ACCEL_FENCE_BASE,19);
    os_accel_compute_event(&peer,OS_ACCEL_FENCE_SUBMIT,20);
    os_accel_compute_event(&primary,OS_ACCEL_FENCE_SUBMIT,20);
    equals(gpu,"active",2);
    os_accel_compute_event(&primary,OS_ACCEL_ABORT,0);
    os_accel_compute_event(&primary,OS_ACCEL_ABORT,0);
    equals(gpu,"faults",1); equals(gpu,"active",1);
    os_accel_compute_event(&peer,OS_ACCEL_FENCE_DONE,20);
    equals(gpu,"completions",5); equals(gpu,"active",0);
    /* The IRQ sees the first two jobs of a three-job batch before the caller
     * returns from the doorbell. The final fence settles the remaining job. */
    os_accel_compute_event(&peer,OS_ACCEL_FENCE_DONE,22);
    os_accel_compute_event(&peer,OS_ACCEL_FENCE_SUBMIT,23);
    equals(gpu,"submissions",9); equals(gpu,"completions",7); equals(gpu,"active",1);
    os_accel_compute_event(&peer,OS_ACCEL_FENCE_DONE,23);
    equals(gpu,"completions",8); equals(gpu,"active",0);
    os_accel_event(OS_ACCEL_DECODER,OS_ACCEL_ADMIT,0);
    os_accel_event(OS_ACCEL_DECODER,OS_ACCEL_SUBMIT,0);
    now=114; os_accel_event(OS_ACCEL_DECODER,OS_ACCEL_SIGNAL,0);
    now=140; equals(dec,"busy_ticks",14); equals(dec,"completions",0);
    os_accel_event(OS_ACCEL_DECODER,OS_ACCEL_COMPLETE,0);
    equals(dec,"busy_ticks",14); equals(dec,"completions",1);
    os_accel_event(OS_ACCEL_DECODER,OS_ACCEL_SUBMIT,0);
    os_accel_event(OS_ACCEL_DECODER,OS_ACCEL_FAULT,0);
    assert(!cell(dec,"busy_ticks").present);
    os_accel_event(OS_ACCEL_DMA,OS_ACCEL_ADMIT,0);
    os_accel_event(OS_ACCEL_DMA,OS_ACCEL_SUBMIT,0);
    os_accel_event(OS_ACCEL_DMA,OS_ACCEL_SUBMIT,0);
    now=150; os_accel_event(OS_ACCEL_DMA,OS_ACCEL_CANCEL,0);
    now=160; os_accel_event(OS_ACCEL_DMA,OS_ACCEL_COMPLETE,0);
    now=210; equals(dma,"occupancy_ticks",20); equals(dma,"canceled",1);
    assert(!cell("diag/sd0","irqs").present && !cell("diag/dma0","waits").present);
    available=1; equals("diag/sd0","irqs",31); equals("diag/sd0","written_sectors",1531); equals("diag/dma0","waits",17);
    return 0;
}
