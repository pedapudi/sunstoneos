/* usb0-hold: an application that does nothing until shortly before its finish time, so that a bounded session keeps the
 * OS running while the host talks to it over USB0 (docs/usb.md, "The OS host channel and console"). The image links
 * neither the radio nor the SSH service: the console and its command table are in every image. The session grants
 * usb-device. The result is the seconds it held. */
#include "sunstone_app.h"
#include "a733_counter_time.h"

void usb0_hold_main(const struct ss_grant *grant);

/* Within the 1 s supervision window that applies without ss_progress_window. */
#define STEP_US 500000u
/* ss_finish runs this long before the finish time, which a late result would miss (sunstone_app.h). */
#define FINISH_EARLY_US 1000000u

struct usb0_hold_result {
    uint32_t magic;     /* "U0HD" */
    uint32_t held_s;
};

void usb0_hold_main(const struct ss_grant *grant)
{
    if (!grant->finish_by_us || grant->finish_by_us <= FINISH_EARLY_US) ss_fail(2);
    const uint64_t start = a733_counter_time_us(ss_counter_ticks()), until = grant->finish_by_us - FINISH_EARLY_US;
    /* A stop (a console command, apps/os/ssh-info.c) ends the hold early: the stop's first step waits for this finish. */
    for (uint64_t now = start; now < until && !ss_stop_requested(); now = a733_counter_time_us(ss_counter_ticks())) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_wait_until(now + STEP_US < until ? now + STEP_US : until);
    }
    const struct usb0_hold_result result = {0x44483055u,
        (uint32_t)((a733_counter_time_us(ss_counter_ticks()) - start) / 1000000u)};
    ss_finish(&result, sizeof(result));
}
