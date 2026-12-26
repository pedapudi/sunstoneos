/* Hardware owners publish completed observations. Shell, application and Python
 * reads never start a bus transaction or enter the allocator critical section. */
#include "os_obs_devices.h"
#include "sunstone_obs_owner.h"
#include "a733_counter_time.h"
#include "a733_pmic.h"
#include "sunstone_usb_serial.h"
#include "a733_thermal.h"
#include "a733_cpu_clock.h"
#include "runtime.h"
#include "sunstone_app.h"
#include "ss_account.h"
#include "umem.h"
#include "os.h"
#include "device-boot.h"
#include "a733_rt_partition.h"
#include "a733_card_ddr_decision.h"
#include "boot-timeline.h"
#include "application.h"
#include <string.h>
#include "FreeRTOS.h"
#include <errno.h>
#include <inttypes.h>
#include "ss_obs_path.h"
#include "os_obs_memory.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define U(n,u,d) {.name=(n), .type=SS_OBS_U64, .unit=(u), .kind=SS_OBS_GAUGE, .meaning=(d)}
#define B(n,d) {.name=(n), .type=SS_OBS_BOOL, .kind=SS_OBS_GAUGE, .meaning=(d)}
#define E(n,l,d) {.name=(n), .type=SS_OBS_ENUM, .kind=SS_OBS_GAUGE, .meaning=(d), .labels=(l), .label_count=COUNT(l)}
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
    {.name="temperature", .type=SS_OBS_I64, .unit="m°C", .kind=SS_OBS_GAUGE, .meaning="Last calibrated reading"},
    E("policy", policies, "Policy level across the five channels"),
    U("sample_us","us","Time of last valid reading"),
    U("fresh_until_us","us","Inclusive freshness deadline for this channel"),
    B("stale","Reading expired at the policy update")
};

static struct ss_obs_writer thermal_policy;
static const char *const cooling_stages[] = {"none","step","floor"};
static const struct ss_obs_field policy_fields[] = {
    E("level",policies,"Thermal policy across all channels"),
    E("cooling",cooling_stages,"Requested CPU cooling stage"),
    U("seen",NULL,"Channels with a valid reading since boot"),
    U("passive",NULL,"Channels holding a passive trip"),
    U("stale",NULL,"Channels expired at the policy update"),
    U("update_us","us","Time of the last policy evaluation"),
    U("fresh_until_us","us","Inclusive deadline of the oldest reading once all channels have reported"),
    {.name="step_us", .type=SS_OBS_U64, .unit="us", .kind=SS_OBS_COUNTER, .meaning="Time requesting intermediate CPU clocks since boot"},
    {.name="floor_us", .type=SS_OBS_U64, .unit="us", .kind=SS_OBS_COUNTER, .meaning="Time requesting minimum CPU clocks since boot"}
};

void os_obs_thermal(const struct a733_thermal_policy *p, unsigned level)
{
    /* Only the thermal task publishes. Charge the interval to the preceding
     * request, even when a single interrupt starts or ends a short trip. */
    static enum a733_thermal_cooling previous;
    static uint64_t last_us, step_us, floor_us;
    if (previous == A733_THERMAL_COOL_STEP) step_us += p->last_us - last_us;
    if (previous == A733_THERMAL_COOL_FLOOR) floor_us += p->last_us - last_us;
    last_us = p->last_us;
    previous = level == A733_THERMAL_CRITICAL ? A733_THERMAL_COOL_NONE : p->cooling;

    uint64_t oldest = UINT64_MAX;
    for (unsigned i=0; i<COUNT(sensors); ++i) {
        unsigned seen = p->seen & (1u << i);
        if (p->seen_us[i] < oldest) oldest = p->seen_us[i];
        struct ss_obs_value values[] = {
            {.present=!!seen, .as.i64=p->millicelsius[i]}, VALUE(level),
            MAYBE(seen,p->seen_us[i]), MAYBE(seen,p->seen_us[i]+A733_THERMAL_STALE_US),
            BOOL(p->stale & (1u << i))
        };
        publish(&sensors[i], values, COUNT(values));
    }
    struct ss_obs_value policy[] = {
        VALUE(level), VALUE(previous), VALUE(p->seen), VALUE(p->passive), VALUE(p->stale), VALUE(last_us),
        MAYBE(p->seen == (1u << COUNT(sensors)) - 1, oldest + A733_THERMAL_STALE_US),
        VALUE(step_us), VALUE(floor_us)
    };
    publish(&thermal_policy, policy, COUNT(policy));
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
    {.name="peak_bytes", .type=SS_OBS_U64, .unit="B", .kind=SS_OBS_MAXIMUM, .meaning="High-water mark of the C allocator break"}
};
static struct ss_obs_writer heap;
static int read_heap(void *ctx,struct os_obs_output *out)
{
    (void)ctx;
    out->row->ticks=ss_counter_ticks();
    out->row->frequency=a733_counter_time_frequency();
    return os_obs_set(out,0,VALUE(runtime_heap_peak()));
}

static const char *const core_types[] = {"cortex-a55","cortex-a76"};
static const struct ss_obs_field cpu_fields[] = {
    U("core",NULL,"Logical CPU number"), E("type",core_types,"Observed core type"),
    U("counter_hz","Hz","Architectural counter frequency"),
    {.name="idle_ticks", .type=SS_OBS_U64, .unit="ticks", .kind=SS_OBS_COUNTER, .meaning="Idle execution since boot"},
    U("task_id",NULL,"Task running at the sample"),
    {.name="irq_ticks", .type=SS_OBS_U64, .unit="ticks", .kind=SS_OBS_COUNTER, .meaning="Time in outer interrupts since boot"}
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
    "sensor","i2c","serial","header-pin","rtc","accelerator","audio","radio","usb","storage","power","dma",
    "display","camera","pcie","spi"
};
static const char *const phases[] = {"closed","opening","open","closing","fault"};
static const struct ss_obs_field device_fields[] = {
    E("class",classes,"Device class"), B("admitted","Owner accepted this instance at registration"),
    E("state",phases,"Last owner phase"), U("fault",NULL,"Last failing owner step"),
    U("detail",NULL,"Detail reported with the failing step")
};

enum { BOOT_PENDING, BOOT_ENABLED, BOOT_DISABLED, BOOT_TASK_FAILED };
static const char *const boot_labels[] = {
    [BOOT_PENDING]="pending", [BOOT_ENABLED]="enabled", [BOOT_DISABLED]="disabled", [BOOT_TASK_FAILED]="task-failed"
};
static const char *const service_labels[] = {
    [OS_UNSTARTED]="unstarted", [OS_REQUESTED]="requested", [OS_READY]="ready", [OS_FAILED]="failed"
};
static const struct ss_obs_field linked_fields[] = {
    E("class",classes,"Service class"),
    E("service",service_labels,"Service activation this boot, independent of attachment or open state"),
    E("boot",boot_labels,"Owner task decision after reading boot.txt")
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
    {.name="received", .type=SS_OBS_U64, .unit="B", .kind=SS_OBS_COUNTER, .meaning="Completed receive bytes since boot"},
    {.name="released", .type=SS_OBS_U64, .unit="B", .kind=SS_OBS_COUNTER, .meaning="Released receive bytes since boot"},
    {.name="backpressure", .type=SS_OBS_U64, .kind=SS_OBS_COUNTER, .meaning="Receives refused with no free slot"},
    {.name="dropped", .type=SS_OBS_U64, .unit="B", .kind=SS_OBS_COUNTER, .meaning="Unread bytes discarded at detach"},
    {.name="errors", .type=SS_OBS_U64, .kind=SS_OBS_COUNTER, .meaning="Failed receives"},
    {.name="stale", .type=SS_OBS_U64, .kind=SS_OBS_COUNTER, .meaning="Late transfer completions"}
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

/* One storage worker writes both masks before publishing the mount. An early
 * reader can see pending, but never a partially applied list. */
static _Atomic unsigned disabled_at_boot = ~0u;
static unsigned failed_at_boot;
void os_obs_device_boot(unsigned disabled, unsigned failed)
{
    failed_at_boot=failed;
    atomic_store_explicit(&disabled_at_boot,disabled,memory_order_release);
}

struct linked_device {
    enum os_service service;
    enum os_obs_device_class class_id;
    unsigned boot_flag;
};
static const struct linked_device linked[] = {
#define BOOT_ROW(id, name, bit, kind) {OS_SERVICE_##id,OS_OBS_##kind,OS_DISABLE_##id},
    OS_BOOT_DEVICES(BOOT_ROW)
#undef BOOT_ROW
    {OS_SERVICE_ADC,OS_OBS_SENSOR,0}, {OS_SERVICE_SPI,OS_OBS_SPI,0},
    {OS_SERVICE_THERMAL,OS_OBS_SENSOR,0}, {OS_SERVICE_SD,OS_OBS_STORAGE,0},
    {OS_SERVICE_CE,OS_OBS_ENGINE,0},
    {OS_SERVICE_NPU,OS_OBS_ENGINE,0}, {OS_SERVICE_GPU,OS_OBS_ENGINE,0},
    {OS_SERVICE_AUDIO,OS_OBS_AUDIO,0}, {OS_SERVICE_DMA,OS_OBS_DMA,0},
    {OS_SERVICE_RADIO,OS_OBS_RADIO,0}, {OS_SERVICE_BLUETOOTH,OS_OBS_RADIO,0},
    {OS_SERVICE_VIDEO_DECODE,OS_OBS_ENGINE,0}, {OS_SERVICE_VIDEO_ENCODE,OS_OBS_ENGINE,0},
    {OS_SERVICE_USB_HOST,OS_OBS_USB,0}
};
static struct ss_obs_writer linked_rows[COUNT(linked)];
static struct os_obs_device pmic_device, usb0_device;
static int read_linked(void *ctx,struct os_obs_output *out)
{
    const struct linked_device *d=&linked[(uintptr_t)ctx];
    out->row->ticks=ss_counter_ticks();
    out->row->frequency=a733_counter_time_frequency();
    int r=os_obs_set(out,0,VALUE(d->class_id));
    if (!r) r=os_obs_set(out,1,VALUE(os_service_status(d->service)));
    if (r || !d->boot_flag) return r;
    unsigned disabled=atomic_load_explicit(&disabled_at_boot,memory_order_acquire);
    if (disabled==~0u) return os_obs_set(out,2,VALUE(BOOT_PENDING));
    if (disabled&d->boot_flag) return os_obs_set(out,2,VALUE(BOOT_DISABLED));
    return os_obs_set(out,2,VALUE(failed_at_boot&d->boot_flag ? BOOT_TASK_FAILED : BOOT_ENABLED));
}

static int controllers(void)
{
    for (size_t i=0; i<COUNT(linked); ++i) {
        const struct linked_device *d=&linked[i];
        const char *name=os_linked_names[d->service];
        if (!name) continue;
        char path[sizeof("device/")+strlen(name)];
        memcpy(path,"device/",sizeof("device/")-1);
        memcpy(path+sizeof("device/")-1,name,strlen(name)+1);
        struct ss_obs_def def={.path=path, .schema={linked_fields,d->boot_flag?COUNT(linked_fields):2},
            .read=read_linked, .ctx=(void *)(uintptr_t)i};
        if (os_obs_register(&def,&linked_rows[i])) return 0;
    }
    /* The PMIC and USB0 are core: they run from boot. */
    return os_obs_device_register(&pmic_device,"pmic",OS_OBS_POWER,1,0) &&
           os_obs_device_register(&usb0_device,"usb0",OS_OBS_USB,1,0)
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
    {.name="wake_max_ns", .type=SS_OBS_U64, .unit="ns", .kind=SS_OBS_MAXIMUM, .meaning="Measured busy-phase maximum ready-to-running wake latency"},
    U("wake_lines","lines","Measured wake-path cache-line footprint per core"),
    {.name="conditions", .type=SS_OBS_STRING, .kind=SS_OBS_GAUGE, .meaning="Board measurement conditions for this bound", .max_bytes=64}
};
static struct ss_obs_writer rt_classes[A733_RT_CLASS_COUNT];

extern uint32_t board_dram_restore_decision(void) __attribute__((weak));
static const char *const dram_restore_outcomes[] = {"absent", "restored", "declined", "unknown"};
static const char *const dram_restore_steps[] = { A733_CARD_DDR_STEP_NAMES, "unknown" };
static const struct ss_obs_field dram_restore_fields[] = {
    E("outcome", dram_restore_outcomes, "Card DRAM restore boot0 outcome"),
    E("step", dram_restore_steps, "Step where pre-admission declined"),
    U("detail", NULL, "Step-specific copy or decline detail"),
    U("raw", NULL, "Raw 32-bit decision word from SRAM 0x86004")
};
static struct ss_obs_writer dram_restore_row;

static int read_dram_restore(void *ctx, struct os_obs_output *out)
{
    (void)ctx;
    const uint32_t word = board_dram_restore_decision ? board_dram_restore_decision() : 0u;
    const uint32_t raw_outcome = a733_card_ddr_outcome(word);
    const uint32_t raw_step = a733_card_ddr_step(word);
    const uint32_t detail = a733_card_ddr_detail(word);
    const uint64_t outcome = !word ? 0u
        : raw_outcome == A733_CARD_DDR_OUTCOME_RESTORED ? 1u
        : raw_outcome == A733_CARD_DDR_OUTCOME_DECLINED ? 2u : 3u;
    const uint64_t step = !word || raw_outcome != A733_CARD_DDR_OUTCOME_DECLINED ? 0u
        : raw_step < A733_CARD_DDR_STEP_COUNT ? raw_step : A733_CARD_DDR_STEP_COUNT;
    out->row->ticks = ss_counter_ticks();
    out->row->frequency = a733_counter_time_frequency();
    struct ss_obs_value values[] = {
        VALUE(outcome), VALUE(step), MAYBE(word != 0u, detail), VALUE(word)
    };
    for (size_t i = 0; i < COUNT(values); ++i) {
        int r = os_obs_set(out, i, values[i]);
        if (r) return r;
    }
    return 0;
}

extern int board_boot_timeline(struct a733_boot_timeline *out) __attribute__((weak));
static const char *const boot_timeline_sd_modes[] = { "ds", "hs", "sdr50", "sdr104", "unknown" };
static const char *const boot_slots[] = { "A", "B" };
/* board_resident_stop_record uses one-based task numbers. A retained
 * application task may belong to an image other than the one running. */
static const char *const stop_tasks[] = {
    "none", "pmic", "usb0", "typec", "power", "usb2", "application",
#define STOP_TASK(NAME, name, window, service, with) name,
    OS_SUPERVISED_ROWS(STOP_TASK)
#undef STOP_TASK
};
enum { STOP_WORKER_OVERDUE = 8 };
static const char *const stop_reasons[] = {
    "unspecified", "wait-failed", "wake-overdue", "no-first-report", "progress-overdue",
    "core-fault", "watchdog-reload-failed", "reset-policy-failed", [STOP_WORKER_OVERDUE]="worker-overdue"
};
static const struct ss_obs_field boot_timeline_fields[] = {
    U("gate_ticks", "ticks", "CNTPCT at FEL recovery gate cold path"),
    U("dram_enter_ticks", "ticks", "CNTPCT at boot0 init_DRAM hook entry"),
    U("dram_ready_ticks", "ticks", "CNTPCT when DRAM was ready"),
    U("stage2_start_ticks", "ticks", "CNTPCT at stage-2 loader start"),
    U("stage2_header_ticks", "ticks", "CNTPCT after stage-2 slot header reads"),
    U("stage2_hash_ticks", "ticks", "Duration of stage-2 payload hashing; card read time is handoff minus header minus this"),
    U("stage2_handoff_ticks", "ticks", "CNTPCT at stage-2 handoff to OS"),
    U("os_start_ticks", "ticks", "CNTPCT at OS EL3 entry"),
    U("os_ready_ticks", "ticks", "CNTPCT when OS services were ready"),
    U("stage2_read_bytes", "B", "Bytes read from SD by stage 2"),
    E("sd_mode", boot_timeline_sd_modes, "SD bus speed mode used by stage 2"),
    U("sd_clock_hz", "Hz", "SD bus clock rate used by stage 2"),
    E("slot", boot_slots, "Card slot entered by stage 2"),
    U("generation", "", "Generation of the running card image"),
    U("app_main_ticks", "ticks", "CNTPCT when the launcher called application main"),
    B("app_finished", "Application published a result through ss_finish"),
    E("retained_stop", stop_reasons, "Supervisor refusal retained by the RTC across a card restart"),
    E("retained_task", stop_tasks, "Task named by the retained supervisor record"),
    U("retained_age_ms", "ms", "Age at the refusal, saturated at 16777215 ms"),
    U("retained_worker_token", "", "Overdue worker registration in the earlier boot")
};
static struct ss_obs_writer boot_timeline_row;

/* A field the boot stages did not record is zero and stays unpopulated. */
static int read_boot_timeline(void *ctx, struct os_obs_output *out)
{
    (void)ctx;
    struct a733_boot_timeline tl = {0};
    if (board_boot_timeline) (void)board_boot_timeline(&tl);
    /* Acquire completion first so a finished sample includes the earlier main entry. */
    const bool finished = os_application_finished();
    const uint64_t main_ticks = os_application_main_ticks();
    const unsigned reason = tl.retained_stop >> 60, task = tl.retained_stop >> 56 & 15;
    const uint32_t token = (uint32_t)tl.retained_stop;
    const bool worker = reason == STOP_WORKER_OVERDUE;
    const bool valid = worker ? task == OS_TASK_APPLICATION + 1 && token :
        reason && reason < COUNT(stop_reasons) && task < COUNT(stop_tasks) && (reason <= 4) == (task != 0);
    const uint64_t sd_mode = tl.sd_timing < COUNT(boot_timeline_sd_modes) - 1u
        ? tl.sd_timing : COUNT(boot_timeline_sd_modes) - 1u;
    out->row->ticks = ss_counter_ticks();
    out->row->frequency = a733_counter_time_frequency();
    struct ss_obs_value values[] = {
        MAYBE(tl.gate_ticks, tl.gate_ticks),
        MAYBE(tl.dram_enter_ticks, tl.dram_enter_ticks),
        MAYBE(tl.dram_ready_ticks, tl.dram_ready_ticks),
        MAYBE(tl.stage2_start_ticks, tl.stage2_start_ticks),
        MAYBE(tl.stage2_header_ticks, tl.stage2_header_ticks),
        MAYBE(tl.stage2_hash_ticks, tl.stage2_hash_ticks),
        MAYBE(tl.stage2_handoff_ticks, tl.stage2_handoff_ticks),
        MAYBE(tl.os_start_ticks, tl.os_start_ticks),
        MAYBE(tl.os_ready_ticks, tl.os_ready_ticks),
        MAYBE(tl.sd_clock_hz, tl.stage2_read_bytes),
        MAYBE(tl.sd_clock_hz, sd_mode),
        MAYBE(tl.sd_clock_hz, tl.sd_clock_hz),
        MAYBE(tl.generation, tl.slot),
        MAYBE(tl.generation, tl.generation),
        MAYBE(main_ticks, main_ticks),
        {.present=main_ticks!=0, .as.boolean=finished},
        MAYBE(valid, reason), MAYBE(valid && task, task),
        MAYBE(valid && task, tl.retained_stop >> 32 & 0xffffffu),
        MAYBE(valid && worker, token)
    };
    for (size_t i = 0; i < COUNT(values); ++i) {
        int r = os_obs_set(out, i, values[i]);
        if (r) return r;
    }
    return 0;
}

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
    if (!create("thermal/policy",policy_fields,COUNT(policy_fields),&thermal_policy)) return 0;
    for (size_t i=0;i<COUNT(clocks);++i)
        if (!os_obs_clock_register(&clocks[i],clock_names[i])) return 0;
    os_cpu_obs_publish();
    for (size_t i=0;i<COUNT(rails);++i)
        if (rail_names[i] && !create(rail_names[i],rail_fields,COUNT(rail_fields),&rails[i])) return 0;
    struct ss_obs_def def={.path="mem/heap", .schema={heap_fields,COUNT(heap_fields)}, .read=read_heap};
    if (os_obs_register(&def,&heap)) return 0;
    def=(struct ss_obs_def){.path="mem/ledger", .schema={ledger_fields,COUNT(ledger_fields)}, .read=read_ledger, .ctx=&ledger_sample};
    if (os_obs_register(&def,&ledger)) return 0;
    for (unsigned i=0;i<COUNT(cpus);++i) {
        char path[sizeof("cpu/4294967295")]="cpu/";
        os_obs_append_u64(path+sizeof("cpu/")-1,i);
        def=(struct ss_obs_def){.path=path, .schema={cpu_fields,COUNT(cpu_fields)}, .read=read_cpu, .ctx=(void *)(uintptr_t)i};
        if (os_obs_register(&def,&cpus[i])) return 0;
    }
    def=(struct ss_obs_def){.path="diag/dram-restore", .schema={dram_restore_fields,COUNT(dram_restore_fields)},
        .read=read_dram_restore};
    if (os_obs_register(&def,&dram_restore_row)) return 0;
    def=(struct ss_obs_def){.path="diag/boot-timeline", .schema={boot_timeline_fields,COUNT(boot_timeline_fields)},
        .read=read_boot_timeline};
    if (os_obs_register(&def,&boot_timeline_row)) return 0;
    if (!rt_obs_start()) return 0;
    return controllers();
}
