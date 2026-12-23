/* Fixed start list of the integrated OS image. main.c calls the three board
 * application hooks at their existing points: pins before provider
 * construction, start after shared task binding, both before the scheduler.
 * Each hook runs every entry in list order and fails on the first refusal,
 * so main.c keeps its panic codes. Boot-selectable devices register their providers here.
 * The storage worker launches enabled owners before application main (device-boot.h). */
#include "os.h"
#include "cpu-return.h"
#include "board.h"
#include "application.h"
#include "boot.h"
#include "owner-memory.h"
#include "a733_smp_placement.h"
#include "sunstone_crumb.h"
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#include "ss_account.h"
#include "sunstone_accel_obs.h"
#endif
#ifdef SUNSTONE_SYSINFO_LOG
#include "sunstone_log_owner.h"
#include "a733_card_ddr_decision.h"
#include "boot-timeline.h"
#include <stdio.h>
#include <string.h>
extern uint32_t board_dram_restore_decision(void) __attribute__((weak));
extern void board_boot_timeline_ready(uint64_t ticks) __attribute__((weak));
extern int board_boot_timeline(struct a733_boot_timeline *out) __attribute__((weak));
static void log_dram_restore(void)
{
    const uint32_t word = board_dram_restore_decision ? board_dram_restore_decision() : 0u;
    char line[OS_LOG_MILESTONE_BYTES + 1u];
    size_t n = 0;
    static const char hex[] = "0123456789abcdef";
    #define PUT(s) do { for (const char *p_ = (s); *p_ && n < OS_LOG_MILESTONE_BYTES; ++p_) line[n++] = *p_; } while (0)
    #define PUT_HEX(v, nibs) do { for (unsigned sh_ = (nibs); sh_-- && n < OS_LOG_MILESTONE_BYTES; ) line[n++] = hex[((v) >> (sh_ * 4u)) & 0xfu]; } while (0)
    PUT("dram-restore ");
    if (!word) {
        PUT("absent");
    } else {
        const uint32_t outcome = a733_card_ddr_outcome(word);
        PUT(outcome == A733_CARD_DDR_OUTCOME_RESTORED ? "restored 0x" :
            outcome == A733_CARD_DDR_OUTCOME_DECLINED ? "declined 0x" : "unknown 0x");
        PUT_HEX(word, 8u);
        if (outcome == A733_CARD_DDR_OUTCOME_DECLINED) {
            PUT(" step=");
            PUT(a733_card_ddr_step_name(a733_card_ddr_step(word)));
        }
        if (outcome == A733_CARD_DDR_OUTCOME_RESTORED || outcome == A733_CARD_DDR_OUTCOME_DECLINED) {
            PUT(" detail=0x");
            PUT_HEX(a733_card_ddr_detail(word), 4u);
        }
    }
    #undef PUT_HEX
    #undef PUT
    line[n] = '\0';
    os_log_boot_append(SS_LOG_INFO, line);
}
static void log_boot_timeline(void)
{
    struct a733_boot_timeline tl = {0};
    if (board_boot_timeline) (void)board_boot_timeline(&tl);
    /* Seconds since the counter started; stage2_hash_ticks is a duration, the others are instants. */
    const struct { const char *name; uint64_t ticks; } field[] = {
        {"gate", tl.gate_ticks}, {"dram_enter", tl.dram_enter_ticks}, {"dram_ready", tl.dram_ready_ticks},
        {"stage2", tl.stage2_start_ticks}, {"header", tl.stage2_header_ticks}, {"hash", tl.stage2_hash_ticks},
        {"handoff", tl.stage2_handoff_ticks}, {"os", tl.os_start_ticks}, {"ready", tl.os_ready_ticks}
    };
    char line[OS_LOG_TIMELINE_BYTES + 1u] = "boot timeline";
    size_t n = strlen(line);
    for (size_t i = 0; i < sizeof field / sizeof field[0]; ++i) {
        const uint64_t ms = (field[i].ticks * 1000u + A733_SMP_COUNTER_HZ / 2u) / A733_SMP_COUNTER_HZ;
        int w = snprintf(line + n, sizeof line - n, field[i].ticks ? " %s=%u.%03u" : " %s=absent",
                         field[i].name, (unsigned)(ms / 1000u), (unsigned)(ms % 1000u));
        if (w < 0 || (size_t)w >= sizeof line - n) break;
        n += (size_t)w;
    }
    os_log_boot_append(SS_LOG_INFO, line);
}
#endif
#include <stdbool.h>
#include <string.h>
#ifdef OS_RECOGNITION_CORE
/* The GPU build's recognition core comes from cmake/a733-os.cmake. */
_Static_assert(OS_RECOGNITION_CORE==A733_SMP_APPLICATION_CORE,"recognition core differs from the placement header");
#endif
_Static_assert(BOARD_SERVICE_PMIC==0&&BOARD_SERVICE_USB0==1&&BOARD_SERVICE_TYPEC==2&&BOARD_SERVICE_POWER==3&&BOARD_SERVICE_USB2==4,
    "USB service selection IDs");
/* Every task of the OS image runs at EL1 in the kernel's one translation table, the application's among them: the
 * application and the OS are one trust domain (docs/memory-protection.md). The board's port asks this hook for the
 * exception level of each task it creates. */
int board_application_task_privileged(void (*entry)(void *),void *context)
{(void)entry;(void)context;return 1;}
int board_application_pins(struct a733_pin_handoff *pins)
{
#ifdef SUNSTONE_SYSINFO_LOG
    os_log_boot_start();
    os_log_boot_milestone("stage-2 handoff",os_boot()->armed_at);
    log_dram_restore();
#endif
    for(unsigned i=0;i<os_application_count;++i)if(os_applications[i].pins(pins)!=1)return 0;
    return 1;
}
/* A refusal records its hook before main.c panics: the value is the hook's
 * list index (0xffff for the application preparation) and the caller is the
 * hook's own address, which the first-failure decoder resolves to its name. */
int board_application_start(void)
{
    if(!os_application_prepare()){
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0xffff,(const void *)os_application_prepare);return 0;}
    for(unsigned i=0;i<os_application_count;++i){
        int started=os_applications[i].start();
#ifdef SUNSTONE_SYSINFO_LOG
        os_log_boot_append(started==1 ? SS_LOG_INFO : SS_LOG_ERROR,os_applications[i].name);
#endif
        if(started!=1){
            board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD),i,(const void *)os_applications[i].start);return 0;}
    }
    /* The stop's PMIC owner and its per-core terminal tasks (apps/os/cpu-return.c). */
    if(!os_cpu_return_start()){
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0xfffe,(const void *)os_cpu_return_start);return 0;}
#ifdef SUNSTONE_SYSINFO
    /* The start entries now describe the devices and tasks present in this image. */
    if(!os_obs_devices_start()){
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0xfffd,(const void *)os_obs_devices_start);return 0;}
    if(!os_obs_accels_start()){
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0xfffc,(const void *)os_obs_accels_start);return 0;}
    if(ss_account_start()!=0){
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0xfffb,(const void *)ss_account_start);return 0;}
#endif
#ifdef SUNSTONE_SYSINFO_LOG
    if (board_boot_timeline_ready)
        board_boot_timeline_ready(os_log_ticks());
    log_boot_timeline();
    os_log_boot_ready();
#endif
    return 1;
}
