/* Private access to the diagnostic image's USB host, Type-C and GPIO power owners. */
#include "owner.h"
#include "os.h"
#include "application.h"
#include "board.h"
#include "owner-wakes.h"

static int never(void) { return 0; }
static int mounted(void) { return (os_usb_failure_state() & 8u) != 0; }

/* A predicate keeps unrelated USB traffic pending for the next class wait.
 * The owner publishes each checkpoint before waking the main task. */
static void wait_for(int (*ready)(void), uint64_t end, uint32_t failure)
{
    while (!ready() && (end == OS_NO_DEADLINE_US || a733_smp_counter() / 24 < end)) {
        if (os_application_live() < 0) ss_fail(failure);
        ss_progress();
        if (os_application_wait_unless(end, ready) == SUNSTONE_DEADLINE_ERROR) ss_fail(failure);
    }
}

void usb_empty_start(void)
{
    /* This application makes no class call to open the optional host. */
    (void)os_service_open(OS_SERVICE_USB_HOST);
    wait_for(os_usb_failure_ready, OS_NO_DEADLINE_US, 0x750);
}

const void *usb_empty_inventory(uint32_t us, size_t *bytes)
{
    wait_for(never, a733_smp_counter() / 24 + us, 0x795);
    os_usb_inventory_request();
    wait_for(os_usb_inventory_ready, OS_NO_DEADLINE_US, 0x795);
    return os_usb_inventory_result(bytes);
}

size_t usb_empty_port(void *out, size_t max, struct usb_empty_sample *empty)
{
    if (!(os_usb_failure_state() & 4u)) {
        uint64_t before[5], after[5];
        os_usb_empty_observe(before);
        wait_for(never, a733_smp_counter() / 24 + 1000000, 0x750);
        os_usb_empty_observe(after);
        /* An attachment during the window supersedes the idle measurement. */
        if (!(os_usb_failure_state() & 4u)) {
            for (unsigned i = 0; i < 3; ++i) empty->wakes[i] = after[i] - before[i];
            empty->device_id = after[3];
            empty->cc = after[4];
            for (unsigned i = 0; i < 5; ++i) empty->dropped[i] = board.typec.provider.dropped[i];
            return 0;
        }
    }
    const uint64_t limit = a733_smp_counter() / 24 + 3000000;
    while (!mounted()) {
        if (os_application_live() < 0 || a733_smp_counter() / 24 >= limit)
            ss_fail_value(0x792 | (uint32_t)board.typec.provider.device_id << 16, os_usb_host_state());
        ss_progress();
        if (os_application_wait_unless(limit, mounted) == SUNSTONE_DEADLINE_ERROR) ss_fail(0x792);
    }
    const size_t bytes = os_usb_port_report(out, max);
    if (!bytes) ss_fail(0x793);
    return bytes;
}
