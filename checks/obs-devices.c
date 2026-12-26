/* Native producer schemas, missing samples and attachment reuse. The fixture
 * supplies owner state and reads it through the public registry interface. */
/* Select providers for the image table only. The separately compiled
 * registry must see this image's choices even when its own flags differ. */
#define SUNSTONE_A733_OS_VIDEO_DECODE 1
#define SUNSTONE_OMIT_GPU 1
#include "os_obs_devices.h"
#include "obs-view.h"
#include "sunstone_obs_owner.h"
#include "ss_account.h"
#include "sunstone_cpu_observation.h"
#include "application.h"
#include "boot-timeline.h"
#include "os.h"
#include "device-boot.h"
#include "a733_thermal.h"
#include "a733_pmic.h"
#include "umem.h"
#include "sunstone_usb_serial.h"
#include "a733_card_ddr_decision.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static struct umem memory={.usable_bytes=0x1000000,.free_bytes=0xf00000,.meta_bytes=4096};
static uint64_t now=500;
void os_obs_directory_lock(void) {}
void os_obs_directory_unlock(void) {}
const char *os_obs_app_name(void) { return "fixture"; }
bool os_obs_app_lifetime_ended(void) { return false; }
uint64_t ss_counter_ticks(void) { return ++now; }
uint64_t a733_counter_model_frequency(void) { return 24000000; }
size_t runtime_heap_peak(void) { return 0x1000; }
const char *const os_linked_names[OS_SERVICE_COUNT]=OS_LINKED_NAMES;
enum os_activation os_service_status(enum os_service s)
{
    if (s==OS_SERVICE_CE) return OS_REQUESTED;
    if (s==OS_SERVICE_USB_HOST) return OS_FAILED;
    return s==OS_SERVICE_THERMAL ? OS_READY : OS_UNSTARTED;
}
void os_cpu_obs_publish(void) { os_obs_clock(0,1014000000,3); }
int os_hio_obs_start(void) { return 1; }
int os_i2c_obs_start(void) { return 1; }
int os_serial_obs_start(void) { return 1; }
int os_rtc_obs_start(void) { return 1; }
int os_g2d_obs_start(void) { return 1; }
static uint32_t dram_restore_word;
uint32_t board_dram_restore_decision(void) { return dram_restore_word; }
static uint64_t main_ticks;
static int finished;
uint64_t os_application_main_ticks(void) { return main_ticks; }
int os_application_finished(void) { return finished; }
static struct a733_boot_timeline boot_timeline_fixture;
int board_boot_timeline(struct a733_boot_timeline *out)
{
    *out = boot_timeline_fixture;
    return 1;
}
int ss_cpu_observations(unsigned core, struct ss_cpu_observation *out)
{
    *out=(struct ss_cpu_observation){.core=core,.midr=0x410fd050,.flags=SS_CPU_OBS_IDENTITY};
    return 1;
}
int ss_account_cpu(unsigned core,struct ss_account_cpu *out)
{
    *out=(struct ss_account_cpu){.ticks=now,.idle_ticks=234,.irq_ticks=345,.task_id=123,.task_time=core==0};
    return 0;
}

static ss_obs_id lookup(const char *path)
{
    struct ss_obs_cursor cursor={0};
    char name[64];
    struct ss_obs_entry entry={.path={.data=name,.capacity=sizeof(name)}};
    int result;
    while((result=ss_obs_next(&cursor,NULL,&entry))==1)if(!strcmp(path,name))return entry.id;
    assert(result==0);
    return 0;
}
static struct ss_obs_cell field(const char *path,const char *name)
{
    struct ss_obs_reader reader={0};
    assert(ss_obs_open(lookup(path),&reader)==0);
    struct ss_obs_buf schema={0}, sample={0};
    assert(ss_obs_schema(&reader,&schema)==-ENOSPC && ss_obs_read(&reader,&sample)==-ENOSPC);
    schema.data=malloc(schema.capacity=schema.needed);
    sample.data=malloc(sample.capacity=sample.needed);
    assert(schema.data && sample.data && ss_obs_schema(&reader,&schema)==0 && ss_obs_read(&reader,&sample)==0);
    const struct ss_obs_schema_info *s=schema.data;
    const struct ss_obs_row *row=sample.data;
    size_t i=0;
    while(i<s->count && strcmp(ss_obs_text(s,ss_obs_fields(s)[i].name),name))++i;
    assert(i<s->count);
    struct ss_obs_cell cell=ss_obs_cells(row)[i];
    if(cell.present)assert(row->frequency==24000000 && row->ticks);
    free(schema.data); free(sample.data); ss_obs_close(&reader);
    return cell;
}

static pthread_mutex_t ledger_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t ledger_start;
static atomic_uint ledger_done;

static void *update_ledger(void *unused)
{
    (void)unused;
    pthread_barrier_wait(&ledger_start);
    for (unsigned i=0; i<10000; ++i) {
        pthread_mutex_lock(&ledger_lock);
        ++memory.meta_bytes;
        --memory.free_bytes;
        os_obs_ledger(&memory);
        pthread_mutex_unlock(&ledger_lock);
    }
    atomic_fetch_add(&ledger_done, 1);
    return NULL;
}

static void ledger_readers(void)
{
    memory.free_bytes = memory.usable_bytes - memory.meta_bytes;
    os_obs_ledger(&memory);
    struct ss_obs_reader reader = {0};
    struct ss_obs_buf buf = {0};
    assert(!ss_obs_open(lookup("mem/ledger"), &reader));
    assert(ss_obs_read(&reader, &buf) == -ENOSPC);
    buf.data = malloc(buf.capacity = buf.needed);
    assert(buf.data);
    assert(!pthread_barrier_init(&ledger_start, NULL, 3));
    pthread_t a, b;
    assert(!pthread_create(&a, NULL, update_ledger, NULL) && !pthread_create(&b, NULL, update_ledger, NULL));
    pthread_barrier_wait(&ledger_start);
    uint64_t last = 0;
    bool finished;
    do {
        finished = atomic_load(&ledger_done) == 2;
        int r = ss_obs_read(&reader, &buf);
        if (r == -EAGAIN) continue;
        assert(!r);
        struct ss_obs_row *row = buf.data;
        const struct ss_obs_cell *cells = ss_obs_cells(row);
        assert(cells[0].present && cells[1].present && cells[2].present);
        assert(cells[0].value == cells[1].value + cells[2].value);
        assert(row->ticks >= last && row->frequency == 24000000);
        last = row->ticks;
    } while (!finished);
    assert(last == now);
    assert(!pthread_join(a, NULL) && !pthread_join(b, NULL));
    pthread_barrier_destroy(&ledger_start);
    free(buf.data);
    ss_obs_close(&reader);
}

static int notify(void *cookie, enum a733_thermal_level level) { return 1; }

static void thermal_sample(struct a733_thermal_policy *p, uint64_t us, uint8_t valid, int32_t gpu)
{
    struct a733_thermal_sample s={.observed_us=us,.sequence=p->sequence+1,.valid=valid,
        .millicelsius={-4250,40000,40000,40000,gpu}};
    os_obs_thermal(p,a733_thermal_policy_update(p,us,A733_THERMAL_SAMPLE,&s));
}

static void thermal_observations(void)
{
    struct a733_thermal_policy p={0};
    const char *path="thermal/policy";
    assert(!field("thermal/cpub","temperature").present && !field(path,"cooling").present);
    assert(a733_thermal_policy_init(&p,0,notify,NULL));
    thermal_sample(&p,12,1,0);
    assert((int64_t)field("thermal/cpub","temperature").value==-4250);
    assert(field("thermal/cpub","fresh_until_us").value==12+A733_THERMAL_STALE_US);
    assert(!field("thermal/ddr","temperature").present && !field(path,"fresh_until_us").present);
    assert(field(path,"seen").value==1);

    /* Both stages fit between consecutive 125 ms report rows. */
    thermal_sample(&p,1000,31,90000);
    thermal_sample(&p,13000,31,100000);
    thermal_sample(&p,25000,31,88000);
    assert(field(path,"passive").value==16 && field(path,"cooling").value==A733_THERMAL_COOL_FLOOR);
    assert(field(path,"step_us").value==12000 && field(path,"floor_us").value==12000);
    thermal_sample(&p,50000,31,40000);
    assert(field(path,"cooling").value==A733_THERMAL_COOL_NONE && field(path,"floor_us").value==37000);

    thermal_sample(&p,1050001,15,0);
    assert(field(path,"fresh_until_us").value==1050000 && field(path,"stale").value==16);
    assert(field("thermal/gpu","stale").value && field(path,"passive").value==0);
    struct os_obs_view *v=os_obs_view_open("sensors",path);
    assert(v);
    os_obs_view_begin(v);
    os_obs_view_now(v,1050001);
    const char *line;
    size_t bytes;
    int rc, found=0;
    while ((rc=os_obs_view_next(v,&line,&bytes))==1) if (bytes) {
        assert(strstr(line,"thermal/policy level=throttle cooling=floor") && strstr(line,"expired=true"));
        ++found;
    }
    assert(rc==0 && found==1);
    os_obs_view_close(v);
    thermal_sample(&p,1075000,16,40000);
    assert(field(path,"level").value==A733_THERMAL_NORMAL && !field(path,"stale").value);
    assert(field(path,"update_us").value==1075000 && field(path,"fresh_until_us").value==2050001);
    assert(field(path,"step_us").value==12000 && field(path,"floor_us").value==61999);

    /* Owner failure can override the last cooling request without a new sample. */
    thermal_sample(&p,1100000,31,90000);
    os_obs_thermal(&p,A733_THERMAL_CRITICAL);
    assert(field(path,"level").value==A733_THERMAL_CRITICAL && !field(path,"cooling").value);
    assert(field(path,"step_us").value==12000);
}

static void view_row(const char *command, const char *path, const char *expected)
{
    struct os_obs_view *v=os_obs_view_open(command,path);
    assert(v);
    os_obs_view_begin(v);
    const char *line;
    size_t bytes;
    int rc, found=0;
    while ((rc=os_obs_view_next(v,&line,&bytes))==1) if (bytes) {
        assert(strstr(line,expected));
        ++found;
    }
    assert(rc==0 && found==1);
    os_obs_view_close(v);
}

static void device_row(const char *path, const char *expected)
{
    view_row("lsdev",path,expected);
}

int main(void)
{
    assert(os_obs_devices_start());
    device_row("device/ce","class=accelerator service=requested");
    device_row("device/thermal","service=ready");
    device_row("device/usb2","service=failed");
    device_row("device/video-decode","class=accelerator service=unstarted");
    assert(!lookup("device/video-encode") && !lookup("device/gpu-queue"));
    device_row("device/display","boot=pending");
    os_obs_device_boot(OS_DISABLE_DISPLAY|OS_DISABLE_DEINTERLACE,OS_DISABLE_PCIE);
    device_row("device/display","class=display service=unstarted boot=disabled");
    device_row("device/deinterlace","boot=disabled");
    device_row("device/camera","class=camera service=unstarted boot=enabled");
    device_row("device/pcie","boot=task-failed");
    device_row("device/adc","class=sensor service=unstarted");
    device_row("device/spi","class=spi service=unstarted");
    struct os_obs_device bus={0};
    assert(os_obs_device_register(&bus,"fixture-bus",OS_OBS_I2C,1,1));
    device_row("device/fixture-bus","admitted=true state=closed");
    os_obs_port_state(&bus,2);
    device_row("device/fixture-bus","admitted=true state=open");
    os_obs_port_fault(&bus,15,27);
    os_obs_port_state(&bus,0);
    assert(field("device/fixture-bus","state").value==0 && field("device/fixture-bus","fault").value==15);
    assert(field("device/fixture-bus","detail").value==27);
    thermal_observations();
    assert(!field("mem/ledger","free_bytes").present);
    os_obs_ledger(&memory);
    assert(field("mem/ledger","free_bytes").value==memory.free_bytes);
    memory.free_bytes-=4096; os_obs_ledger(&memory);
    assert(field("mem/ledger","free_bytes").value==memory.free_bytes);
    ledger_readers();
    assert(field("mem/heap","peak_bytes").value==runtime_heap_peak());
    assert(field("cpu/0","idle_ticks").value==234 && field("cpu/0","type").present);
    assert(field("cpu/0","irq_ticks").value==345);
    assert(field("clock/cpu-l","rate").value==1014000000);
    struct a733_pmic_snapshot rail={.rail=A733_RAIL_DCDC3,.decoded=1,.enabled=1,.programmed_uv=900000};
    os_obs_pmic(&rail);
    assert(field("rail/dcdc3","setpoint").value==900000);
    struct ss_obs_writer usb={0};
    os_obs_usb_attach(&usb,1,0x32,9,0x1111,0x2222);
    ss_obs_id first=lookup("usb/1.2.3");
    assert(first && field("usb/1.2.3","class").value==9 && field("usb/1.2.3","vendor").value==0x1111);
    ss_obs_retire(&usb);
    assert(!lookup("usb/1.2.3"));
    os_obs_usb_attach(&usb,1,0x32,0,0x3333,0x4444);
    assert(lookup("usb/1.2.3")!=first && field("usb/1.2.3","product").value==0x4444);
    static _Alignas(64) uint8_t page[SS_USB_SERIAL_BUFFER];
    uint8_t *buffers[]={page};
    assert(ss_usb_serial_bind(0,buffers,1) && ss_usb_serial_attach(0,7,64,false));
    uint64_t cookie;
    size_t capacity;
    assert(ss_usb_serial_rx_buffer(0,&cookie,&capacity));
    assert(ss_usb_serial_rx_complete(0,cookie,7,true));
    assert(field("diag/usb-serial-0","received").value==7);
    ss_usb_serial_detach(0);
    assert(field("diag/usb-serial-0","dropped").value==7 && !field("diag/usb-serial-0","attached").value);
    assert(ss_usb_serial_attach(0,8,64,false) && field("diag/usb-serial-0","generation").value==8);
    assert(!field("rt/partition","active").value && field("rt/partition","l3_ways_bulk").value==16);
    assert(!field("rt/class/quiet-a55","wake_mean_ns").present && !field("rt/class/quiet-a55","wake_max_ns").present);
    assert(field("rt/class/streaming-a55","wake_mean_ns").value==30000 && field("rt/class/streaming-a55","wake_max_ns").value==37000);
    assert(field("rt/class/service","wake_mean_ns").value==137000 && field("rt/class/service","wake_max_ns").value==244800);
    dram_restore_word=0;
    assert(field("diag/dram-restore","outcome").value==0 && !field("diag/dram-restore","detail").present);
    assert(field("diag/dram-restore","raw").value==0);
    dram_restore_word=a733_card_ddr_decision(A733_CARD_DDR_OUTCOME_RESTORED,A733_CARD_DDR_STEP_NONE,2);
    assert(field("diag/dram-restore","outcome").value==1 && field("diag/dram-restore","step").value==0);
    assert(field("diag/dram-restore","detail").value==2 && field("diag/dram-restore","raw").value==dram_restore_word);
    dram_restore_word=a733_card_ddr_decision(A733_CARD_DDR_OUTCOME_DECLINED,A733_CARD_DDR_STEP_CAPACITY,A733_CARD_DDR_CAP_CNTFRQ);
    assert(field("diag/dram-restore","outcome").value==2 && field("diag/dram-restore","step").value==4);
    assert(field("diag/dram-restore","detail").value==2 && field("diag/dram-restore","raw").value==dram_restore_word);
    dram_restore_word=a733_card_ddr_decision(A733_CARD_DDR_OUTCOME_DECLINED,A733_CARD_DDR_STEP_RECORD,
                                             (A733_CARD_DDR_REC_MAGIC<<8)|6u);
    assert(field("diag/dram-restore","outcome").value==2 && field("diag/dram-restore","step").value==6);
    assert(field("diag/dram-restore","detail").value==0x1106 && field("diag/dram-restore","raw").value==dram_restore_word);
    /* diag/boot-timeline: a zero field stays unpopulated (not 0); a full card timeline reports every tick and the SD mode. */
    static const char *const names[]={"gate_ticks","dram_enter_ticks","dram_ready_ticks","stage2_start_ticks",
        "stage2_header_ticks","stage2_hash_ticks","stage2_handoff_ticks","os_start_ticks","os_ready_ticks",
        "stage2_read_bytes","sd_mode","sd_clock_hz","slot","generation"};
    boot_timeline_fixture=(struct a733_boot_timeline){0};
    for(unsigned i=0;i<sizeof names/sizeof names[0];++i) assert(!field("diag/boot-timeline",names[i]).present);
    boot_timeline_fixture=(struct a733_boot_timeline){.os_start_ticks=190609946u,.os_ready_ticks=191832000u};
    assert(!field("diag/boot-timeline","gate_ticks").present && !field("diag/boot-timeline","stage2_start_ticks").present);
    assert(field("diag/boot-timeline","os_start_ticks").value==190609946u);
    assert(field("diag/boot-timeline","os_ready_ticks").value==191832000u);
    boot_timeline_fixture=(struct a733_boot_timeline){
        .sd_timing=1u, .gate_ticks=9888000u, .dram_enter_ticks=17544000u, .dram_ready_ticks=21648000u,
        .stage2_start_ticks=29592000u, .stage2_header_ticks=29784000u, .stage2_hash_ticks=29280000u,
        .stage2_handoff_ticks=147000000u, .os_start_ticks=190608000u, .os_ready_ticks=191832000u,
        .stage2_read_bytes=10496000u, .sd_clock_hz=50000000u, .slot=1, .generation=UINT64_C(0x100000002)
    };
    const uint64_t expect[]={9888000u,17544000u,21648000u,29592000u,29784000u,29280000u,147000000u,190608000u,
        191832000u,10496000u,1u,50000000u,1,UINT64_C(0x100000002)};
    for(unsigned i=0;i<sizeof names/sizeof names[0];++i) assert(field("diag/boot-timeline",names[i]).value==expect[i]);
    assert(!field("diag/boot-timeline","app_main_ticks").present);
    assert(!field("diag/boot-timeline","app_finished").present);
    main_ticks=191840000u;
    assert(field("diag/boot-timeline","app_main_ticks").value==main_ticks);
    struct ss_obs_cell completion=field("diag/boot-timeline","app_finished");
    assert(completion.present && !completion.value);
    finished=1;
    assert(field("diag/boot-timeline","app_finished").value==1);
    boot_timeline_fixture.slot=0;
    assert(field("diag/boot-timeline","slot").present && field("diag/boot-timeline","slot").value==0);
    boot_timeline_fixture.sd_timing=9u;
    assert(field("diag/boot-timeline","sd_mode").value==4u); /* "unknown" */
    /* The four words of the stalled worker on 3-1, with a modeled gate timestamp. */
    uint32_t rtc[] = {
        [SUNSTONE_CRUMB_FAULT/4]=0xfa0b0400, [SUNSTONE_CRUMB_ESR/4]=0x53541000,
        [SUNSTONE_CRUMB_ELR/4]=0x86000201, [SUNSTONE_CRUMB_FAR/4]=2
    };
    assert(!board_read_retained_stop(0x5c0d0801,rtc)); /* Bench tag. */
    assert(!board_read_retained_stop(0xb1000001,rtc)); /* Held in FEL. */
    boot_timeline_fixture.retained_stop=board_read_retained_stop(0xb0000001,rtc);
    memset(rtc,0,sizeof rtc); /* The OS clears the RTC words before the shell starts. */
    view_row("info","diag/boot-timeline","retained_stop=worker-overdue retained_task=application "
             "retained_age_ms=513 ms retained_worker_token=2");
    boot_timeline_fixture.retained_stop=UINT64_C(0x8600020100000000); /* Missing token. */
    assert(!field("diag/boot-timeline","retained_stop").present);
    boot_timeline_fixture.retained_stop=UINT64_C(0x4900020100000002); /* FAR holds radio state. */
    assert(!field("diag/boot-timeline","retained_worker_token").present);
    return 0;
}
