/* Host model of the OS USB0 owner's waits (apps/os/usb0-wait.h) around the shared service loop
 * (apps/board/usb0_service.h). Both are compiled as written.
 *
 * Modeled: time; the controller's level interrupt, asserted from the moment a host collects an armed IN packet or
 * delivers an OUT packet until the next pass reads the controller; the distributor's enable bit; the owner's
 * notification (the handler's, the application's reply, and the PMIC owner's); the precise wait, which returns at its
 * deadline or at the first notification. The vendor stream (512-byte packets, 4 KiB FIFO) is the one of
 * checks/usb0-service-burst.c. A wake is one return from the owner's wait. No hardware is accessed.
 *
 * USB0_WAIT_MUTANT restores the poll: the owner sleeps one millisecond after every burst, as the one-tick delay did. */
#include <setjmp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t TickType_t;
typedef void *TaskHandle_t;
typedef unsigned UBaseType_t;
typedef int BaseType_t;
#define pdFALSE 0
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
static unsigned critical;
#define taskENTER_CRITICAL() (++critical)
#define taskEXIT_CRITICAL() (--critical)
#define taskENTER_CRITICAL_FROM_ISR() (++critical, 0u)
#define taskEXIT_CRITICAL_FROM_ISR(saved) ((void)(saved), --critical)
#define portYIELD_FROM_ISR(woken) ((void)(woken))
static void vTaskDelay(TickType_t t);
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)1; }
static unsigned notified, notifications;
static void xTaskNotifyGive(TaskHandle_t t) { if (t) { notified = 1; ++notifications; } }
static void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { if (critical != 1) abort(); xTaskNotifyGive(t); *w = pdTRUE; }
#define BOARD_SERVICE_USB0 1u
/* apps/os/os.h: the owner's waits have no deadline of their own; the stop bounds the OS. */
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
static struct { struct { struct { uint64_t wait_until; } usb; } shared; } providers;
static unsigned registered, certificates;
static int board_service_deadline_register(unsigned s) { registered = s == BOARD_SERVICE_USB0; return registered; }
static int board_service_blocked_until(unsigned s, uint64_t d) { ++certificates; return s == BOARD_SERVICE_USB0 && d == OS_NO_DEADLINE_US; }
static int os_application_export_live(void) { return 1; }
struct a733_native_usb { int unused; };
static struct a733_native_usb model_providers;
int a733_native_usb_health(struct a733_native_usb *n);
int a733_native_usb_step(struct a733_native_usb *n);
static jmp_buf finish;
static unsigned stop_reason;
static int stop_result;
static _Noreturn void stop(unsigned reason, int result) { stop_reason = reason; stop_result = result; longjmp(finish, 2); }
#define USB0_PID 0xefe8
#define USB0_PRODUCT "model"
#define USB0_SERIAL "model"
#define USB0_LIVE() 1
#define USB0_PROVIDERS (&model_providers)
#define USB0_STOP(reason, result) stop(reason, result)
static void usb0_wait_service(int busy, uint64_t start);
static void usb0_wait_start(void);
static void usb0_wait_retry(void);
static void usb0_wait_until(uint64_t until);
static uint64_t usb0_now_us(void);
#ifdef USB0_WAIT_MUTANT
#define USB0_SERVICE_WAIT(busy, start) ((void)(busy), (void)(start), usb0_wait_until(usb0_now_us() + 1000))
#else
#define USB0_SERVICE_WAIT(busy, start) usb0_wait_service(busy, start)
#endif
#define USB0_START_WAIT() usb0_wait_start()
#define USB0_RETRY_WAIT() usb0_wait_retry()
#include "../apps/board/usb0_service.h"
#include "../apps/os/usb0-wait.h"

#define FIFO 4096u
#define PACKET 512u
#define NEVER UINT64_MAX
static uint64_t now_ns, end_ns;
static unsigned host_delay_ns, host_reads = 1;
static unsigned tx_fifo, tx_armed, tx_done, tx_events;
static uint64_t tx_collect;
static unsigned out_left, rx_fifo, rx_events, rx_armed;
static uint64_t rx_deliver;
/* The application's side: a request of request_bytes is answered reply_delay_ns later with response_bytes. */
static unsigned response_bytes, response_sent, response_transferred, request_bytes, request_got, reply_bytes;
static uint64_t reply_at, request_done_ns, reply_done_ns;
static unsigned queued_reply;
/* The distributor: enable bit, deferred rearms still to refuse. */
static unsigned line_enabled, rearm_defer, rearms, masks;
/* Wakes, and the longest run between a wake and the next wait. */
static unsigned wakes, idle_wakes, timer_wakes, irqs, packets;
static uint64_t awake_since, max_awake_ns, busy_ns;

uint64_t a733_smp_counter(void) { now_ns += 100; return now_ns * 24 / 1000; }
int a733_native_usb_health(struct a733_native_usb *n) { (void)n; now_ns += 500; return 1; }
int a733_native_usb_step(struct a733_native_usb *n) { (void)n; return 1; }
int gicv3_spi_mask(const struct gicv3_spi *s) { if (s->intid != 188 || !critical) abort(); line_enabled = 0; ++masks; return 1; }
int gicv3_spi_rearm(const struct gicv3_spi *s)
{
    if (s->intid != 188 || !critical) abort();
    if (rearm_defer) { --rearm_defer; return 0; }
    line_enabled = 1; ++rearms; return 1;
}
bool tusb_rhport_init(uint8_t rhport, const tusb_rhport_init_t *init) { (void)rhport; (void)init; return true; }
tusb_speed_t tud_speed_get(void) { return TUSB_SPEED_HIGH; }
bool tud_task_event_ready(void) { return tx_events || rx_events; }
uint32_t tud_vendor_n_available(uint8_t i) { (void)i; return rx_fifo; }
uint32_t tud_vendor_n_write_available(uint8_t i) { (void)i; return FIFO - tx_fifo; }
uint32_t tud_vendor_n_read(uint8_t i, void *p, uint32_t n)
{ (void)i; (void)p; if (n > rx_fifo) n = rx_fifo; rx_fifo -= n; now_ns += 200; return n; }
static void arm_in(void)
{
    if (tx_armed || !tx_fifo) return;
    tx_armed = tx_fifo < PACKET ? tx_fifo : PACKET; tx_fifo -= tx_armed;
    tx_collect = now_ns + host_delay_ns; now_ns += 1000;
}
uint32_t tud_vendor_n_write(uint8_t i, const void *p, uint32_t n)
{ (void)i; (void)p; if (n > FIFO - tx_fifo) n = FIFO - tx_fifo; tx_fifo += n; now_ns += 200; return n; }
uint32_t tud_vendor_n_write_flush(uint8_t i) { (void)i; arm_in(); return 0; }
bool usbd_edpt_busy(uint8_t rhport, uint8_t ep) { (void)rhport; return ep == 0x81 && tx_armed; }
/* When the controller's level is asserted: from the first collected or delivered packet that no pass has read. */
static uint64_t line_at(void)
{
    uint64_t t = NEVER;
    if (tx_armed && host_reads && tx_collect < t) t = tx_collect;
    if (rx_armed && out_left && rx_deliver < t) t = rx_deliver;
    return t;
}
void dcd_int_handler(uint8_t rhport)
{
    (void)rhport; now_ns += 1500;
    if (tx_armed && host_reads && now_ns >= tx_collect) { tx_done = tx_armed; tx_armed = 0; ++tx_events; }
    if (rx_armed && out_left && now_ns >= rx_deliver) { rx_armed = 0; ++rx_events; }
}
void tud_task_ext(uint32_t timeout, bool isr)
{
    (void)timeout; (void)isr; now_ns += 500;
    if (tx_events) { tx_events = 0; ++packets; tud_vendor_tx_cb(0, tx_done); arm_in(); }
    if (rx_events) {
        rx_events = 0; unsigned n = out_left < PACKET ? out_left : PACKET;
        out_left -= n; rx_fifo += n; ++packets;
        if (FIFO - rx_fifo >= PACKET && out_left) { rx_armed = 1; rx_deliver = now_ns + host_delay_ns; }
    }
}
void tud_vendor_tx_cb(uint8_t interface, uint32_t bytes)
{
    (void)interface; response_transferred += bytes;
    if (response_transferred == response_bytes && response_sent == response_bytes) {
        response_bytes = 0; if (reply_bytes && !reply_done_ns) reply_done_ns = now_ns;
    }
}
static void exchange(void)
{
    if (response_bytes) { response_sent += tud_vendor_write(NULL, response_bytes - response_sent); tud_vendor_flush(); return; }
    if (queued_reply == 2) { queued_reply = 3; response_bytes = reply_bytes; response_sent = response_transferred = 0; usb0_service_again = 1; return; }
    unsigned n = tud_vendor_available();
    if (n) {
        request_got += tud_vendor_read(NULL, n);
        if (!rx_armed && FIFO - rx_fifo >= PACKET && out_left) { rx_armed = 1; rx_deliver = now_ns + host_delay_ns; }
        if (request_bytes && request_got == request_bytes && !queued_reply) { queued_reply = 1; request_done_ns = now_ns; }
    }
}
/* The application answers on its own core: its reply wakes the owner through os_usb0_notify. */
static void application(void)
{
    if (queued_reply == 1 && now_ns >= request_done_ns + reply_at) { queued_reply = 2; os_usb0_notify(); }
}
static void vTaskDelay(TickType_t t) { (void)t; abort(); } /* the OS owner never takes a tick delay */
int sunstone_deadline_wait_until(uint64_t until_us)
{
    if (critical) abort();
    uint64_t ran = now_ns - awake_since;
    busy_ns += ran;
    if (ran > max_awake_ns) max_awake_ns = ran;
    uint64_t until = until_us * 1000;
    for (;;) {
        if (notified) { notified = 0; break; }
        uint64_t line = line_enabled ? line_at() : NEVER, reply = queued_reply == 1 ? request_done_ns + reply_at : NEVER;
        uint64_t next = until < line ? until : line;
        if (reply < next) next = reply;
        if (next >= end_ns) { now_ns = end_ns; longjmp(finish, 1); }
        if (next > now_ns) now_ns = next;
        if (next == line) { ++irqs; os_usb0_irq(); continue; }
        if (next == reply) { application(); continue; }
        ++timer_wakes; break;
    }
    ++wakes; awake_since = now_ns;
    return 0;
}
static void reset(void)
{
    now_ns = awake_since = 0; end_ns = 1000000000; host_delay_ns = 20000; host_reads = 1;
    tx_fifo = tx_armed = tx_done = tx_events = 0; rx_fifo = rx_events = rx_armed = 0; out_left = 0;
    response_bytes = response_sent = response_transferred = request_bytes = request_got = reply_bytes = 0;
    reply_at = request_done_ns = reply_done_ns = 0; queued_reply = 0;
    line_enabled = rearm_defer = rearms = masks = 0;
    wakes = idle_wakes = timer_wakes = irqs = packets = 0; max_awake_ns = busy_ns = 0;
    notified = notifications = 0; stop_reason = 0; certificates = 0;
    memset(&usb0_irq, 0, sizeof(usb0_irq)); atomic_store(&usb0_lease_wait, 0);
    providers.shared.usb.wait_until = 0;
}
static void report(const char *name)
{
    printf("{\"case\":\"%s\",\"end_us\":%llu,\"wakes\":%u,\"timer_wakes\":%u,\"irqs\":%u,\"rearms\":%u,\"masks\":%u,"
           "\"packets\":%u,\"transferred\":%u,\"received\":%u,\"reply_latency_us\":%llu,\"max_awake_us\":%llu,"
           "\"busy_permille\":%llu,\"certificates\":%u,\"stop_reason\":%u,\"stop_result\":%d}\n",
           name, (unsigned long long)(end_ns / 1000), wakes, timer_wakes, irqs, rearms, masks, packets,
           response_transferred, request_got,
           (unsigned long long)(reply_done_ns && request_done_ns ? (reply_done_ns - request_done_ns - reply_at) / 1000 : 0),
           (unsigned long long)(max_awake_ns / 1000), (unsigned long long)(busy_ns * 1000 / (end_ns ? end_ns : 1)),
           certificates, stop_reason, stop_result);
}
static void run(void)
{
    if (!usb0_wait_bind()) abort();
    if (!setjmp(finish)) { a733_usb_poll_enable(true); usb0_service_run(exchange); }
}
int main(void)
{
    /* One second with a connected, idle host. */
    reset(); run(); report("idle-1s");
    /* A 2,064-byte request answered 3 ms later with a 1,160-byte frame, as the OS mailbox does. */
    reset(); end_ns = 50000000; out_left = request_bytes = 2064; rx_armed = 1; rx_deliver = 20000;
    reply_at = 3000000; reply_bytes = 1160; run(); report("request-reply");
    /* A 64 KiB response to a fast host: the owner keeps the share the one-tick yield gave. */
    reset(); end_ns = 100000000; response_bytes = 65536; run(); report("response-64k");
    /* A host that stops reading: the armed packet raises nothing, so the owner sleeps. */
    reset(); end_ns = 1000000000; response_bytes = 4096; host_reads = 0; run(); report("abandoned-read");
    /* A distributor that has not finished the handler's disable when the owner rearms. */
    reset(); end_ns = 50000000; rearm_defer = 3; out_left = request_bytes = 1024; rx_armed = 1; rx_deliver = 20000;
    reply_at = 1000000; reply_bytes = 512; run(); report("rearm-deferred");
    /* One that never finishes it: the owner stops with its interrupt reason within its 1 ms limit. */
    reset(); end_ns = 50000000; rearm_defer = 1000000; run(); report("rearm-stalled");
    return 0;
}
