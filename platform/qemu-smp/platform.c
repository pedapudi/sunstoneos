#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include "a733_memory_local.h"
#include "../../kernel/scheduler/bands.h"
#include "../../kernel/scheduler/perturb.h"

#define UART 0x09000000UL
#define GICD 0x08000000UL
#define GICR 0x080a0000UL
#define TIMER_IRQ 30U
static uint64_t level1[512] __attribute__((aligned(4096)));
static uint64_t level2[512] __attribute__((aligned(4096)));
static uint64_t tick_interval, next_tick;
static uint32_t cpu_online;
extern void _start(void);
extern volatile uint8_t ucPrimaryCoreInitDoneFlag;
extern volatile uint8_t ucSecondaryCoresReadyFlags[];
extern void FreeRTOS_SGI_Handler(void);
extern void ss_kernel_timebase(uint64_t epoch, uint64_t period);
/* With local timers, PPI 30 on cores 1-7 is each core's own scheduler timer
 * (kernel/scheduler/freertos.c). */
#if configSS_LOCAL_TIMERS
extern void ss_kernel_local_timer_irq(void);
#define LOCAL_TIMER_BIT(c) (1U << TIMER_IRQ)
#ifdef SS_WAKE
#error "the wake check uses PPI 30 on cores 1-7, which local timers own"
#endif
#else
#define LOCAL_TIMER_BIT(c) ((c) ? 0 : 1U << TIMER_IRQ)
#endif
/* Precise deadlines (runtime/deadline.c, platform/qemu-smp/deadline.c): the
 * virtual timer on CPU0, at the tick's priority, as on the A733
 * (platform/a733-smp-cached/platform.c). */
#ifdef SUNSTONE_TASK_DEADLINES
#include "sunstone_deadline.h"
#define DEADLINE_IRQ 27U
#define DEADLINE_BIT(c) ((c) ? 0 : 1U << DEADLINE_IRQ)
#ifdef SS_STORM
#error "the storm interrupt uses CNTV, which precise deadlines own"
#endif
#elif defined(SUNSTONE_LATENCY_NPU)
/* The latency diagnostic's stand-in NPU (apps/latency/npu.c) completes its jobs on the same timer and core, as the board's
 * NPU interrupt reaches CPU0 in that image. */
#include "npu.h"
#define DEADLINE_IRQ 27U
#define DEADLINE_BIT(c) ((c) ? 0 : 1U << DEADLINE_IRQ)
#ifdef SS_STORM
#error "the storm interrupt uses CNTV, which the stand-in NPU owns"
#endif
#else
#define DEADLINE_BIT(c) 0U
#endif

static uint32_t read32(uintptr_t address) { return *(volatile uint32_t *)address; }
static void write32(uintptr_t address, uint32_t value) { *(volatile uint32_t *)address = value; }
static uint64_t counter(void) { uint64_t n; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(n)); return n; }
static uint64_t frequency(void) { uint64_t n; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(n)); return n; }
static unsigned core(void) { uint64_t n; __asm__ volatile("mrs %0, tpidr_el1" : "=r"(n)); return n; }
/* The guest gives each boot wait one second of its own counter. Expiry before the application runs says nothing about the claim a
 * check makes, so it prints a line that checks/harness.py reads as a boot-stage failure (run_qemu runs the guest again). */
_Noreturn static void boot_timeout(const char *wait) {
    platform_puts("FAIL boot-timeout "); platform_puts(wait); platform_puts("\n"); platform_exit(1);
}
static void wait_clear(uintptr_t address, uint32_t mask) {
    uint64_t end = counter() + frequency();
    while (read32(address) & mask) if (counter() >= end) boot_timeout("register-clear");
}
void platform_puts(const char *text) {
    while (*text) {
        while (read32(UART + 0x18) & (1U << 5)) {}
        write32(UART, (unsigned char)*text++);
    }
}
void platform_hex(uint64_t value) {
    char text[19] = "0x";
    for (unsigned i = 0; i < 16; ++i) text[2 + i] = "0123456789abcdef"[(value >> (60 - 4 * i)) & 15];
    platform_puts(text);
}
_Noreturn void platform_exit(unsigned status) {
    register uint64_t code __asm__("x0") = status;
    __asm__ volatile("svc #119" : "+r"(code) :: "memory");
    for (;;) {}
}
_Noreturn void platform_exit_privileged(unsigned status) {
    uint64_t block[2] = {0x20026, status};
    register uint64_t operation __asm__("x0") = 0x20;
    register uint64_t *argument __asm__("x1") = block;
    __asm__ volatile("hlt #0xf000" : "+r"(operation) : "r"(argument) : "memory");
    for (;;) {}
}
_Noreturn void platform_panic(const char *file, unsigned line) {
    platform_puts("FAIL "); platform_puts(file); platform_puts(":"); platform_hex(line);
    platform_puts("\n"); platform_exit(1);
}
_Noreturn void platform_exception(void) {
    uint64_t esr, elr, far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, elr_el1" : "=r"(elr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    platform_puts("FAIL exception ESR="); platform_hex(esr);
    platform_puts(" ELR="); platform_hex(elr); platform_puts(" FAR="); platform_hex(far);
    platform_puts("\n"); platform_exit(1);
}
static void local_init(void) {
    // The non-MPU reference port runs tasks at EL0. Both levels share this
    // development mapping; tasks can access all data and peripherals.
    uint64_t mair = 0xff00, tcr = (2UL << 32) | (1UL << 23) | (3UL << 12) |
        (1UL << 10) | (1UL << 8) | 25;
    __asm__ volatile("dsb sy\n msr mair_el1, %0\n msr tcr_el1, %1\n msr ttbr0_el1, %2\n"
                     "isb\n tlbi vmalle1\n dsb sy\n isb" :: "r"(mair), "r"(tcr), "r"(level1) : "memory");
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1UL << 12) | (1UL << 2) | 1;
#if configUSE_PASSIVE_IDLE_HOOK
    sctlr |= 1UL << 16; /* SCTLR_EL1.nTWI permits the idle task's EL0 WFI. */
#endif
    __asm__ volatile("msr sctlr_el1, %0\n isb" :: "r"(sctlr) : "memory");
    uintptr_t r = GICR + core() * 0x20000, s = r + 0x10000;
    write32(r + 0x14, read32(r + 0x14) & ~2U);
    wait_clear(r + 0x14, 4);
    write32(s + 0x80, 0xffffffff);
    write32(s + 0xd00, 0);
    write32(s + 0x180, 0xffffffff);
    write32(s + 0x280, 0xffffffff);
#if configSS_BAND_SGIS
    /* SGI 0 and the tick at the API level, the band SGIs 1-3 below it
     * (kernel/scheduler/bands.h). */
    *(volatile uint8_t *)(s + 0x400) = SS_BAND_COMMAND_PRIORITY;
    for (unsigned b = 1; b <= SS_BANDS; ++b) *(volatile uint8_t *)(s + 0x400 + b) = SS_BAND_SGI_PRIORITY(b);
    *(volatile uint8_t *)(s + 0x400 + TIMER_IRQ) = SS_BAND_COMMAND_PRIORITY;
#if defined(SUNSTONE_TASK_DEADLINES) || defined(SUNSTONE_LATENCY_NPU)
    *(volatile uint8_t *)(s + 0x400 + DEADLINE_IRQ) = SS_BAND_COMMAND_PRIORITY;
#endif
    if (core()) __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
    write32(s + 0x100, 0xfU | LOCAL_TIMER_BIT(core()) | DEADLINE_BIT(core()));
#else
    uint8_t priority = portLOWEST_USABLE_INTERRUPT_PRIORITY << portPRIORITY_SHIFT;
    *(volatile uint8_t *)(s + 0x400) = priority;
    *(volatile uint8_t *)(s + 0x400 + TIMER_IRQ) = priority;
#if defined(SUNSTONE_TASK_DEADLINES) || defined(SUNSTONE_LATENCY_NPU)
    *(volatile uint8_t *)(s + 0x400 + DEADLINE_IRQ) = priority;
#endif
    write32(s + 0x100, 1 | LOCAL_TIMER_BIT(core()) | DEADLINE_BIT(core()));
#endif
#ifdef SUNSTONE_LATENCY_NPU
    /* The stand-in NPU's producer programs CNTV from EL0 on CPU0 (CNTKCTL_EL1.EL0VTEN), as the board's producer rings the NPU ring's doorbell. */
    if (!core()) { uint64_t k; __asm__ volatile("mrs %0, cntkctl_el1\n orr %0, %0, #(1 << 8)\n msr cntkctl_el1, %0\n isb" : "=r"(k) :: "memory"); }
#endif
    wait_clear(r, 8);
    uint64_t value = 1;
    __asm__ volatile("msr ICC_SRE_EL1, %0\n isb" :: "r"(value) : "memory");
    value = 0;
    __asm__ volatile("msr ICC_CTLR_EL1, %0\n msr ICC_BPR1_EL1, %0" :: "r"(value));
    value = 255;
    __asm__ volatile("msr ICC_PMR_EL1, %0" :: "r"(value));
    value = 1;
    __asm__ volatile("msr ICC_IGRPEN1_EL1, %0\n isb" :: "r"(value) : "memory");
}
void platform_init(void) {
    level1[0] = (1UL << 54) | (1UL << 53) | (1UL << 10) | (1UL << 6) | 1;
    level1[1] = (uintptr_t)level2 | 3;
    for (unsigned i = 0; i < 64; ++i)
        level2[i] = (0x40000000UL + i * 0x200000UL) | (1UL << 10) |
            (3UL << 8) | (1UL << 6) | (1UL << 2) | (1UL << 54) | (1UL << 53) | 1;
    // Code is read-only at both EL0 and EL1; writable EL0 pages cannot
    // execute at EL1. The linker puts all data in later blocks.
    level2[8] = 0x41000000UL | (1UL << 10) | (3UL << 8) | (3UL << 6) | (1UL << 2) | 1;
    __asm__ volatile("dsb sy" ::: "memory");
    configASSERT(read32(GICD) & (1U << 6));
    write32(GICD, (1U << 6) | (1U << 4)); wait_clear(GICD, 1U << 31);
    local_init();
    write32(GICD, (1U << 6) | (1U << 4) | 2); wait_clear(GICD, 1U << 31);
    // QEMU uses HVC for PSCI when virtualization=off.
    for (uint64_t cpu = 1; cpu < configNUMBER_OF_CORES; ++cpu) {
        register uint64_t id __asm__("x0") = 0xc4000003;
        register uint64_t affinity __asm__("x1") = cpu;
        register uint64_t entry __asm__("x2") = (uintptr_t)_start;
        register uint64_t context __asm__("x3") = 0;
        __asm__ volatile("dsb sy\n hvc #0" : "+r"(id) : "r"(affinity), "r"(entry), "r"(context) : "memory");
        configASSERT(id == 0);
    }
    uint64_t end = counter() + frequency();
    while (__atomic_load_n(&cpu_online, __ATOMIC_ACQUIRE) != configNUMBER_OF_CORES - 1)
        if (counter() >= end) boot_timeout("secondary-cpus-online");
    // Local-layout images prepare their pools here. Extended-layout fixtures
    // prepare them explicitly after their profile admission, as native boot does.
#if !defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
    configASSERT(a733_memory_local_prepare());
#endif
}
void platform_secondary(void) {
    local_init();
    __atomic_add_fetch(&cpu_online, 1, __ATOMIC_RELEASE);
    uint64_t end = counter() + frequency();
    while (!__atomic_load_n(&ucPrimaryCoreInitDoneFlag, __ATOMIC_ACQUIRE)) if (counter() >= end) boot_timeout("primary-init-flag");
    __atomic_store_n(&ucSecondaryCoresReadyFlags[core() - 1], 1, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy\n sev\n svc #106" ::: "memory");
    platform_panic("secondary scheduler returned", 0);
}
void platform_tick_setup(void) {
    tick_interval = frequency() / configTICK_RATE_HZ;
    const uint64_t epoch = counter();
#ifdef SUNSTONE_CPU0_ONESHOT
    __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
    ss_kernel_timebase(epoch, tick_interval);
#else
    next_tick = epoch; platform_tick_ack();
    /* Tick n of kernel time begins at epoch + n periods. */
    ss_kernel_timebase(epoch, tick_interval);
    uint64_t enable = 1;
    __asm__ volatile("msr cntp_ctl_el0, %0\n isb" :: "r"(enable) : "memory");
#endif
}
void platform_tick_ack(void) {
    next_tick += tick_interval;
    __asm__ volatile("msr cntp_cval_el0, %0\n isb" :: "r"(next_tick) : "memory");
}
#ifdef SS_STORM
/* An interrupt above the API mask at a high rate on every core (the control class of the robot design). Its
 * handler calls no kernel function; the kernel's interrupt exit still runs after it. */
#define STORM_IRQ 27U
uint32_t ss_storm_count[8];
static uint64_t storm_next[8], storm_period;
static unsigned storm_armed[8];
static void storm_arm(void) {
    unsigned c = core();
    uintptr_t s = GICR + c * 0x20000 + 0x10000;
    storm_period = frequency() / 30000;
#ifdef SS_KERNEL_TEST_PERTURB
    /* An injected delay makes each interrupt exit longer. Once one exit costs as much as the storm's period (about 2,800
     * owner-drain turns) the core runs only exits and the model prints no verdict, which says nothing about the scheduler.
     * The period grows with the injected turns, as the bounds of checks/scheduler-partitioned-qemu.c do (limit). */
    unsigned turns = 0;
    for (unsigned site = 0; site < SS_PERTURB_SITES; ++site) turns += ((const volatile uint32_t *)(uintptr_t)SS_KERNEL_TEST_PERTURB)[1 + site];
    storm_period *= 1 + turns / 300;
#endif
    *(volatile uint8_t *)(s + 0x400 + STORM_IRQ) = (configMAX_API_CALL_INTERRUPT_PRIORITY - 1) << portPRIORITY_SHIFT;
    write32(s + 0x100, 1U << STORM_IRQ);
    __asm__ volatile("dsb sy" ::: "memory");
    storm_next[c] = counter() + storm_period;
    uint64_t on = 1;
    __asm__ volatile("msr cntv_cval_el0, %0\n msr cntv_ctl_el0, %1\n isb" :: "r"(storm_next[c]), "r"(on) : "memory");
    storm_armed[c] = 1;
}
#endif
#ifdef SS_WAKE
/* An API-level timer interrupt on cores 1 to 7 whose handler is the check's ss_wake_isr (it wakes a task from the
 * interrupt). Core 0 keeps the tick. The check owns the period and the stop flag. */
#define WAKE_IRQ 30U
extern void ss_wake_isr(unsigned core);
extern volatile unsigned ss_wake_stop;
uint64_t ss_wake_period;
static uint64_t wake_next[8];
static unsigned wake_armed[8];
static void wake_arm(void) {
    unsigned c = core();
    uintptr_t s = GICR + c * 0x20000 + 0x10000;
    write32(s + 0x100, 1U << WAKE_IRQ);
    __asm__ volatile("dsb sy" ::: "memory");
    wake_next[c] = counter() + ss_wake_period;
    uint64_t on = 1;
    __asm__ volatile("msr cntp_cval_el0, %0\n msr cntp_ctl_el0, %1\n isb" :: "r"(wake_next[c]), "r"(on) : "memory");
    wake_armed[c] = 1;
}
#endif
#if configSS_BAND_SGIS
/* SGIs 0-3 taken on each core (checks/scheduler-partitioned-qemu.c reads them). */
uint32_t qemu_smp_sgis[configNUMBER_OF_CORES][SS_BANDS + 1];
#endif
#ifdef SS_IRQ_COUNTS
/* Interrupts taken on each core (checks/scheduler-precise-qemu.c reads them):
 * its scheduler timer (PPI 30), the precise-deadline timer (PPI 27, CPU0 only)
 * and the SGIs. */
uint32_t qemu_smp_timer_irqs[configNUMBER_OF_CORES], qemu_smp_deadline_irqs, qemu_smp_sgi_irqs[configNUMBER_OF_CORES];
#define IRQ_COUNT(counter) __atomic_fetch_add(&(counter), 1, __ATOMIC_RELAXED)
#else
#define IRQ_COUNT(counter) ((void)0)
#endif
__attribute__((section(".text.wake"))) void vApplicationIRQHandler(uint64_t interrupt) {
    const unsigned c = core();
#ifdef SS_WAKE
    if (c && ss_wake_period) {
        if (interrupt == WAKE_IRQ && wake_armed[c]) {
            uint64_t now = counter();
            wake_next[c] += ss_wake_period;
            if (wake_next[c] <= now) wake_next[c] = now + ss_wake_period / 2;
            uint64_t on = ss_wake_stop ? 0 : 1;
            __asm__ volatile("msr cntp_cval_el0, %0\n msr cntp_ctl_el0, %1\n isb" :: "r"(wake_next[c]), "r"(on) : "memory");
            if (!ss_wake_stop) ss_wake_isr(c);
            return;
        }
        if (!wake_armed[c]) wake_arm();
    }
#endif
#ifdef SS_STORM
    if (interrupt == STORM_IRQ && storm_armed[c]) {
        uint64_t now = counter();
        storm_next[c] += storm_period;
        if (storm_next[c] <= now) storm_next[c] = now + storm_period / 2;
        __asm__ volatile("msr cntv_cval_el0, %0\n isb" :: "r"(storm_next[c]) : "memory");
        ++ss_storm_count[c];
        return;
    }
    if (!storm_armed[c]) storm_arm();
#endif
    if (interrupt == TIMER_IRQ) {
        IRQ_COUNT(qemu_smp_timer_irqs[c]);
#ifdef SUNSTONE_CPU0_ONESHOT
        ss_kernel_local_timer_irq();
#elif configSS_LOCAL_TIMERS
        if (c) ss_kernel_local_timer_irq();
        else FreeRTOS_Tick_Handler();
#else
        FreeRTOS_Tick_Handler();
#endif
    }
#ifdef SUNSTONE_TASK_DEADLINES
    else if (interrupt == DEADLINE_IRQ && !c) { IRQ_COUNT(qemu_smp_deadline_irqs); sunstone_deadline_irq(); }
#elif defined(SUNSTONE_LATENCY_NPU)
    else if (interrupt == DEADLINE_IRQ && !c) latency_npu_model_irq();
#endif
    else if (interrupt <= 3) { /* SGI 0 and the band SGIs (kernel/scheduler/bands.h) */
        IRQ_COUNT(qemu_smp_sgi_irqs[c]);
#if configSS_BAND_SGIS
        __atomic_fetch_add(&qemu_smp_sgis[c][interrupt], 1, __ATOMIC_RELAXED);
#endif
        FreeRTOS_SGI_Handler();
#ifdef SUNSTONE_TASK_DEADLINES
        if (!c) sunstone_deadline_rearm();
#endif
    }
    else if (interrupt < 1020) platform_panic("unexpected interrupt", interrupt);
}
