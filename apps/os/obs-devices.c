/* Hardware owners publish completed observations. Shell, application and Python
 * reads never start a bus transaction or enter the allocator critical section. */
#include "sunstone_stack_callbacks.h"
#include "os_obs_devices.h"
#include "sunstone_obs_owner.h"
#include "a733_counter_time.h"
#include "a733_pmic.h"
#include "sunstone_usb_serial.h"
#include "a733_thermal.h"
#include "a733_cpu_clock.h"
#include "app_large.h"
#include "runtime.h"
#include "sunstone_app.h"
#include "ss_account.h"
#include "umem.h"
#include "os.h"
#include "a733_rt_partition.h"
#include "application.h"
#include <string.h>
#include "FreeRTOS.h"
#include <errno.h>
#include <inttypes.h>
#include "ss_obs_path.h"
#include "os_obs_memory.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define U(name,unit,desc) {name, SS_OBS_U64, unit, SS_OBS_GAUGE, desc}
#define B(name,desc) {name, SS_OBS_BOOL, NULL, SS_OBS_GAUGE, desc}
#define E(name,labels,desc) {name, SS_OBS_ENUM, NULL, SS_OBS_GAUGE, desc, 0, labels, COUNT(labels)}
#define VALUE(n) ((struct ss_obs_value){.present=true, .as.u64=(n)})
#define BOOL(v) ((struct ss_obs_value){.present=true, .as.boolean=(v)})
#define MAYBE(n,v) ((struct ss_obs_value){.present=!!(n), .as.u64=(v)})

static int create(const char *path, const struct ss_obs_field *fields, size_t count,
                  struct ss_obs_writer *writer)
{
    struct ss_obs_def def = {.path=path, .schema={fields, count}};
    return os_obs_register(&def, writer) == 0;
}

static void publish(struct ss_obs_writer *writer, const struct ss_obs_value *values, size_t count)
{
    if (writer->object) {
        struct ss_obs_sample sample = {.ticks=ss_counter_ticks(), .frequency=a733_counter_time_frequency(),
                                       .values=values, .count=count};
        ss_obs_publish(writer, &sample);
    }
}

static const char *const policies[] = {"normal","throttle","critical"};
static const char *const sensor_names[A733_THERMAL_SENSORS] = {
    "thermal/cpub","thermal/ddr","thermal/npu","thermal/cpul","thermal/gpu"
};
static struct ss_obs_writer sensors[COUNT(sensor_names)];
static const struct ss_obs_field sensor_fields[] = {
    {"temperature", SS_OBS_I64, "m°C", SS_OBS_GAUGE, "Last calibrated reading"},
    E("policy", policies, "Policy level across the five channels"),
    U("sample_us","us","Time of last valid reading"),
    U("fresh_until_us","us","Inclusive freshness deadline for this channel"),
    B("stale","Reading expired at the policy update")
};

void os_obs_thermal(const struct a733_thermal_policy *p, unsigned level)
{
    for (unsigned i=0; i<COUNT(sensors); ++i) {
        unsigned seen = p->seen & (1u << i);
        struct ss_obs_value values[] = {
            {.present=!!seen, .as.i64=p->millicelsius[i]}, VALUE(level),
            MAYBE(seen,p->seen_us[i]), MAYBE(seen,p->seen_us[i]+A733_THERMAL_STALE_US),
            BOOL(p->stale & (1u << i))
        };
        publish(&sensors[i], values, COUNT(values));
    }
}

static const char *const clock_names[A733_CPU_DOMAINS] = {
    [A733_CPU_LITTLE]="clock/cpu-l", [A733_CPU_BIG]="clock/cpu-b", [A733_CPU_DSU]="clock/dsu"
};
static const struct ss_obs_field clock_fields[] = {
    U("rate","Hz","Last decoded domain rate"), U("source",NULL,"Owner clock source selection"),
    B("enabled","Clock enable readback")
};
static struct ss_obs_writer clocks[COUNT(clock_names)];
int os_obs_clock_register(struct ss_obs_writer *w,const char *path)
{
    return create(path,clock_fields,COUNT(clock_fields),w);
}
void os_obs_clock_readback(struct ss_obs_writer *w,uint64_t hz,unsigned source,int enabled)
{
    struct ss_obs_value values[] = {MAYBE(hz,hz),VALUE(source),{.present=enabled>=0,.as.boolean=enabled>0}};
    publish(w,values,COUNT(values));
}
void os_obs_clock(unsigned domain, uint64_t hz, unsigned source)
{
    os_obs_clock_readback(&clocks[domain],hz,source,hz?1:-1);
}

/* The outputs for which the PMIC has a readback profile. */
static const char *const rail_names[A733_RAIL_COUNT] = {
#define R(name,lower) [A733_RAIL_##name]="rail/" #lower
    R(DCDC1,dcdc1),R(DCDC2,dcdc2),R(DCDC3,dcdc3),R(DCDC4,dcdc4),R(DCDC5,dcdc5),
    R(DCDC8,dcdc8),R(DCDC9,dcdc9),R(BLDO1,bldo1),R(BLDO2,bldo2),R(BLDO5,bldo5),
    R(CLDO1,cldo1),R(CLDO2,cldo2),R(CLDO3,cldo3),R(CLDO5,cldo5),R(DC1SW2,dc1sw2),
    R(ELDO6,eldo6)
#undef R
};
static const struct ss_obs_field rail_fields[] = {
    B("enabled","Output enable register"), U("setpoint","µV","Programmed selector readback")
};
static struct ss_obs_writer rails[COUNT(rail_names)];
void os_obs_pmic(const struct a733_pmic_snapshot *s)
{
    struct ss_obs_value values[] = {BOOL(s->enabled),MAYBE(s->decoded,s->programmed_uv)};
    publish(&rails[s->rail],values,COUNT(values));
}

static const struct ss_obs_field ledger_fields[] = {
    U("usable_bytes","B","Usable memory in the unified ledger"),
    U("free_bytes","B","Bytes available for allocation"),
    U("metadata_bytes","B","Bytes taken by the ledger for bookkeeping")
};
static struct ss_obs_writer ledger;
static struct ledger_sample {
    _Alignas(64) _Atomic uint64_t sequence;
    _Atomic uint64_t ticks, usable, available, metadata;
} ledger_sample;

/* The allocator serializes writers. Only the scalar copy runs while the
 * writer holds its lock. Readers format their own typed rows. */
void os_obs_ledger(const struct umem *u)
{
    uint64_t ticks = ss_counter_ticks();
    uint64_t seq = atomic_load_explicit(&ledger_sample.sequence, memory_order_relaxed);
    atomic_store_explicit(&ledger_sample.sequence, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&ledger_sample.ticks, ticks, memory_order_relaxed);
    atomic_store_explicit(&ledger_sample.usable, u->usable_bytes, memory_order_relaxed);
    atomic_store_explicit(&ledger_sample.available, u->free_bytes, memory_order_relaxed);
    atomic_store_explicit(&ledger_sample.metadata, u->meta_bytes, memory_order_relaxed);
    atomic_store_explicit(&ledger_sample.sequence, seq + 2, memory_order_release);
}

static int read_ledger(void *ctx, struct os_obs_output *out)
{
    const struct ledger_sample *sample = ctx;
    uint64_t seq = atomic_load_explicit(&sample->sequence, memory_order_acquire);
    if (seq & 1) return -EAGAIN;
    uint64_t ticks = atomic_load_explicit(&sample->ticks, memory_order_relaxed);
    uint64_t usable = atomic_load_explicit(&sample->usable, memory_order_relaxed);
    uint64_t available = atomic_load_explicit(&sample->available, memory_order_relaxed);
    uint64_t metadata = atomic_load_explicit(&sample->metadata, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (seq != atomic_load_explicit(&sample->sequence, memory_order_relaxed)) return -EAGAIN;
    if (!usable) return 0; /* Admission has not supplied any usable range. */
    out->row->ticks = ticks;
    out->row->frequency = a733_counter_time_frequency();
    const uint64_t bytes[] = {usable, available, metadata};
    for (size_t i = 0; i < COUNT(bytes); ++i) {
        int r = os_obs_set(out, i, VALUE(bytes[i]));
        if (r) return r;
    }
    return 0;
}

static const struct ss_obs_field heap_fields[] = {
    {"peak_bytes",SS_OBS_U64,"B",SS_OBS_MAXIMUM,"High-water mark of the C allocator break"}
};
static struct ss_obs_writer heap;
static int read_heap(void *ctx,struct os_obs_output *out)
{
    (void)ctx;
    out->row->ticks=ss_counter_ticks();
    out->row->frequency=a733_counter_time_frequency();
    return os_obs_set(out,0,VALUE(runtime_heap_peak()));
}

static const char *const region_states[] = {"pending","loading","ready","failed"};
static const struct ss_obs_field region_fields[] = {
    U("capacity_bytes","B","Reserved extent including alignment"), E("state",region_states,"Loader state"),
    U("error",NULL,"Loader error on failure")
};
static struct ss_obs_writer *regions;
void os_obs_large(unsigned index)
{
    if (!regions || index>=os_large_count()) return;
    const struct large_slot *s=os_large_slot_mutable(index);
    struct ss_obs_value values[] = {VALUE(s->bytes),VALUE(s->state),MAYBE(s->state==SS_LARGE_FAILED,s->error)};
    publish(&regions[index],values,COUNT(values));
}

static const char *const core_types[] = {"cortex-a55","cortex-a76"};
static const struct ss_obs_field cpu_fields[] = {
    U("core",NULL,"Logical CPU number"), E("type",core_types,"Observed core type"),
    U("counter_hz","Hz","Architectural counter frequency"),
    {"idle_ticks", SS_OBS_U64, "ticks", SS_OBS_COUNTER, "Idle execution since boot"},
    U("task_id",NULL,"Task running at the sample"),
    {"irq_ticks", SS_OBS_U64, "ticks", SS_OBS_COUNTER, "Time in outer interrupts since boot"}
};
static struct ss_obs_writer cpus[configNUMBER_OF_CORES];

static int read_cpu(void *ctx,struct os_obs_output *out)
{
    unsigned core=(uintptr_t)ctx;
    struct ss_cpu_observation observation;
    unsigned part=ss_cpu_observations(core,&observation) && (observation.flags&SS_CPU_OBS_IDENTITY)
        ? (observation.midr>>4)&0xfff : 0;
    struct ss_account_cpu cpu={0};
    int status=ss_account_cpu(core,&cpu);
    if (status==-EAGAIN) return status;
    out->row->ticks=status==0 ? cpu.ticks : ss_counter_ticks();
    out->row->frequency=a733_counter_time_frequency();
    struct ss_obs_value values[] = {
        VALUE(core), MAYBE(part==0xd05 || part==0xd0b,part==0xd0b), VALUE(out->row->frequency),
        MAYBE(status==0 && cpu.task_time,cpu.idle_ticks), MAYBE(status==0 && cpu.task_time && cpu.task_id,cpu.task_id),
        MAYBE(status==0,cpu.irq_ticks)
    };
    for (size_t i=0;i<COUNT(values);++i) {
        int r=os_obs_set(out,i,values[i]);
        if (r) return r;
    }
    return 0;
}

static const char *const classes[] = {
    "sensor","i2c","serial","header-pin","rtc","accelerator","audio","radio","usb","storage","power","dma"
};
static const char *const phases[] = {"closed","opening","open","closing","fault"};
static const struct ss_obs_field device_fields[] = {
    E("class",classes,"Controller or service class"), B("admitted","Session admitted this owner"),
    E("state",phases,"Last owner phase"), U("fault",NULL,"Last failing owner step"),
    U("detail",NULL,"Detail reported with the failing step")
};

static void device_sample(struct os_obs_device *d,int has_phase)
{
    struct ss_obs_value values[] = {VALUE(d->class_id),BOOL(d->admitted),MAYBE(has_phase,d->phase),
                                    MAYBE(d->fault,d->fault),MAYBE(d->fault,d->detail)};
    publish(&d->writer,values,COUNT(values));
}

int os_obs_device_register(struct os_obs_device *d,const char *name,
                           enum os_obs_device_class class_id,int admitted,int has_phase)
{
    char path[sizeof("device/")+strlen(name)];
    memcpy(path,"device/",sizeof("device/")-1);
    memcpy(path+sizeof("device/")-1,name,strlen(name)+1);
    if (!create(path,device_fields,COUNT(device_fields),&d->writer)) return 0;
    d->class_id=class_id;
    d->admitted=!!admitted;
    device_sample(d,has_phase && admitted);
    return 1;
}

void os_obs_device_state(struct os_obs_device *d,unsigned phase,unsigned fault,unsigned detail)
{
    if (phase==d->phase && fault==d->fault && detail==d->detail) return;
    d->phase=phase; d->fault=fault; d->detail=detail;
    device_sample(d,1);
}

static const struct ss_obs_field usb_fields[] = {
    U("generation",NULL,"Boot-local attachment ID"), U("bus",NULL,"TinyUSB root hub"),
    U("port",NULL,"xHCI root port"), U("route",NULL,"xHCI hub route string"),
    U("class",NULL,"Device descriptor class"), U("vendor",NULL,"USB vendor ID"), U("product",NULL,"USB product ID")
};
/* Exactly one record per controller-owned live slot. A reader never receives
 * the controller slot or its descriptor buffer. */
void os_obs_usb_attach(struct ss_obs_writer *writer,unsigned root_port,unsigned route,unsigned class_code,unsigned vendor,unsigned product)
{
    if (writer->object) return;
    /* The xHCI route register holds five 4-bit port numbers after the root. */
    char path[sizeof("usb/4294967295.15.15.15.15.15")]="usb/";
    if (route>>20) return;
    char *end=os_obs_append_u64(path+sizeof("usb/")-1,root_port);
    for (unsigned r=route; r; r>>=4) {
        *end++='.';
        end=os_obs_append_u64(end,r&15u);
    }
    if (!create(path,usb_fields,COUNT(usb_fields),writer)) return;
    struct ss_obs_value values[] = {VALUE(writer->id),VALUE(0),VALUE(root_port),VALUE(route),
                                    VALUE(class_code),VALUE(vendor),VALUE(product)};
    publish(writer,values,COUNT(values));
}
/* Each controller port keeps its cumulative serial counters across attachments.
 * Reading the registry copies this sample instead of entering the serial class. */
static const struct ss_obs_field usb_serial_fields[] = {
    U("generation",NULL,"Last serial attachment generation"), B("attached","Serial port attached"),
    {"received",SS_OBS_U64,"B",SS_OBS_COUNTER,"Completed receive bytes since boot"},
    {"released",SS_OBS_U64,"B",SS_OBS_COUNTER,"Released receive bytes since boot"},
    {"backpressure",SS_OBS_U64,NULL,SS_OBS_COUNTER,"Receives refused with no free slot"},
    {"dropped",SS_OBS_U64,"B",SS_OBS_COUNTER,"Unread bytes discarded at detach"},
    {"errors",SS_OBS_U64,NULL,SS_OBS_COUNTER,"Failed receives"},
    {"stale",SS_OBS_U64,NULL,SS_OBS_COUNTER,"Late transfer completions"}
};
void os_obs_serial_stats(struct ss_obs_writer *w,unsigned port,uint64_t gen,int attached,
                         const struct ss_usb_serial_stats *s)
{
    if (!w->object) {
        char path[sizeof("diag/usb-serial-4294967295")]="diag/usb-serial-";
        os_obs_append_u64(path+sizeof("diag/usb-serial-")-1,port);
        if (!create(path,usb_serial_fields,COUNT(usb_serial_fields),w)) return;
    }
    struct ss_obs_value values[]={VALUE(gen),BOOL(attached),VALUE(s->received),VALUE(s->released),
                                  VALUE(s->backpressure),VALUE(s->dropped),VALUE(s->errors),VALUE(s->stale)};
    publish(w,values,COUNT(values));
}

struct linked_device {
    const char *name;
    enum os_obs_device_class class_id;
    unsigned app_bit,grant_bit;
};
static const struct linked_device linked[] = {
    {"thermal",OS_OBS_SENSOR,0,0}, {"sd",OS_OBS_STORAGE,0,0}, {"npu",OS_OBS_ENGINE,0,OS_GRANT_NPU},
    {"audio",OS_OBS_AUDIO,0,OS_GRANT_AUDIO}, {"dma",OS_OBS_DMA,0,OS_GRANT_DMA},
    {"radio",OS_OBS_RADIO,0,OS_GRANT_RADIO}, {"bluetooth",OS_OBS_RADIO,SS_DEVICE_BLUETOOTH,0},
    {"headset",OS_OBS_AUDIO,0,OS_GRANT_HEADSET}, {"video-decode",OS_OBS_ENGINE,SS_DEVICE_VIDEO_DECODE,0},
    {"video-encode",OS_OBS_ENGINE,SS_DEVICE_VIDEO_ENCODE,0}, {"gpu-queue",OS_OBS_ENGINE,SS_DEVICE_GPU,0}
};
static struct os_obs_device linked_rows[COUNT(linked)];
static struct os_obs_device pmic_device, usb2_device, usb0_device;

static int controllers(void)
{
    const struct os_session *session=os_session_admitted();
    const struct ss_grant *grant=ss_grant();
    unsigned app_bits=grant ? grant->devices : 0;
    for (size_t i=0; i<COUNT(linked); ++i) {
        const struct linked_device *d=&linked[i];
        for (unsigned j=0; j<os_application_count; ++j) {
            if (strcmp(os_applications[j].name,d->name)) continue;
            int admitted=(!d->app_bit || (d->app_bit&app_bits)) &&
                         (!d->grant_bit || (session && (d->grant_bit&session->granted)));
            if (!os_obs_device_register(&linked_rows[i],d->name,d->class_id,admitted,0)) return 0;
            break;
        }
    }
    return os_obs_device_register(&pmic_device,"pmic",OS_OBS_POWER,session!=NULL,0) &&
           os_obs_device_register(&usb0_device,"usb0",OS_OBS_USB,session && (session->granted&OS_GRANT_USB0),0) &&
           os_obs_device_register(&usb2_device,"usb2",OS_OBS_USB,session && a733_board_host_workload(session->board.workload),0)
           && os_i2c_obs_start() && os_serial_obs_start() && os_hio_obs_start() && os_rtc_obs_start() && os_g2d_obs_start();
}

static const struct ss_obs_field rt_partition_fields[] = {
    B("active","DSU L3 partition active for declared real-time cores"),
    U("rt_cores",NULL,"Bitmask of declared real-time cores"),
    U("quiet_cores",NULL,"Bitmask of cores in the quiet L3 scheme"),
    U("bulk_cores",NULL,"Bitmask of cores available for bulk and streaming work"),
    U("l3_way_groups_rt","groups","DSU L3 four-way groups private to the quiet scheme"),
    U("l3_ways_rt","ways","L3 ways private to the quiet scheme"),
    U("l3_ways_bulk","ways","L3 ways available to the bulk scheme"),
    U("clusterpartcr",NULL,"Programmed CLUSTERPARTCR_EL1 value"),
    U("wake_footprint_bytes","B","Measured wake working set across quiet cores"),
    U("working_set_bytes","B","Declared real-time application working set")
};
static struct ss_obs_writer rt_partition;

static const struct ss_obs_field rt_class_fields[] = {
    U("cores",NULL,"Bitmask of cores assigned to this class"),
    B("l3_partitioned","DSU L3 partition active for this bound"),
    U("l3_scheme",NULL,"DSU L3 partition scheme ID for this class"),
    U("l3_ways","ways","L3 ways allocated to this class"),
    U("wake_mean_ns","ns","Measured busy-phase mean ready-to-running wake latency"),
    {"wake_max_ns",SS_OBS_U64,"ns",SS_OBS_MAXIMUM,"Measured busy-phase maximum ready-to-running wake latency"},
    U("wake_lines","lines","Measured wake-path cache-line footprint per core"),
    {"conditions",SS_OBS_STRING,NULL,SS_OBS_GAUGE,"Board measurement conditions for this bound",64}
};
static struct ss_obs_writer rt_classes[A733_RT_CLASS_COUNT];

static int rt_obs_start(void)
{
    struct a733_rt_plan plan;
    if (a733_rt_plan_image(&plan) != A733_RT_PLAN_OK) return 0;
    if (!create("rt/partition", rt_partition_fields, COUNT(rt_partition_fields), &rt_partition)) return 0;
    struct ss_obs_value pvals[] = {
        BOOL(plan.active), VALUE(plan.rt_mask), VALUE(plan.quiet_mask), VALUE(plan.bulk_mask),
        VALUE(plan.rt_groups), VALUE(plan.rt_ways), VALUE(plan.bulk_ways), VALUE(plan.clusterpartcr),
        VALUE(plan.wake_footprint_bytes), VALUE(plan.working_set_bytes)
    };
    publish(&rt_partition, pvals, COUNT(pvals));

    struct a733_rt_class_bound bounds[A733_RT_CLASS_COUNT];
    a733_rt_class_bounds(&plan, bounds);
    for (unsigned i = 0; i < A733_RT_CLASS_COUNT; ++i) {
        char path[sizeof("rt/class/streaming-a55")];
        const size_t n = strlen(bounds[i].name);
        if (sizeof("rt/class/") - 1 + n >= sizeof(path)) return 0;
        memcpy(path, "rt/class/", sizeof("rt/class/") - 1);
        memcpy(path + sizeof("rt/class/") - 1, bounds[i].name, n + 1);
        if (!create(path, rt_class_fields, COUNT(rt_class_fields), &rt_classes[i])) return 0;
        struct ss_obs_value cvals[] = {
            VALUE(bounds[i].cores), BOOL(bounds[i].l3_partitioned), VALUE(bounds[i].l3_scheme),
            VALUE(bounds[i].l3_ways), MAYBE(bounds[i].wake_mean_ns, bounds[i].wake_mean_ns),
            MAYBE(bounds[i].wake_max_ns, bounds[i].wake_max_ns), VALUE(bounds[i].wake_lines),
            {.present=true, .as.string={bounds[i].conditions, strlen(bounds[i].conditions)}}
        };
        publish(&rt_classes[i], cvals, COUNT(cvals));
    }
    return 1;
}

int os_obs_devices_start(void)
{
    for (size_t i=0;i<COUNT(sensors);++i)
        if (!create(sensor_names[i],sensor_fields,COUNT(sensor_fields),&sensors[i])) return 0;
    for (size_t i=0;i<COUNT(clocks);++i)
        if (!os_obs_clock_register(&clocks[i],clock_names[i])) return 0;
    os_cpu_obs_publish();
    for (size_t i=0;i<COUNT(rails);++i)
        if (rail_names[i] && !create(rail_names[i],rail_fields,COUNT(rail_fields),&rails[i])) return 0;
    struct ss_obs_def def={.path="mem/heap", .schema={heap_fields,COUNT(heap_fields)}, .read=SS_STACK_BIND(ss_obs_def.read, read_heap)};
    if (os_obs_register(&def,&heap)) return 0;
    def=(struct ss_obs_def){.path="mem/ledger", .schema={ledger_fields,COUNT(ledger_fields)}, .read=SS_STACK_BIND(ss_obs_def.read, read_ledger), .ctx=&ledger_sample};
    if (os_obs_register(&def,&ledger)) return 0;
    if (os_large_count()) {
        regions=os_obs_calloc(os_large_count(),sizeof(*regions));
        if (!regions) return 0;
        for (unsigned i=0; i<os_large_count(); ++i) {
            char path[sizeof("mem/large-4294967295")]="mem/large-";
            os_obs_append_u64(path+sizeof("mem/large-")-1,i);
            if (!create(path,region_fields,COUNT(region_fields),&regions[i])) return 0;
            os_obs_large(i);
        }
    }
    for (unsigned i=0;i<COUNT(cpus);++i) {
        char path[sizeof("cpu/4294967295")]="cpu/";
        os_obs_append_u64(path+sizeof("cpu/")-1,i);
        def=(struct ss_obs_def){.path=path, .schema={cpu_fields,COUNT(cpu_fields)}, .read=SS_STACK_BIND(ss_obs_def.read, read_cpu), .ctx=(void *)(uintptr_t)i};
        if (os_obs_register(&def,&cpus[i])) return 0;
    }
    if (!rt_obs_start()) return 0;
    return controllers();
}
