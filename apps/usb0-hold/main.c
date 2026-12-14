/* usb0-hold: an application that does nothing, so that the OS runs while the host talks to it over USB0 (docs/usb.md,
 * "The OS host channel and console"). The image links neither the radio nor the SSH service: the console and its
 * command table are in every image. The session grants usb-device. The result is the seconds it held.
 *
 * It holds until a stop is requested: a `reboot`, `reboot usb` or `halt` command over the console (apps/os/ssh-info.c),
 * which is how the host ends a run.
 *
 * One application request, USB0_HOLD_STALL (header-only, no payload), makes it stop reporting progress after its reply:
 * the supervisor then refuses WDT0's renewal, as for any application that hangs, and the board resets by the watchdog.
 * The runner sends it (tools/board.py --usb0-run @stall) to show where a hang of the image leads
 * (docs/designs/card-boot.md, rule 3). */
#include "sunstone_app.h"
#include "a733_counter_time.h"

void usb0_hold_main(const struct ss_grant *grant);

/* Within the 1 s supervision window that applies without ss_progress_window. */
#define STEP_US 500000u
#define USB0_HOLD_STALL 0x10u

/* The one application request; its reply is a header. */
const uint32_t ss_host_reply_limits[SS_HOST_OPERATION_COUNT] = {[USB0_HOLD_STALL] = 0};

struct usb0_hold_result {
    uint32_t magic;     /* "U0HD" */
    uint32_t held_s;
};

void usb0_hold_main(const struct ss_grant *grant)
{
    (void)grant;
    const uint64_t start = a733_counter_time_us(ss_counter_ticks());
    while (!ss_stop_requested()) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        struct ss_host_request request;
        if (ss_host_recv(&request, STEP_US) == 1) {
            const struct ss_host_reply reply = {.version = 1, .state = 1};
            if (ss_host_send(&reply) != 1) ss_fail(3);
            /* A hang, not a sleep: a wait would register a certified blocked wait, which the supervisor accepts as
             * healthy (apps/os/services.c). Spinning without a wait or a report lets the application's window lapse,
             * so renewal stops. */
            if (request.op == USB0_HOLD_STALL)
                for (;;) __asm__ volatile("yield" ::: "memory");
        }
    }
    const struct usb0_hold_result result = {0x44483055u,
        (uint32_t)((a733_counter_time_us(ss_counter_ticks()) - start) / 1000000u)};
    ss_finish(&result, sizeof(result));
}
