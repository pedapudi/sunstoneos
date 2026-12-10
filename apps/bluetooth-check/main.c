/* bluetooth-check: the application of the Bluetooth bring-up image (docs/designs/bluetooth-bringup.md). It waits until
 * the Bluetooth controller service has identified the controller, runs a BR/EDR inquiry and then a passive LE scan of
 * DISCOVERY_MS each, and finishes with the radio and Bluetooth status and a summary of each scan. The summary counts
 * reports and distinct responders and keeps a histogram of each responder's strongest RSSI; no address leaves the
 * application. The OS then closes UART1, shuts the module down and returns to the host.
 * Its image is built with SUNSTONE_A733_OS_BLUETOOTH, and its session grants the radio device. */
#include "sunstone_app.h"
#include <string.h>

void bluetooth_check_main(const struct ss_grant *grant);
void bluetooth_check_init(void);

/* Linux's discovery lengths: DISCOV_BREDR_INQUIRY_LEN 0x08 (10.24 s) and DISCOV_LE_TIMEOUT (10,240 ms). */
#define DISCOVERY_MS 10240u
/* Responders this application tells apart per scan. More are counted in overflow, not dropped silently. */
#define RESPONDERS 256u
/* RSSI bins of 10 dB: below -90, -90 to -81, ..., -40 to -31, and -30 or stronger. */
#define BINS 8u

struct scan_summary {
    uint32_t state, fault, status, reports, distinct, overflow, no_rssi;
    uint16_t histogram[BINS];
    uint32_t reserved;
};
struct bluetooth_check_result {
    struct ss_radio_status radio;
    struct ss_bluetooth_status bluetooth;
    struct scan_summary scans[2];   /* inquiry, then LE */
};
_Static_assert(sizeof(struct ss_bluetooth_status) == 152, "the Bluetooth status layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct scan_summary) == 48, "the scan summary layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct bluetooth_check_result) == 264, "bluetooth-check result size is the --result-bytes of its session");

static struct { uint8_t address[6], type; int8_t rssi; } seen[RESPONDERS];
static struct bluetooth_check_result result;

void bluetooth_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
static void wait(uint64_t until)
{
    if (ss_live() < 0) ss_fail(1);
    ss_progress();
    if (ss_counter_ticks() / 24 >= until) ss_fail(4);
    ss_wait_until(until);
}
static void take(struct scan_summary *s, unsigned *count)
{
    struct ss_bluetooth_report r;
    while (ss_bluetooth_report(&r) == 1) {
        ++s->reports;
        if (r.rssi == 127) ++s->no_rssi;
        unsigned i = 0;
        while (i < *count && (memcmp(seen[i].address, r.address, 6) || seen[i].type != r.address_type)) ++i;
        if (i < *count) {
            if (r.rssi != 127 && (seen[i].rssi == 127 || r.rssi > seen[i].rssi)) seen[i].rssi = r.rssi;
        } else if (*count < RESPONDERS) {
            memcpy(seen[i].address, r.address, 6);
            seen[i].type = r.address_type;
            seen[i].rssi = r.rssi;
            ++*count;
        } else {
            ++s->overflow;
        }
    }
}
static void discover(unsigned kind, struct scan_summary *s, uint64_t until)
{
    int started;
    while (!(started = ss_bluetooth_scan(kind, DISCOVERY_MS))) wait(until);
    if (started < 0) { s->state = SS_BLUETOOTH_SCAN_FAILED; return; }
    unsigned count = 0;
    struct ss_bluetooth_status status;
    for (;;) {
        take(s, &count);
        if (ss_bluetooth_status(&status) != 1) ss_fail(3);
        if (status.scan_state != SS_BLUETOOTH_SCAN_RUNNING) break;
        wait(until);
    }
    take(s, &count);
    s->state = status.scan_state;
    s->fault = status.scan_fault;
    s->status = status.scan_status;
    s->distinct = count;
    for (unsigned i = 0; i < count; ++i) {
        if (seen[i].rssi == 127) continue;
        int bin = (seen[i].rssi + 100) / 10;
        if (bin < 0) bin = 0;
        if (bin > (int)BINS - 1) bin = BINS - 1;
        ++s->histogram[bin];
    }
}
void bluetooth_check_main(const struct ss_grant *grant)
{
    if (!grant || !grant->finish_by_us || !(grant->devices & SS_DEVICE_RADIO)) ss_fail(2);
    const uint64_t until = grant->finish_by_us;
    for (;;) {
        if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
        ss_radio_status(&result.radio);
        /* A failed radio ends the check: the Bluetooth service then reports its radio fault. */
        if (result.bluetooth.state != SS_BLUETOOTH_STARTING) break;
        wait(until);
    }
    if (result.bluetooth.state == SS_BLUETOOTH_READY) {
        discover(SS_BLUETOOTH_INQUIRY, &result.scans[0], until);
        discover(SS_BLUETOOTH_LE_PASSIVE, &result.scans[1], until);
    }
    /* The radio station reports done once its stage limit is reached; the snapshot follows the scans. */
    do {
        ss_radio_status(&result.radio);
        if (!result.radio.done) wait(until);
    } while (!result.radio.done);
    if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
    memset(seen, 0, sizeof(seen)); /* the responders' addresses stay inside this run */
    ss_finish(&result, sizeof(result));
}
