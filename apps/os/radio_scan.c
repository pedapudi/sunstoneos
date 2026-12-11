/* The scanning radio station's end: shutdown on return, the published result and the status call
 * (docs/designs/radio-service-stages.md). Everything here runs in the radio owner task, except the
 * two atomics the application and the return supervisor read. */
#include "os.h"
#include "application.h"
#include "../board/application.h"
#include "cpu-return.h"
#include "radio-quiesce.h"
#include "a733_radio_result.h"
#include "os_radio_result.h"
#include "radio_timeline.h"
#include "sunstone_crumb.h"
#include "sunstone_net_memory.h"
#ifdef SUNSTONE_SYSINFO_LOG
#include "sunstone_log_owner.h"
#endif
#ifdef SUNSTONE_SYSINFO_NET
#include "net-observe.h"
#endif
#include <string.h>

/* The host reads this symbol after the return (tools/radio_result_channel.py). It lives in BSS, zero
 * until the record is published. */
struct os_radio_result_descriptor os_radio_result_descriptor __attribute__((used,retain,aligned(8)));
/* The record version this image writes. Admission reads it from the image file and refuses the run when the runner's
 * decoder does not read that version (tools/board_images.py radio_record_admission). */
const uint32_t os_radio_result_version __attribute__((used,retain)) = A733_RADIO_RESULT_VERSION;
/* The radio's event timeline (apps/board/radio.h): only the image that publishes the record keeps it. */
static struct radio_timeline timeline;
struct radio_timeline *board_radio_timeline(void){return &timeline;}
enum { RUNNING, SCANNED, DOWN, FAILED };
static _Atomic unsigned state, stage_seen;
static unsigned published;
static void publish_state(unsigned next)
{
    if(atomic_exchange_explicit(&state,next,memory_order_release)==next)return;
#ifdef SUNSTONE_SYSINFO_LOG
    if(next==FAILED)os_log_radio(SS_LOG_ERROR,OS_LOG_FAILED);
    else if(next==SCANNED)os_log_radio(SS_LOG_INFO,OS_LOG_SCANNED);
    else if(next==DOWN)os_log_radio(SS_LOG_INFO,OS_LOG_DOWN);
#endif
    os_application_wake_main();
}

static void clean(const void *base, size_t bytes)
{
    for (uintptr_t a = (uintptr_t)base & ~(uintptr_t)63; a < (uintptr_t)base + bytes; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
/* FEL reads the scan record from DRAM below 4 GiB. Clean the encoded bytes
 * before publishing their address. */
static void publish(struct board_radio *r)
{
    const struct a733_radio_report *report = board_radio_report(r);
    if (published || !report) return;
    published = 1;
    size_t bytes = a733_radio_report_bytes(report);
    uint8_t *block = os_owner_memory_below(bytes, 0, OS_MEMORY_CACHED, UINT64_C(1) << 32);
    if (!block) return;
    if (a733_radio_report_encode(report, block, bytes) != bytes) {
        sunstone_net_memory_release(block);
        return;
    }
    clean(block, bytes);
    os_radio_result_descriptor.address = (uint64_t)(uintptr_t)block;
    os_radio_result_descriptor.bytes = bytes;
    os_radio_result_descriptor.magic = OS_RADIO_RESULT_MAGIC;
    clean(&os_radio_result_descriptor, sizeof(os_radio_result_descriptor));
}
void os_radio_scan_step(struct board_radio *r, int result)
{
    unsigned current = atomic_load_explicit(&state, memory_order_acquire);
    if (r->config.entropy_only) {
        if(os_radio_quiesce_requested()){
            if(result==BOARD_RADIO_RETAINED||result==BOARD_RADIO_INVALID)
                publish_state(FAILED);
            return;
        }
        /* The CE entropy stage replaces the radio's own work: no platform poll, no shutdown to do. */
        if (current == RUNNING) {
            os_ce_probe_start();
            os_ce_probe_step();
            if (os_ce_probe_done()) publish_state(os_ce_probe_failed() ? FAILED : DOWN);
        }
        return;
    }
    const struct a733_radio_report *seen = board_radio_report(r);
#ifdef SUNSTONE_SYSINFO_NET
    os_observe_wifi(r->stage, result == BOARD_RADIO_DOWN ? AIC8800_WIFI_LINK_DOWN : r->session.wifi.link,
        result == BOARD_RADIO_RETAINED || result == BOARD_RADIO_INVALID,
        r->session.netdev.initialized ? r->session.netdev.net : NULL, a733_smp_counter() / 24);
#endif
    if (seen) atomic_store_explicit(&stage_seen, seen->head.stage, memory_order_release);
    if (result == BOARD_RADIO_SCANNED && current == RUNNING) {
        publish_state(SCANNED);
        current = SCANNED;
    }
    if (result == BOARD_RADIO_DOWN && current != DOWN) {
        publish(r);
        publish_state(DOWN);
    } else if ((result == BOARD_RADIO_RETAINED || result == BOARD_RADIO_INVALID) && current != FAILED) {
        /* The first failure record names where the platform failed (source line and stage), so a run that
         * cannot return still says it; the descriptor's record carries the same site. */
        uint32_t value = r->platform.fail_line ? r->platform.fail_line << 16 | (r->platform.fail_stage & 0xffffu) :
            r->session.fail_line << 16 | 0x100u | (r->session.fail_stage & 0xfeffu);
        /* An association miss (a refusal, a timeout or a handshake that never completes) fails no platform or session
         * site. When its failure shutdown leaves the platform unclean, the return ends at the watchdog and the record
         * is lost, so the crumb carries the association tail's codes instead: bits 31:16 the association status code,
         * bit 15 set, 14:12 the link, 11:8 EAPOL frames sent and 7:4 received (each at most 15), 3:0 the association
         * stage. No SSID, BSSID or key byte. */
        /* Once the address stage has started, the association succeeded and the progress trail replaces the tail
         * (board_radio_trail: bit 15 clear). */
        if (r->config.associate && !r->platform.fail_line && !r->session.fail_line && r->address_started)
            value = board_radio_trail(r);
        else if (r->config.associate && !r->platform.fail_line && !r->session.fail_line) {
            const struct a733_radio_assoc *a = &r->assoc;
            value = (a->status & 0xffffu) << 16 | 0x8000u | (a->link & 7u) << 12 |
                (a->eapol_tx < 15 ? a->eapol_tx : 15u) << 8 | (a->eapol_rx < 15 ? a->eapol_rx : 15u) << 4 | (a->stage & 15u);
        }
        /* A failure whose shutdown closed the station (os_radio_failure_closed) returns inside the record: it
         * publishes no FAULT, so the return completes and the host reads the record from DRAM. */
        if(!os_radio_failure_closed(r)&&!os_radio_quiesce_fault(value,__builtin_return_address(0)))
            board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD) | SUNSTONE_CRUMB_FAIL_RETURN,
                value,__builtin_return_address(0));
        publish(r);
        publish_state(FAILED);
    }
}
void ss_radio_status(struct ss_radio_status *status)
{
    unsigned s = atomic_load_explicit(&state, memory_order_acquire);
    *status = (struct ss_radio_status){0, s == FAILED, s != RUNNING, 0};
    status->stage = atomic_load_explicit(&stage_seen, memory_order_acquire);
}
