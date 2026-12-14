/* Board description of the virtual eight-core OS board.
 *
 * The board stands in for what runs before the OS on the A733 and for the
 * hardware the OS image cannot find in QEMU:
 *
 *   - the bench launcher and the EL3 admission: it stamps the runner's bench
 *     contract as apps/os/bench-launch.c does (the arming time, the startup
 *     and watchdog deadlines, the watchdog words and the magic), arms the
 *     four-second watchdog, admits the contract with the OS's own admission
 *     (apps/os/admission.c), writes the boot record (os_boot_prepare) and
 *     hands the OS the runtime record that the EL3 monitor publishes
 *     (a733_cached_runtime). The contract's volume is the FAT32 image the
 *     check loads into DRAM, which the storage service mounts;
 *   - the register-level providers (mmio.c): thermal sensors with scripted
 *     temperatures and timing, the S_TWI0 controller and the PMIC;
 *   - a fixed-state USB device transport;
 *   - the breadcrumb records of the returning images, which name the first
 *     board failure, and the end of the run (semihosting).
 *
 * The OS source runs unmodified; this file only supplies what it calls. */
#include "FreeRTOS.h"
#include "sunstone_stack_callbacks.h"
#include "task.h"
#include "platform.h"
#include <string.h>
#include <stdatomic.h>
#include "qemu_os.h"
#include "sunstone_deadline.h"
#include "sunstone_task_capacity.h"
#include "a733_rt_partition.h"
#include "cached.h"
#include "sunstone_crumb.h"
#include "../../apps/os/os-boot.h"
int os_boot_prepare(const struct a733_smp_contract *c);   /* apps/os/admission.c, declared by apps/os/boot.patch */
#include "../../apps/board/application.h"
#include "../../apps/os/os.h"
#include "../../apps/os/application.h"
#include "../../apps/os/os-task.h"
#include "../../apps/os/cpu-return-el0.h"
TaskHandle_t os_application_main_task(void);
int os_storage_mounted(void);
uint64_t os_sd_owner_entry_ttbr(void) __attribute__((weak));
extern uint64_t os_space_kernel_ttbr;
TaskHandle_t os_sd_owner_task(void) __attribute__((weak));
uint32_t os_sd_owner_cores_served(void) __attribute__((weak));   /* only an image with the SD owner has one */
const uint64_t *os_large_tag(void);

void __real_vApplicationGetPassiveIdleTaskMemory(StaticTask_t **, StackType_t **, configSTACK_DEPTH_TYPE *, BaseType_t);

static int stack_writable(uintptr_t address)
{
    uint64_t saved, translation;
    __asm__ volatile("mrs %0, par_el1\n at s1e1w, %2\n isb\n mrs %1, par_el1\n msr par_el1, %0"
                     : "=&r"(saved), "=r"(translation) : "r"(address) : "memory");
    return !(translation & 1);
}

void __wrap_vApplicationGetPassiveIdleTaskMemory(StaticTask_t **tcb, StackType_t **stack,
                                                 configSTACK_DEPTH_TYPE *words, BaseType_t index)
{
    __real_vApplicationGetPassiveIdleTaskMemory(tcb, stack, words, index);
    const uintptr_t first = (uintptr_t)*stack;
    if (!first || !*words || (first & 4095) || !stack_writable(first) ||
        !stack_writable(first + *words * sizeof(StackType_t) - 1) || stack_writable(first - 1))
        platform_panic("passive idle stack guard", (unsigned)index);
}

/* Identity of the image. The contract names it and the admission refuses a
 * contract that does not (apps/os/admission.c). */
const unsigned char a733_smp_build_id[32] = {
    'q','e','m','u','-','o','s','-','b','o','a','r','d','-','v','1',
    0x53,0x75,0x6e,0x73,0x74,0x6f,0x6e,0x65,0x4f,0x53,0x01,0x02,0x03,0x04,0x05,0x06};
struct a733_cached_runtime a733_cached_runtime[8];

const struct qemu_os_scenario *qemu_os_scenario(void)
{
    const struct qemu_os_scenario *s = (const void *)(uintptr_t)QEMU_OS_SCENARIO_ADDRESS;
    if (s->magic != QEMU_OS_SCENARIO_MAGIC || s->version != QEMU_OS_SCENARIO_VERSION || s->bytes != sizeof(*s))
        platform_panic("scenario page missing", 0);
    return s;
}

/* ---- Console ------------------------------------------------------------ */
static atomic_flag console = ATOMIC_FLAG_INIT;
void qemu_os_log(const char *line)
{
    while (atomic_flag_test_and_set_explicit(&console, memory_order_acquire)) __asm__ volatile("yield");
    qemu_os_puts(line);
    atomic_flag_clear_explicit(&console, memory_order_release);
}
/* A line is built in the caller's buffer and written whole under the lock. */
struct line { char text[240]; unsigned used; };
static void put(struct line *l, const char *s) { while (*s && l->used < sizeof(l->text) - 2) l->text[l->used++] = *s++; }
static void put_dec(struct line *l, uint64_t v)
{
    char t[21]; unsigned i = sizeof(t);
    t[--i] = 0;
    do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(l, t + i);
}
static void put_hex(struct line *l, uint64_t v)
{
    char t[17]; unsigned i = 16;
    t[16] = 0;
    do { t[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    put(l, "0x"); put(l, t + i);
}
static void flush(struct line *l) { l->text[l->used++] = '\n'; l->text[l->used] = 0; qemu_os_log(l->text); l->used = 0; }
static uint64_t now_us(void) { return a733_smp_counter() / 24; }
/* EL0 tasks cannot read TPIDR_EL1; the port keeps the core in a register they can. */
static unsigned core_id(void) { return (unsigned)portGET_CORE_ID(); }

/* ---- Breadcrumbs and the end of the run --------------------------------- */
/* The first board failure is the record the board keeps in the RTC words
 * (include/sunstone_crumb.h). On the A733 a failure that closes the board
 * stops the watchdog's renewal and the board resets; here the record is
 * printed and the run ends once the board is closed, which is that reset. A
 * device fault leaves its record and the board open (apps/os/quiesce.c): the
 * OS runs on, and so does the run. Printed from the supervisor call, so one
 * core at a time and with the lock the other cores use. */
static atomic_uint failed;
static atomic_uint_fast64_t failed_at;
#define FAILURE_GRACE_US 60000u
static const char *const groups[] = {"NONE", "BOARD", "THERMAL", "CPU_RETURN", "APPLICATION", "CPU_CLOCK",
    "PMIC", "GPU", "CPU_RETAINED", "CPU_PLL", "NPU"};
void qemu_os_crumb(uint64_t stage, uint64_t value) { (void)stage; (void)value; }
void qemu_os_crumb_fail(uint64_t site, uint64_t value, uint64_t caller)
{
    /* A later failure is printed too, as LATER-FAILURE: on the A733 the EL1 vector lets a device failure that follows an
     * application failure replace the RTC words (apps/os/vectors.patch, .Lfail_second), so the host needs the sequence. */
    const int later = (int)atomic_exchange(&failed, 1);
    struct line l = {.used = 0};
    const unsigned group = (unsigned)(site >> 12) & 0xf;
    put(&l, later ? "LATER-FAILURE group=" : "FAILURE-RECORD group="); put(&l, group < sizeof(groups) / sizeof(*groups) ? groups[group] : "UNKNOWN");
    put(&l, " detail="); put_hex(&l, site & 0xfff);
    put(&l, " site="); put_hex(&l, site & 0xffffffffu);
    put(&l, " value="); put_hex(&l, value);
    put(&l, " caller="); put_hex(&l, caller);
    put(&l, " core="); put_dec(&l, core_id());
    put(&l, " t_us="); put_dec(&l, now_us());
    flush(&l);
    if (later) return;
    /* The board goes on until its watchdog resets it; the monitor ends the run
     * after a short interval, which lets a supervising task add its stop detail. */
    atomic_store(&failed_at, now_us() + 1);
}
int qemu_os_failed(void) { return atomic_load(&failed); }
/* The result word the EL1 vector stores beside the stop reason (SUNSTONE_CRUMB_RESULT_MAGIC); on the A733 only while
 * FAULT is clear, here only while no failure is recorded. */
void qemu_os_crumb_result(uint64_t word, uint64_t bytes)
{
    if (atomic_load(&failed)) return;
    struct line l = {.used = 0};
    put(&l, "RESULT-CRUMB word="); put_hex(&l, word & 0xffffffffu);
    put(&l, " bytes="); put_dec(&l, bytes & 0xffffffffu);
    put(&l, " core="); put_dec(&l, core_id());
    flush(&l);
}
/* The CPU return is not linked here, so no claim follows. The vector under test is
 * apps/os/cpu-return-el0.S: this function records what the OS image's function records
 * (apps/os/cpu-return.c) and suspends the task, which runs on the stack the vector gave it. */
_Noreturn void os_cpu_return_el0_fault(uint64_t esr, uint64_t far, uint64_t elr)
{
    /* With no claim, the OS's function fails the board (board_fail): one record, and the board closes. */
    board_fail_at(os_cpu_return_el0_site(esr), (uint32_t)os_cpu_return_el0_value(esr, far), (const void *)(uintptr_t)elr);
    for (;;) vTaskSuspend(NULL);
}

/* ---- Deadline owners ----------------------------------------------------- */
/* The check links every image with --wrap=sunstone_deadline_register, so each call of the OS's registration comes here.
 * A call from a task that holds no slot yet (its task-local pointer is empty) is that task's first; a refused first call
 * means the image's slots (OS_DEADLINE_OWNERS, apps/os/os-services.h) were too few. The run's end reports both counts. */
int __real_sunstone_deadline_register(void);
static atomic_uint deadline_tasks, deadline_refused;
int __wrap_sunstone_deadline_register(void)
{
    const int first = pvTaskGetThreadLocalStoragePointer(NULL, SUNSTONE_DEADLINE_TLS) == NULL;
    const int registered = __real_sunstone_deadline_register();
    if (first) atomic_fetch_add(registered ? &deadline_tasks : &deadline_refused, 1);
    return registered;
}
static void deadline_report(void)
{
    struct line l = {.used = 0};
    put(&l, "DEADLINE-OWNERS registered="); put_dec(&l, atomic_load(&deadline_tasks));
    put(&l, " refused="); put_dec(&l, atomic_load(&deadline_refused));
    flush(&l);
}
/* The monitor's ends of the run: the deadline-owner report, then the exit status. */
static _Noreturn void board_exit(unsigned status)
{
    deadline_report();
    platform_exit(status);
}

/* ---- Platform functions the OS image takes from the cached platform ----- */
int a733_smp_device_preparation_admitted(void)
{
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    return el == 4 && core_id() == 0 && xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED;
}
int a733_cpu_coherence_publish(uint64_t base, uint64_t bytes, uint64_t deadline)
{ (void)base; (void)bytes; (void)deadline; return 1; }
/* The virtual board has no cache to flush: it admits at EL1 and keeps the boot record in .bss (apps/os/admission.c). */
int a733_cpu_coherence_flush(uint64_t base, uint64_t bytes, uint64_t deadline)
{ (void)base; (void)bytes; (void)deadline; return 1; }

/* Shared peripheral interrupts: the interrupt controller of the A733 is not
 * here. The thermal sensor's interrupt is enabled and masked as a flag and
 * never fires; the sensors are read every 25 ms. */
#include "gicv3_spi.h"
static atomic_uint spi_enabled[1020 / 32 + 1];
int gicv3_spi_mask(const struct gicv3_spi *s)
{
    if (!s || s->intid < 32 || s->intid >= 1020) return 0;
    atomic_fetch_and(&spi_enabled[s->intid / 32], ~(1u << (s->intid % 32)));
    return 1;
}
int gicv3_spi_rearm(const struct gicv3_spi *s)
{
    if (!s || s->intid < 32 || s->intid >= 1020) return -1;
    atomic_fetch_or(&spi_enabled[s->intid / 32], 1u << (s->intid % 32));
    return 1;
}
int gicv3_spi_masked(const struct gicv3_spi *s)
{
    if (!s || s->intid < 32 || s->intid >= 1020) return -1;
    return atomic_load(&spi_enabled[s->intid / 32]) & (1u << (s->intid % 32)) ? -1 : 1;
}

/* ---- USB device transport ----------------------------------------------- */
/* The transport reports a fixed state: enumerated on the host, ready to carry
 * requests, a scenario-set delay after its task starts. It carries none. The real task
 * (apps/os/usb0.c) starts the controller, serves host requests and tells the
 * application that USB is ready; this one only tells it so. */
void board_usb0_task(void *unused)
{
    (void)unused;
    qemu_os_log("USB0-START\n");
    const uint64_t ready = now_us() + qemu_os_scenario()->usb_ready_us;
    while (now_us() < ready) vTaskDelay(1);
    /* A transport that hangs after it starts: it never tells the OS it is ready and never reports. */
    if (qemu_os_scenario()->fault == QEMU_OS_FAULT_USB_SILENT) for (;;) vTaskSuspend(NULL);
    os_application_usb_ready();
    const uint64_t stall = now_us() + 100000;
    for (;;) {
        BOARD_PROGRESS(BOARD_SERVICE_USB0);
        if (qemu_os_scenario()->fault == QEMU_OS_FAULT_USB_STALL && now_us() >= stall) for (;;) vTaskSuspend(NULL);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---- Application observation -------------------------------------------- */
static atomic_uint_fast64_t entered_at;
static atomic_uint entered;
void qemu_os_app_entry(const char *name)
{
    struct line l = {.used = 0};
    put(&l, "APP-MAIN name="); put(&l, name);
    put(&l, " core="); put_dec(&l, core_id());
    put(&l, " live="); put_dec(&l, (uint64_t)(int64_t)os_application_live() & 0xff);
    put(&l, " throttled="); put_dec(&l, (uint64_t)ss_throttled());
    put(&l, " t_us="); put_dec(&l, now_us());
    /* The volume's state when the application starts: 1 mounted, else the failed step (apps/os/storage.c). */
    put(&l, " storage="); put_dec(&l, (uint64_t)(int64_t)os_storage_mounted() & 0xffffffffu);
    put(&l, " stack="); put_hex(&l, (uintptr_t)&l);
    flush(&l);
    atomic_store(&entered_at, now_us());
    atomic_store(&entered, 1);
    /* A linger of one microsecond ends the run at the application's first instruction. */
    if (qemu_os_scenario()->entry_linger_us == 1) board_exit(0);
}
/* EL0 task of the board, not of the OS: it watches the run and ends it. */
static void monitor(void *unused)
{
    (void)unused;
    const struct qemu_os_scenario *s = qemu_os_scenario();
    struct line l = {.used = 0};
    int cleared = 0;
    if (s->fault == QEMU_OS_FAULT_SERVICES_OFF_CORE0) {
        /* The effective service mask without core 0 (include/a733_rt_partition.h). */
        const UBaseType_t away = a733_rt_effective_service_mask() & ~(1u << A733_SMP_SERVICE_CORE);
        if (os_sd_owner_task && os_sd_owner_task()) vTaskCoreAffinitySet(os_sd_owner_task(), away);
        vTaskCoreAffinitySet(os_thermal_task_handle(), away);
    }
    for (;;) {
        vTaskDelay(1);
        const uint64_t t = now_us();
        const uint64_t failure = atomic_load(&failed_at);
        if (failure && t >= failure + FAILURE_GRACE_US && !board_live(NULL)) {
            put(&l, "APP-TASK-STATE state="); put_dec(&l, (uint64_t)eTaskGetState(os_application_main_task()));
            flush(&l);
            board_exit(3);
        }
        if (qemu_os_watchdog_expired()) {
            put(&l, "WATCHDOG-RESET t_us="); put_dec(&l, t); flush(&l);
            board_exit(5);
        }
        if (!cleared && !ss_throttled()) {
            cleared = 1;
            put(&l, "THROTTLE-CLEARED t_us="); put_dec(&l, t); flush(&l);
        }
        if (os_application_finished() && (cleared || t > s->limit_us) && t >= s->hold_us) {
            {   /* The address space of the application's tasks and of the OS task that serves its storage calls: the main
                 * task is tagged when the application has a space, the SD owner (created by the OS start list) is not. */
                struct line s = {.used = 0};
                TaskHandle_t owner = os_sd_owner_task ? os_sd_owner_task() : 0;
                put(&s, "TASK-SPACE main="); put_dec(&s, xTaskGetApplicationTaskTag(os_application_main_task()) != 0);
                /* The affinity of OS services created without one: the build's service mask (include/os_space.h). */
                put(&s, " thermal_cores="); put_dec(&s, vTaskCoreAffinityGet(os_thermal_task_handle()));
                if (owner) {
                    put(&s, " sdowner="); put_dec(&s, xTaskGetApplicationTaskTag(owner) != 0);
                    put(&s, " sdowner_cores="); put_dec(&s, vTaskCoreAffinityGet(owner));
                    put(&s, " sdowner_served="); put_dec(&s, os_sd_owner_cores_served());
                    put(&s, " sdentry="); put_dec(&s, os_sd_owner_entry_ttbr() != os_space_kernel_ttbr);   /* 1: it began in a space */
                }
                flush(&s);
            }
            /* The result record is application memory from the ledger (os_result_memory, apps/os/application.c), which
             * only the application's space maps for EL0. The monitor, an EL0 task of the board, enters that space to
             * read it, as the host reads it over FEL after the return on the A733. */
            vTaskSetApplicationTaskTag(NULL, (TaskHookFunction_t)(uintptr_t)os_large_tag());
            vTaskDelay(1);
            put(&l, "APP-FINISHED t_us="); put_dec(&l, t);
            const struct ss_result *r = os_application_result();
            put(&l, " status="); put_dec(&l, r->status);
            put(&l, " payload_bytes="); put_dec(&l, r->payload_bytes);
            put(&l, " result=");
            for (uint64_t i = 0; i < r->payload_bytes && l.used < sizeof(l.text) - 4; ++i) {
                const uint8_t b = ((const uint8_t *)(r + 1))[i];
                l.text[l.used++] = "0123456789abcdef"[b >> 4];
                l.text[l.used++] = "0123456789abcdef"[b & 15];
            }
            flush(&l);
            /* A payload too long for the line above is repeated whole, 96 bytes to a line. */
            for (uint64_t at = 0; r->payload_bytes > 100 && at < r->payload_bytes; at += 96) {
                put(&l, "APP-RESULT offset="); put_dec(&l, at); put(&l, " hex=");
                for (uint64_t i = at; i < r->payload_bytes && i < at + 96; ++i) {
                    const uint8_t b = ((const uint8_t *)(r + 1))[i];
                    l.text[l.used++] = "0123456789abcdef"[b >> 4];
                    l.text[l.used++] = "0123456789abcdef"[b & 15];
                }
                flush(&l);
            }
            board_exit(0);
        }
        if (atomic_load(&entered) && s->entry_linger_us && t >= atomic_load(&entered_at) + s->entry_linger_us) {
            put(&l, "RUN-ENDED after entry t_us="); put_dec(&l, t); put(&l, " throttled="); put_dec(&l, (uint64_t)ss_throttled());
            flush(&l);
            board_exit(0);
        }
        if (t > s->limit_us) {
            put(&l, "TIMEOUT t_us="); put_dec(&l, t); put(&l, " entered="); put_dec(&l, (uint64_t)atomic_load(&entered));
            put(&l, " finished="); put_dec(&l, (uint64_t)os_application_finished());
            flush(&l);
            board_exit(4);
        }
    }
}
static StaticTask_t monitor_task;
SS_LINKED_TASKS(monitor, monitor_task);
static StackType_t monitor_stack[2048];

/* ---- Start -------------------------------------------------------------- */
extern void a733_smp_diagnostic_start(void);
void kernel_main(void)
{
    platform_init();
    qemu_os_registers_init();
    /* The bench launcher (apps/os/bench-launch.c): the runner uploaded the contract with the timing and watchdog words
     * zero; the launcher restarts WDT0, stamps them from that instant and publishes the magic. */
    struct a733_smp_contract c;
    memcpy(&c, (const void *)(uintptr_t)QEMU_OS_CONTRACT_ADDRESS, sizeof(c));
    qemu_os_watchdog_arm();
    const uint64_t start = a733_smp_counter();
    c.armed_at = start;
    c.startup_deadline = start + A733_BOARD_STARTUP_SECONDS * A733_SMP_COUNTER_HZ;
    c.diagnostic_deadline = A733_SMP_NO_DEADLINE;
    c.expires_at = start + 4 * A733_SMP_COUNTER_HZ;
    c.watchdog_mode = 0x41; c.watchdog_configuration = 1; c.watchdog_output = 2;
    c.magic = A733_OS_CONTRACT_MAGIC;
    /* EL3: the admission, then the boot record the OS reads (apps/os/boot.patch). */
    if (!a733_smp_contract_valid(&c, a733_smp_counter())) platform_panic("launch contract refused", 1);
    if (!os_boot_prepare(&c)) platform_panic("boot record refused", 2);
    a733_cached_runtime[0] = (struct a733_cached_runtime){.epoch = c.epoch, .startup_deadline = c.startup_deadline,
        .diagnostic_deadline = c.diagnostic_deadline, .redistributor = 0x080a0000};
    struct line l = {.used = 0};
    put(&l, "BOOT board=qemu-os cores="); put_dec(&l, configNUMBER_OF_CORES);
    put(&l, " epoch="); put_dec(&l, c.epoch); put(&l, " volume="); put_hex(&l, os_boot()->volume_base);
    put(&l, " volume_bytes="); put_dec(&l, os_boot()->volume_bytes);
    put(&l, " t_us="); put_dec(&l, now_us());
    flush(&l);
    /* The OS's start (apps/os/main.c): newlib's task locks, the scheduler's task records, the OS's tasks and the
     * scheduler's start. */
    a733_smp_diagnostic_start();
}
/* The board's monitor is created as soon as the OS has prepared the scheduler's task records, before the OS's own
 * tasks: the check links every image with --wrap=os_scheduler_tasks_prepare. */
int __real_os_scheduler_tasks_prepare(void);
int __wrap_os_scheduler_tasks_prepare(void)
{
    if (!__real_os_scheduler_tasks_prepare()) return 0;
    return xTaskCreateStaticAffinitySet(monitor, "board-monitor", 2048, NULL, 1, monitor_stack, &monitor_task, 1u << 1) != 0;
}
