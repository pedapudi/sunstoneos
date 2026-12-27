/* High and low performance modes in the integrated OS image
 * (docs/designs/performance-modes.md). The thermal task, which owns the CPU
 * clock driver, runs the switch engine (drivers/power/a733_perf_mode.c): the
 * boot switch, then the commands that USB0 operation 8 posts. This file is
 * the engine's owner: CPU domain requests through the driver, the NPU's
 * retune through its bootstrap task, and the readback of every block. The
 * GPU changes run through its existing privileged worker. */
#include "os.h"
#include "perf.h"
#include "board.h"
#include "a733_cpu_clock.h"
#include "a733_mmio.h"
#include "a733_perf_mode.h"
#include "sunstone_deadline.h"
#include <stdatomic.h>
#include <string.h>
#include "npu.h"
/* The service runs on a chip whose speed bin has performance modes (os_cpu_perf_modes, apps/os/cpu.c); its boot mode
 * is the high one, the bin's top operating points. */
int os_perf_enabled(void){return os_cpu_perf_modes();}
unsigned os_perf_boot_mode(void){return os_perf_enabled()?A733_PERF_HIGH:0;}
__attribute__((used,retain)) const uint32_t os_perf_usb_operation=OS_PERF_OP;

#define CCU UINT32_C(0x02002000)
/* The boot switch waits at most this long for NORMAL with every sensor read,
 * inside the recognizer's 1 s wait for os_cpu_clock_ready. */
#define BOOT_WAIT_US 500000u
enum { BOOT_WAIT, BOOT_READ, BOOT_SWITCH, SERVE };
/* PMIC rails of the readback, in snapshot order. */
static const enum a733_rail rails[4]={A733_RAIL_DCDC5,A733_RAIL_DCDC3,A733_RAIL_DCDC4,A733_RAIL_DCDC2};
static struct {
    struct a733_perf engine;
    struct a733_cpu_clock *cpu;
    const struct a733_thermal_policy *policy;
    unsigned phase, initialized, failed, thermal_level, cancelled, cpu_busy;
    uint64_t boot_until;
    /* The CPU request in flight: started by the engine, finished by a burst. */
    unsigned cpu_started, cpu_pending, cpu_done, cpu_result;
    /* One readback pass: the register words, then one snapshot per rail
     * under a separate shared lease per snapshot. */
    struct a733_cpu_clock_report report;
    uint32_t ref, peri0, pll_gpu, gpu_clock, pll_npu, npu_clock;
    unsigned words_ok, stopped, requested, snapshot_ok, read_done, gpu_read;
    enum a733_perf_status read_status;
    uint32_t rail_mv[4];
    struct a733_rail_token rail;
    struct a733_pmic_request request;
    unsigned npu_sequence;
    uint32_t number;     /* The command running; 0 for the boot switch. */
    uint32_t accepted, completed;
    /* For the failure record (os_perf_fault_word): the statement that set failed first, the last PMIC and rail ledger
     * answers and the rail of the last snapshot. */
    unsigned fail_point, last_pmic, last_rail, last_index;
} perf;
/* USB0's command: number<<32 | command<<12 | selection; 0 when empty. */
static atomic_uint_fast64_t mailbox;
#define MAILBOX_CLOSED UINT64_C(1) /* No command number. */
int os_perf_busy(void)
{
    return perf.phase!=SERVE || perf.engine.phase!=0 || atomic_load_explicit(&mailbox,memory_order_acquire)!=0;
}
/* The report, written by the thermal task under report_sequence (odd while
 * writing) and copied by USB0. Words are atomics, so a racing copy is
 * defined; the sequence detects it. */
static _Atomic uint32_t report[OS_PERF_REPORT_BYTES/4];
static atomic_uint report_sequence;

static int now(void *v,uint64_t *t){return v==&perf && a733_counter_clock_now(&providers.shared.counter,t);}
/* The failure points that os_perf_fault_word names (bits 27:24). */
enum { FAIL_NONE, FAIL_TIME, FAIL_RESULT_LATE, FAIL_RESULT, FAIL_REAP, FAIL_RELEASE, FAIL_NPU, FAIL_NPU_LATE, FAIL_GPU };
static enum a733_perf_status failed_at(unsigned point)
{
    if(!perf.failed)perf.fail_point=point;
    perf.failed=1;return A733_PERF_FAILED;
}
static int read_cpu(void *v,uintptr_t a,uint32_t *out)
{(void)v;if(!a733_cpu_clock_address(a,0))return 0;*out=a733_mmio_read32(a);return 1;}
/* CCU words of the readback; the thermal start checked the CCU page's
 * mapping. Reads have no side effects. */
static uint32_t ccu(uint32_t offset){return a733_mmio_read32(CCU+offset);}
static void read_words(void)
{
    perf.words_ok=a733_cpu_clock_report(read_cpu,0,&perf.report);
    perf.ref=ccu(0x000);perf.peri0=ccu(0x0a0);perf.pll_gpu=ccu(0x0e0);perf.gpu_clock=ccu(0xb20);
    perf.pll_npu=ccu(0x2a0);perf.npu_clock=ccu(0xb00);
}
static enum a733_perf_status map(int r)
{
    switch(r) {
    case A733_CPU_CLOCK_COMPLETE:return A733_PERF_DONE;
    case A733_CPU_CLOCK_REFUSED:return A733_PERF_REFUSED;
    case A733_CPU_CLOCK_EXPIRED:return A733_PERF_EXPIRED;
    default:return A733_PERF_FAILED;
    }
}
/* One PMIC snapshot of rails[i] under the pass's shared lease. A provider
 * fault leaves the request outstanding and ends the service. */
static enum a733_perf_status snapshot(unsigned i,uint64_t deadline)
{
    uint64_t t;
    if(perf.failed)return A733_PERF_FAILED;
    if(!now(&perf,&t))return failed_at(FAIL_TIME);
    perf.last_index=i;
    const uint64_t owner=perf.cpu->config.owner;
    if(!perf.rail.id) {
        if(t>=deadline)return A733_PERF_REFUSED;
        const a733_rail_mask_t shared=A733_RAIL_BIT(rails[i]);
        enum a733_rail_result r=a733_rail_acquire(&providers.shared.rails,owner,shared,0,deadline,&perf.rail);
        perf.last_rail=r;
        if(r==A733_RAIL_BUSY)return A733_PERF_PENDING;
        if(r!=A733_RAIL_PENDING){perf.rail=(struct a733_rail_token){0};return A733_PERF_REFUSED;}
    }
    if(!perf.requested) {
        if(t>=deadline)return A733_PERF_REFUSED;
        enum a733_pmic_status s=a733_pmic_submit(&providers.shared.pmic,owner,&perf.rail,rails[i],deadline,&perf.request);
        perf.last_pmic=s;
        if(s==A733_PMIC_BUSY)return A733_PERF_PENDING;
        if(s!=A733_PMIC_PENDING || !perf.request.id)return A733_PERF_REFUSED;
        perf.requested=1;
    }
    if(perf.requested==1) {
        struct a733_pmic_snapshot shot={0};
        enum a733_pmic_status s=a733_pmic_result(&providers.shared.pmic,&perf.request,&shot);
        perf.last_pmic=s;
        if(s==A733_PMIC_PENDING || s==A733_PMIC_BUSY) {
            if(t<deadline)return A733_PERF_PENDING;
            return failed_at(FAIL_RESULT_LATE);
        }
        if(s!=A733_PMIC_COMPLETE && s!=A733_PMIC_EXPIRED)return failed_at(FAIL_RESULT);
        perf.snapshot_ok=s==A733_PMIC_COMPLETE && shot.rail==rails[i] && shot.enabled && shot.decoded;
        if(perf.snapshot_ok)perf.rail_mv[i]=shot.programmed_uv/1000u;
        perf.requested=2;
    }
    /* Reaping may contend after completion. Keep the result and original
     * deadline; do not submit the same snapshot again. */
    enum a733_pmic_status s=a733_pmic_reap(&providers.shared.pmic,&perf.request);
    perf.last_pmic=s;
    if(s==A733_PMIC_BUSY && t<deadline)return A733_PERF_PENDING;
    if(s!=A733_PMIC_COMPLETE)return failed_at(FAIL_REAP);
    perf.requested=0;perf.request=(struct a733_pmic_request){0};
    return perf.snapshot_ok ? A733_PERF_DONE : A733_PERF_REFUSED;
}
/* Returning the lease writes no register and is due also when the read was late, so it has no deadline. */
static enum a733_perf_status release_rail(void)
{
    if(!perf.rail.id)return A733_PERF_DONE;
    if(perf.requested)return A733_PERF_FAILED;
    enum a733_rail_result r=a733_rail_release(&providers.shared.rails,&perf.rail,OS_NO_DEADLINE_US);
    perf.last_rail=r;
    if(r==A733_RAIL_READY){perf.rail=(struct a733_rail_token){0};return A733_PERF_DONE;}
    return r==A733_RAIL_BUSY ? A733_PERF_PENDING : failed_at(FAIL_RELEASE);
}
static enum a733_perf_status read_block(enum a733_perf_block b,uint64_t deadline,int start,struct a733_perf_point *out)
{
    if(perf.failed)return A733_PERF_FAILED;
#ifndef SUNSTONE_OMIT_GPU
    /* OPEN may publish ownership while a direct DCDC4 snapshot is
     * outstanding. Finish with the provider that accepted the read. */
    if(b==A733_PERF_GPU && start)perf.gpu_read=os_gpu_perf_owner();
    if(b==A733_PERF_GPU && perf.gpu_read) {
        if(start && (perf.cancelled || perf.cpu_busy || a733_thermal_policy_level(perf.policy)!=A733_THERMAL_NORMAL))
            return A733_PERF_REFUSED;
        enum a733_perf_status r=os_gpu_perf_action(A733_PERF_READ,0,deadline,start,out);
        if(r==A733_PERF_FAILED)(void)failed_at(FAIL_GPU);
        return r;
    }
#endif
    /* A thermal transition invalidates the entire pass. Finish only an
     * outstanding provider request; its token cannot be abandoned. */
    if((perf.cancelled || perf.cpu_busy || a733_thermal_policy_level(perf.policy)!=A733_THERMAL_NORMAL) && !perf.requested) {
        enum a733_perf_status r=release_rail();
        return r==A733_PERF_DONE ? A733_PERF_REFUSED : r;
    }
    /* CPU-L opens the pass: the words, then DCDC5, which the DSU shares. */
    if(b==A733_PERF_CPU_L && start){read_words();perf.rail_mv[0]=perf.rail_mv[1]=perf.rail_mv[2]=perf.rail_mv[3]=0;perf.stopped=0;}
    static const int rail_of[A733_PERF_BLOCKS]={0,1,-1,2,3};
#ifndef SUNSTONE_OMIT_GPU
    if(b==A733_PERF_GPU && !start && !perf.rail.id && os_gpu_perf_owner())return A733_PERF_REFUSED;
#endif
    if(start)perf.read_done=0;
    if(!perf.read_done) {
        perf.read_status=rail_of[b]>=0 ? snapshot((unsigned)rail_of[b],deadline) : A733_PERF_DONE;
        if(perf.read_status==A733_PERF_PENDING)return A733_PERF_PENDING;
        perf.read_done=1;
    }
    enum a733_perf_status st=perf.read_status;
    if(perf.requested)return A733_PERF_FAILED;
    enum a733_perf_status released=release_rail();
    if(released!=A733_PERF_DONE)return released;
    if(perf.failed)return A733_PERF_FAILED;
    if(perf.cancelled || perf.cpu_busy)return A733_PERF_REFUSED;
#ifndef SUNSTONE_OMIT_GPU
    if(b==A733_PERF_GPU && os_gpu_perf_owner())return A733_PERF_REFUSED;
#endif
    const uint32_t mv=perf.rail_mv[b==A733_PERF_DSU ? 0 : (unsigned)rail_of[b]];
    if(st!=A733_PERF_DONE || !perf.words_ok || !mv)return st==A733_PERF_DONE ? A733_PERF_REFUSED : st;
    uint32_t mhz=0;unsigned stopped=0;
    if(b<=A733_PERF_DSU) {
        const struct a733_cpu_clock_domain *d=&perf.report.domain[b==A733_PERF_CPU_L ? A733_CPU_LITTLE :
            b==A733_PERF_CPU_B ? A733_CPU_BIG : A733_CPU_DSU];
        if(!d->decoded)return A733_PERF_REFUSED;
        mhz=(uint32_t)(d->hz/1000000u);
    } else if(b==A733_PERF_GPU ? !a733_perf_gpu_mhz(perf.report.oscillator,perf.ref,perf.peri0,perf.pll_gpu,perf.gpu_clock,&mhz,&stopped) :
              !a733_perf_npu_mhz(perf.report.oscillator,perf.ref,perf.pll_npu,perf.npu_clock,&mhz,&stopped))
        return A733_PERF_REFUSED;
    if(stopped)perf.stopped|=A733_PERF_BIT(b);
    *out=(struct a733_perf_point){mhz,mv};
    return A733_PERF_DONE;
}
static enum a733_perf_status act(void *v,enum a733_perf_action a,enum a733_perf_block b,uint32_t value,
    uint64_t deadline,int start,struct a733_perf_point *out)
{
    if(v!=&perf)return A733_PERF_FAILED;
    uint64_t t;
    /* A running CPU or NPU request resolves under its own bound. All new
     * writes stop after a thermal interruption, even if NORMAL has returned. */
    if((perf.cancelled || a733_thermal_policy_level(perf.policy)!=A733_THERMAL_NORMAL) &&
       ((a==A733_PERF_HOLD && start) || ((a==A733_PERF_RATE || a==A733_PERF_VOLTAGE) && start) ||
        (a==A733_PERF_CHANGE_CPU && (start || !perf.cpu_started))))return A733_PERF_REFUSED;
#ifndef SUNSTONE_OMIT_GPU
    if(b==A733_PERF_GPU && a!=A733_PERF_READ) {
        enum a733_perf_status r=os_gpu_perf_action(a,value,deadline,start,out);
        if(r==A733_PERF_FAILED)(void)failed_at(FAIL_GPU);
        return r;
    }
#endif
    switch(a) {
    case A733_PERF_READ:return read_block(b,deadline,start,out);
    case A733_PERF_CHANGE_CPU: {
        if(start)perf.cpu_started=perf.cpu_pending=perf.cpu_done=0;
        if(!perf.cpu_started) {
            /* A thermal transition in progress answers BUSY: retry. */
            if(!now(&perf,&t))return A733_PERF_FAILED;
            if(t>=deadline)return A733_PERF_EXPIRED;
            const enum a733_cpu_domain d=b==A733_PERF_CPU_L ? A733_CPU_LITTLE : b==A733_PERF_CPU_B ? A733_CPU_BIG : A733_CPU_DSU;
            enum a733_cpu_clock_status r=a733_cpu_clock_request(perf.cpu,d,value,deadline);
            if(r==A733_CPU_CLOCK_BUSY)return A733_PERF_PENDING;
            if(r!=A733_CPU_CLOCK_PENDING)return map(r);
            perf.cpu_started=perf.cpu_pending=1;
            return A733_PERF_PENDING;
        }
        return perf.cpu_done ? map((int)perf.cpu_result) : A733_PERF_PENDING;
    }
#ifndef SUNSTONE_OMIT_NPU
    case A733_PERF_HOLD:
        /* The NPU changes only once it has stopped. */
        if(b!=A733_PERF_NPU || !os_npu_perf_ready())return A733_PERF_REFUSED;
        if(os_npu_perf_stopped())return A733_PERF_DONE;
        if(!now(&perf,&t))return A733_PERF_FAILED;
        return t>=deadline ? A733_PERF_EXPIRED : A733_PERF_PENDING;
    case A733_PERF_RATE:
        if(b!=A733_PERF_NPU)return A733_PERF_REFUSED;
        if(start) {
            perf.npu_sequence=perf.npu_sequence%0xffffu+1u;
            if(!os_npu_perf_retune(value,perf.npu_sequence,deadline))return A733_PERF_REFUSED;
        }
        switch(os_npu_perf_answer(perf.npu_sequence)) {
        case 1:return A733_PERF_DONE;
        case 2:return A733_PERF_REFUSED;
        case 3:return failed_at(FAIL_NPU);
        default:
            /* The bootstrap answers within its bounded retune; past the
             * deadline the NPU's state is not known. */
            if(!now(&perf,&t))return failed_at(FAIL_TIME);
            return t<deadline ? A733_PERF_PENDING : failed_at(FAIL_NPU_LATE);
        }
    case A733_PERF_RELEASE:return A733_PERF_DONE; /* The stopped NPU stays stopped. */
#endif
    default:return A733_PERF_REFUSED;
    }
}
static enum a733_perf_reason admit(void *v,unsigned blocks)
{
    if(v!=&perf || perf.failed || perf.cpu_busy)return A733_PERF_NOT_READY;
    if(a733_thermal_policy_level(perf.policy)!=A733_THERMAL_NORMAL || a733_thermal_policy_seen(perf.policy)!=31)
        return A733_PERF_THERMAL;
    (void)blocks;
#ifndef SUNSTONE_OMIT_NPU
    if((blocks&A733_PERF_BIT(A733_PERF_NPU)) && !os_npu_perf_ready())return A733_PERF_NOT_READY;
#endif
#ifndef SUNSTONE_OMIT_GPU
    if((blocks&A733_PERF_BIT(A733_PERF_GPU)) && !os_gpu_perf_ready())return A733_PERF_NOT_READY;
#endif
    return A733_PERF_OK;
}
static const struct a733_perf_ops ops={now,admit,act};

static void put(unsigned word,uint32_t value){atomic_store_explicit(&report[word],value,memory_order_relaxed);}
static void publish(int terminal)
{
    const struct a733_perf_record *r=&perf.engine.record;
    const unsigned s=atomic_load_explicit(&report_sequence,memory_order_relaxed)+1u;
    atomic_store_explicit(&report_sequence,s,memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    const struct os_perf_report head={OS_PERF_REPORT_MAGIC,1,OS_PERF_REPORT_BYTES,0,0,0,0,0,
        perf.accepted,perf.completed,terminal || perf.engine.phase!=0 || perf.phase!=SERVE,r->command,r->result,r->reason,
        r->failed_block,os_perf_boot_mode(),r->mode,perf.engine.entry ? perf.engine.entry->name : 0u,
        0,r->owned,r->read_ok,perf.stopped,{{0}},r->blocks,r->mode_requested,
        (uint32_t)(r->finished_us>r->started_us ? r->finished_us-r->started_us : 0),0};
    uint32_t words[OS_PERF_REPORT_BYTES/4];
    memcpy(words,&head,sizeof(words));
    struct os_perf_block *block=(struct os_perf_block *)&words[24];
    for(unsigned b=0;b<A733_PERF_BLOCKS;++b)
        block[b]=(struct os_perf_block){r->target[b].mhz,r->target[b].mv,r->read[b].mhz,r->read[b].mv};
    /* The USB0 task fills the sequence, boot identity and answer words itself. */
    for(unsigned i=10;i<OS_PERF_REPORT_BYTES/4;++i)put(i,words[i]);
    put(0,words[0]);put(1,words[1]);put(2,words[2]);
    atomic_store_explicit(&report_sequence,s+1u,memory_order_release);
}
/* USB0 can still be live. Close the slot even to a sender that copied an idle
 * report before the fault. An earlier post must never count as completed. */
static int terminal_fault(void)
{
    atomic_store_explicit(&mailbox,MAILBOX_CLOSED,memory_order_release);
    perf.engine.record.read_ok=0;perf.engine.record.mode=A733_PERF_UNKNOWN;
    perf.engine.record.result=A733_PERF_RESULT_STOPPED;perf.engine.record.reason=A733_PERF_STEP_FAILED;
    publish(1);
    /* The GPU and NPU workers own separate supplies. A failed direct
     * snapshot, CPU action or shared provider still stops the CPU owner. */
    if((perf.fail_point==FAIL_GPU || perf.fail_point==FAIL_NPU || perf.fail_point==FAIL_NPU_LATE) &&
       !perf.cpu_pending && !perf.requested && !perf.rail.id &&
       a733_power_authority_admits(&providers.shared.rails.authority,A733_POWER_PMIC_TRANSFER))
        return OS_PERF_ACCEL_FAULT;
    return OS_PERF_CLOCK_FAULT;
}
static unsigned cpu_owned(void)
{
    /* The clusters are the clock driver's to change on a binned chip (a733_cpu_clock_request). */
    return perf.cpu->report.binned ? A733_PERF_BIT(A733_PERF_CPU_L)|A733_PERF_BIT(A733_PERF_CPU_B) : 0u;
}
int os_perf_step(struct a733_cpu_clock *cpu,const struct a733_thermal_policy *policy,int burst)
{
    uint64_t t;
    if(!perf.initialized) {
        if(!cpu || !policy || !now(&perf,&t))return 1;
        perf.cpu=cpu;perf.policy=policy;perf.initialized=1;perf.boot_until=t+BOOT_WAIT_US;
        perf.thermal_level=a733_thermal_policy_level(policy);
        /* Linked accelerators start at the boot rate on open. Until then admit() refuses a switch. */
        unsigned owned=cpu_owned();
#ifndef SUNSTONE_OMIT_NPU
        owned|=A733_PERF_BIT(A733_PERF_NPU);
#endif
#ifndef SUNSTONE_OMIT_GPU
        owned|=A733_PERF_BIT(A733_PERF_GPU);
#endif
        /* A bin without an entry still reads back; every switch is refused. */
        (void)a733_perf_init(&perf.engine,cpu->report.sid_word,owned,&ops,&perf);
    }
    const unsigned level=a733_thermal_policy_level(policy);
    /* A closing driver counts as busy for good: a readback pass then releases its shared rail lease at once and
     * admission refuses every command, so the close's exclusive rail lease is never held off by this service. */
    perf.cpu_busy=cpu->closing || burst==A733_CPU_CLOCK_PENDING || burst==A733_CPU_CLOCK_BUSY;
    if(burst==A733_CPU_CLOCK_RETAINED || burst==A733_CPU_CLOCK_INVALID)return terminal_fault();
    if((level!=perf.thermal_level || (!perf.cpu_pending && burst!=A733_CPU_CLOCK_READY)) &&
       (perf.engine.record.read_ok || (perf.engine.phase && !perf.cancelled))) {
        perf.engine.record.read_ok=0;perf.engine.record.mode=A733_PERF_UNKNOWN;
        if(perf.engine.phase)perf.cancelled=1;
        publish(0);
    }
    perf.thermal_level=level;
    /* A terminal driver result belongs to the engine only when its own
     * request started the transition. */
    if(perf.cpu_pending && burst!=A733_CPU_CLOCK_PENDING && burst!=A733_CPU_CLOCK_READY && burst!=A733_CPU_CLOCK_BUSY) {
        perf.cpu_pending=0;perf.cpu_done=1;perf.cpu_result=(unsigned)burst;
    }
    unsigned changed=0,taken=0;
    if(perf.engine.phase==0) {
        if(perf.phase==BOOT_WAIT) {
            if(!now(&perf,&t))return 1;
            if(admit(&perf,A733_PERF_CPU)==A733_PERF_OK){perf.phase=BOOT_READ;(void)a733_perf_request(&perf.engine,A733_PERF_COMMAND_READ,0,0);}
            else if(t>=perf.boot_until){perf.phase=SERVE;publish(0);return 1;}
            else return 0;
        } else if(perf.phase==BOOT_READ) {
            perf.phase=BOOT_SWITCH;
            (void)a733_perf_request(&perf.engine,A733_PERF_COMMAND_SWITCH,(enum a733_perf_mode)os_perf_boot_mode(),
                cpu_owned());
            changed=1;
        } else if(perf.phase==BOOT_SWITCH) {
            perf.phase=SERVE;publish(0);return 1;
        } else {
            const uint64_t word=atomic_load_explicit(&mailbox,memory_order_acquire);
            if(!word)return 1;
            if(word==MAILBOX_CLOSED)return -1;
            perf.number=(uint32_t)(word>>32);perf.accepted=perf.number;
            const unsigned command=(unsigned)(word>>12)&15u,selection=(unsigned)word&0xfffu;
            if(command==OS_PERF_READ)perf.cancelled=0;
            (void)a733_perf_request(&perf.engine,command==OS_PERF_READ ? A733_PERF_COMMAND_READ : A733_PERF_COMMAND_SWITCH,
                command==OS_PERF_READ ? A733_PERF_UNKNOWN : (enum a733_perf_mode)(selection>>8&3u),
                command==OS_PERF_READ ? 0u : selection&A733_PERF_ALL);
            taken=1;changed=1;
        }
    }
    if(perf.engine.phase!=0) {
        (void)a733_perf_step(&perf.engine);
        changed=1;
    }
    if(perf.engine.phase==0 && perf.cancelled) {
        perf.engine.record.read_ok=0;perf.engine.record.mode=A733_PERF_UNKNOWN;
        perf.engine.record.result=A733_PERF_RESULT_STOPPED;perf.engine.record.reason=A733_PERF_THERMAL;
        perf.cancelled=0;changed=1;
    }
    if(perf.failed || perf.engine.retained)return terminal_fault();
    if(perf.engine.phase==0 && perf.phase==SERVE && perf.number && perf.completed!=perf.number){perf.completed=perf.number;changed=1;}
    if(changed)publish(0);
    /* After the publication that shows the command, so USB0 answers busy
     * rather than queueing a second one. */
    if(taken)atomic_store_explicit(&mailbox,0,memory_order_release);
    return perf.phase==SERVE;
}
uint32_t os_perf_fault_word(int burst)
{
    return UINT32_C(1)<<31|(uint32_t)(burst&7)|(uint32_t)!!perf.failed<<3|(perf.engine.retained&31u)<<4|
        (perf.engine.record.failed_block&7u)<<9|(perf.requested&3u)<<12|(perf.phase&3u)<<14|(perf.engine.phase&3u)<<16|
        (perf.last_pmic&7u)<<18|(perf.last_rail&7u)<<21|(perf.fail_point&15u)<<24|(perf.last_index&3u)<<28|
        (uint32_t)!!perf.cpu_busy<<30;
}
/* USB0 task. A stable copy of the publication, then this request's answer. */
void os_perf_usb(unsigned command,uint32_t selection,uint64_t epoch,uint8_t out[OS_PERF_REPORT_BYTES])
{
    static uint32_t next=1; /* USB0's command numbers. */
    uint32_t words[OS_PERF_REPORT_BYTES/4]={0};
    unsigned stable=0;
    for(unsigned attempt=0;attempt<4 && !stable;++attempt) {
        const unsigned s=atomic_load_explicit(&report_sequence,memory_order_acquire);
        if(s&1u)continue;
        for(unsigned i=0;i<OS_PERF_REPORT_BYTES/4;++i)words[i]=atomic_load_explicit(&report[i],memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        stable=s && atomic_load_explicit(&report_sequence,memory_order_relaxed)==s;
        words[3]=s;
    }
    struct os_perf_report *r=(struct os_perf_report *)words;
    if(!stable)memset(words,0,sizeof(words));
    r->magic=OS_PERF_REPORT_MAGIC;r->version=1;r->bytes=OS_PERF_REPORT_BYTES;
    r->epoch=os_boot()->epoch;r->generation=os_boot()->generation;
    r->answer=OS_PERF_ANSWER_REPORT;r->number=0;
    if(command!=OS_PERF_REPORT) {
        uint64_t empty=0;
        if(command==OS_PERF_SWITCH && epoch!=os_boot()->epoch)r->answer=OS_PERF_ANSWER_STALE;
        else if(!stable || r->state ||
                !atomic_compare_exchange_strong_explicit(&mailbox,&empty,(uint64_t)next<<32|command<<12|selection,
                    memory_order_acq_rel,memory_order_acquire))r->answer=OS_PERF_ANSWER_BUSY;
        else {
            r->answer=OS_PERF_ANSWER_ACCEPTED;r->number=next++;if(!next)next=1;
            xTaskNotifyGive(os_thermal_task_handle());
        }
    } else if(!stable)r->answer=OS_PERF_ANSWER_BUSY;
    memcpy(out,words,OS_PERF_REPORT_BYTES);
}
