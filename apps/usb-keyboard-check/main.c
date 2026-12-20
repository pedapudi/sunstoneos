/* Record what an attached USB keyboard types, and return the events in the application result.
 *
 * The application opens the input queue and takes every event. It finishes when Enter (HID usage 0x28) is pressed
 * after at least one other key, or DEADLINE_US after its start, with what it has.
 *
 * The result is little-endian: eight 64-bit words (event count, events dropped by the queue, microseconds from start to
 * the first answer other than SS_USB_NO_DEVICE, to the first event, the outcome: 1 Enter pressed, 0 the deadline came
 * first; the last answer of ss_input_event as a signed value; two reserved), then EVENTS slots of four 64-bit words:
 * the time in microseconds since start, the attachment number, kind << 32 | usage, and the value (signed) << 32 |
 * modifiers. */
#include "sunstone_app.h"

void usb_keyboard_check_main(void);
void usb_keyboard_check_init(void);

/* DEADLINE_US: the keyboard is plugged in and typed on by hand after the board starts. */
#define DEADLINE_US UINT64_C(300000000)
enum { EVENTS = 256, QUEUE = 256, WAIT_US = 20000, ENTER = 0x28 };
enum { HEADER = 8, SLOT = 4 };
const uint32_t ss_result_bytes = (HEADER + SLOT * EVENTS) * sizeof(uint64_t);
static uint64_t result[HEADER + SLOT * EVENTS];

void usb_keyboard_check_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
}

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }

void usb_keyboard_check_main(void)
{
    const uint64_t start = now_us();
    int opened = 0, others = 0;
    while (now_us() - start < DEADLINE_US) {
        if (!opened) opened = ss_input_open(QUEUE) == 1;
        struct ss_input_event e;
        const int r = ss_input_event(&e);
        result[5] = (uint64_t)(int64_t)r;
        if (r != SS_USB_NO_DEVICE && !result[2]) result[2] = now_us() - start;
        if (r == 1) {
            if (!result[3]) result[3] = now_us() - start;
            const uint64_t n = result[0];
            if (n < EVENTS) {
                uint64_t *s = &result[HEADER + SLOT * n];
                s[0] = now_us() - start;
                s[1] = e.attachment;
                s[2] = (uint64_t)e.kind << 32 | e.usage;
                s[3] = (uint64_t)(uint32_t)e.value << 32 | e.modifiers;
                result[0] = n + 1;
            }
            if (e.kind == SS_INPUT_KEY && e.value == 1) {
                if (e.usage == ENTER && others) { result[4] = 1; break; }
                if (e.usage != ENTER) others = 1;
            }
            continue;
        }
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
    ss_input_dropped(&result[1]);
    ss_finish(result, sizeof(result));
}
