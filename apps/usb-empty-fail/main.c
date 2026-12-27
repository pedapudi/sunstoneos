/* Without an observation interval, report a mounted port or inject a failure
 * carrying the owner wake counts from one second on an empty port. */
#include "sunstone_app.h"
#include "owner.h"
#include <errno.h>

void usb_empty_fail_main(void);
void usb_empty_fail_init(void);
/* Reserve space for the larger of the fixed inventory and the 256-byte port report. */
const uint32_t ss_result_bytes = 2460;

void usb_empty_fail_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    ss_progress_window(2000000);
}

static uint32_t saturate(uint64_t count, unsigned bits)
{
    const uint32_t most = (1u << bits) - 1;
    return count < most ? (uint32_t)count : most;
}

void usb_empty_fail_main(void)
{
    usb_empty_start();
    /* A four-byte little-endian interval requests an inventory even on an empty port. */
    const int fd = ss_file_open("/input/observation", SS_FILE_READ);
    if (fd >= 0) {
        uint32_t us;
        const long got = ss_file_read(fd, 0, &us, sizeof us);
        (void)ss_file_close(fd);
        if (got != sizeof us || !us) ss_fail(0x795);
        size_t bytes;
        const void *report = usb_empty_inventory(us, &bytes);
        ss_finish(report, bytes);
    }
    if (fd != -ENOENT) ss_fail(0x800 | ((uint32_t)-fd & 0xffu));

    uint8_t report[256];
    struct usb_empty_sample empty;
    const size_t bytes = usb_empty_port(report, sizeof report, &empty);
    if (bytes) ss_finish(report, bytes);

    /* Detail includes the FUSB302 device ID and the last CC classification.
     * Report discarded attachment candidates in preference to idle wakes. */
    const uint32_t detail = (empty.device_id & 0xff) << 16 | (empty.cc & 0x3f) << 24;
    const unsigned *drops = empty.dropped;
    if (drops[0] | drops[1] | drops[2] | drops[3] | drops[4])
        ss_fail_value(0x794 | detail | saturate(drops[0], 2) << 30,
                      drops[1] | drops[2] << 8 | drops[3] << 16 | drops[4] << 24);
    ss_fail_value(0x790 | detail, saturate(empty.wakes[0], 8) |
                  saturate(empty.wakes[1], 8) << 8 | saturate(empty.wakes[2], 16) << 16);
}
