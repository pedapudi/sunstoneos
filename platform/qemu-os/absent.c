/* Services and hardware that the virtual OS board does not have, so the
 * image links without them.
 *
 * The OS creates its board tasks on every boot (apps/os/main.c); here the
 * Type-C, power, USB host and radio owners find their hardware absent at once
 * and wait, so no transfer, interrupt or radio entry below runs. An entry that
 * does run panics with its name, which turns a model gap into a named stop.
 * Every image links the GPU queue; the virtual board does not (it has no
 * PowerVR GPU and no EL3 fault page, which the GPU owner reads for a previous
 * boot's GPU loss), and answers below as an idle queue that owns nothing.
 * The NPU and I2S capture services are linked, as in every image. */
#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include "../../apps/board/application.h"
#include "a733_usb_platform_native.h"

#define ABSENT(name) platform_panic("absent service: " name, 0)
int a733_typec_begin(struct a733_typec *t, uint64_t deadline) { (void)t; (void)deadline; ABSENT("typec begin"); }
int a733_typec_poll(struct a733_typec *t) { (void)t; ABSENT("typec poll"); }
void a733_typec_revoke(struct a733_typec *t) { (void)t; }
int a733_typec_snapshot(struct a733_typec *t, struct a733_typec_token *k, uint64_t deadline)
{ (void)t; (void)k; (void)deadline; ABSENT("typec snapshot"); }
/* The OS's start constructs the USB host's owners (apps/os/main.c), which touch the port only once their tasks run,
 * after the first open of the USB host service; no case opens it. */
int a733_typec_native_init(struct a733_typec_native *n, const struct a733_typec_native_config *c)
{ (void)n; (void)c; return 1; }
int a733_typec_native_power_poll(struct a733_typec_native *n) { (void)n; ABSENT("typec power poll"); }
int a733_usb2_native_init(struct a733_usb2_native *n, const struct a733_usb2_platform_config *c,
    struct a733_platform_locks *l, void *t, struct device_memory_pool *p,
    struct a733_clock_leases *k, struct a733_rail_leases *r, struct a733_pmic *m,
    struct a733_gpu_resource_manager *g, struct a733_typec *y,
    int (*admit)(void *, const struct a733_usb2_platform_config *), void *context)
{ (void)n; (void)c; (void)l; (void)t; (void)p; (void)k; (void)r; (void)m; (void)g; (void)y; (void)admit; (void)context;
  return 1; }
uint64_t a733_typec_native_power_next(struct a733_typec_native *n, uint64_t t) { (void)n; (void)t; ABSENT("typec power next"); }
int a733_typec_native_irq_arm(struct a733_typec_native *n, uint64_t deadline) { (void)n; (void)deadline; ABSENT("typec irq arm"); }
int a733_typec_native_stop_requested(struct a733_typec_native *n) { (void)n; return 0; }
int a733_typec_native_provider_stop_poll(struct a733_typec_native *n) { (void)n; ABSENT("typec provider stop"); }
int a733_typec_native_power_stop_poll(struct a733_typec_native *n) { (void)n; ABSENT("typec power stop"); }
enum a733_usb2_device_kind a733_usb2_device_kind(struct a733_usb2_native *n) { (void)n; ABSENT("usb2 device kind"); }
/* The USB host owner's task (apps/os/client.c) waits for the service's first open, which no case makes: the stand-in
 * waits for ever. */
void board_host_task(void *unused) { (void)unused; for (;;) vTaskSuspend(NULL); }
int a733_usb_platform_native_read(void *c, uintptr_t a, uint32_t *v) { (void)c; (void)a; (void)v; return 0; }
int a733_usb_platform_native_write(void *c, uintptr_t a, uint32_t v) { (void)c; (void)a; (void)v; return 0; }

/* No Crypto Engine: its owner (apps/os/ce.c) is not linked, its start creates no task and INTID 200 never fires. */
struct a733_pin_handoff;
int os_ce_start(void) { return 1; }
int os_ce_task_privileged(void (*entry)(void *), void *context) { (void)entry; (void)context; return 0; }
int os_ce_pins(struct a733_pin_handoff *pins) { return pins != 0; }
void os_ce_irq(void) { ABSENT("CE interrupt"); }
/* No radio: workload 2 starts neither the radio owner nor the network client. */
const struct board_radio_chip_id *board_radio_chip_id(void) { return 0; }
int board_radio_startup(struct board_radio *r, struct a733_native_usb *u, struct board_radio_ce_provider *c,
    const void *p, size_t size, const struct board_radio_profile *f, const uint8_t d[32],
    const struct board_radio_chip_id *i, TaskHandle_t owner, TaskHandle_t client, atomic_uint *w)
{ (void)r; (void)u; (void)c; (void)p; (void)size; (void)f; (void)d; (void)i; (void)owner; (void)client; (void)w;
  ABSENT("radio startup"); }
enum board_radio_result board_radio_poll(struct board_radio *r) { (void)r; ABSENT("radio poll"); }
enum board_radio_result board_radio_external_failure(struct board_radio *r) { (void)r; ABSENT("radio failure"); }
int board_radio_client_poll(struct board_radio *r) { (void)r; ABSENT("radio client"); }
int board_radio_client_result(const struct board_radio *r, unsigned *bytes) { (void)r; (void)bytes; ABSENT("radio result"); }
int board_radio_owner_wait(struct board_radio *r, uint64_t caller_limit) { (void)r; (void)caller_limit; ABSENT("radio owner wait"); }
int board_radio_client_wait(struct board_radio *r) { (void)r; ABSENT("radio client wait"); }
enum board_radio_result board_radio_stop_result(struct board_radio *r, enum a733_radio_session_result s)
{ (void)r; (void)s; ABSENT("radio stop result"); }
enum a733_radio_session_result a733_radio_session_poll(struct a733_radio_session *s) { (void)s; ABSENT("radio session poll"); }
int a733_radio_session_stop(struct a733_radio_session *s, uint64_t deadline) { (void)s; (void)deadline; ABSENT("radio session stop"); }
int board_radio_watchdog(struct board_radio *r, uint64_t *progress, uint64_t *deadline)
{ (void)r; (void)progress; (void)deadline; ABSENT("radio watchdog"); }
/* The radio quiesce's expiry records the radio's trail (apps/os/radio.c); there is no radio here and no trail. */
uint32_t board_radio_trail(const struct board_radio *r) { (void)r; return 0; }
int board_radio_profile_runtime(struct board_radio_profile *o, const struct board_radio_profile *i,
    const struct a733_board_session *s, uint8_t d[32])
{ (void)o; (void)i; (void)s; (void)d; ABSENT("radio profile"); }

/* No Bluetooth controller: the radio owner, which would start it, is absent; the route table names its UART line. */
int os_bluetooth_start(void) { return 1; }
int os_bluetooth_task_privileged(void (*entry)(void *), void *context) { (void)entry; (void)context; return 0; }
int os_bluetooth_pins(struct a733_pin_handoff *pins) { return pins != 0; }
void os_bluetooth_irq(void) { ABSENT("bluetooth interrupt"); }

/* No GPU (see the head of this file): each entry answers as an idle queue that owns no performance block. */
#include "gpu_queue.h"
#include "perf.h"
int os_gpu_queue_start_entry(void) { return 1; }
int os_gpu_queue_task_privileged(void (*entry)(void *), void *context) { (void)entry; (void)context; return 0; }
int os_gpu_queue_pins(struct a733_pin_handoff *pins) { return pins != 0; }
void os_gpu_queue_irq(void) { ABSENT("GPU interrupt"); }
void os_gpu_client_memory(void) {}
unsigned os_gpu_queue_state(void) { return 0; }
int os_gpu_queue_quiesce(void) { return 1; }
int os_gpu_retire(void) { return 1; }
int gpu_queue_wait(struct gpu_queue_context c, struct gpu_queue_record *out, uint32_t ticks)
{ (void)c; (void)out; (void)ticks; return GPU_QUEUE_REFUSED; }
int os_gpu_perf_owner(void) { return 0; }
int os_gpu_perf_ready(void) { return 0; }
enum a733_perf_status os_gpu_perf_action(enum a733_perf_action a, uint32_t v, uint64_t d, int s, struct a733_perf_point *p)
{ (void)a; (void)v; (void)d; (void)s; (void)p; return A733_PERF_REFUSED; }

/* The USB2 host owner and its ledger-backed NC memory (apps/os/client.c, usb-memory.c) are not linked: workload 2 starts
 * no host task, and a failing application's host snapshot is empty. */
struct device_memory_pool *a733_memory_uncached_init(void) { static char pool; return (struct device_memory_pool *)&pool; }
uint32_t os_usb_host_snapshot(void) { return 0; }
/* The USB0 owner (apps/os/usb0.c) is not linked: board.c's fixed-state transport has no provider to fail. */
void board_usb0_provider_fail(void *context) { (void)context; ABSENT("usb0 provider failure"); }
/* Nor its stop registration (apps/os/client.c): there is no host controller to quiesce. Nor the USB2 interrupt's
 * binding (apps/board/host_irq.c), which reads the A733 distributor's state for its line: the line never fires here. */
int os_usb_quiesce_start(void) { return 1; }
int board_host_irq_bind(void) { return 1; }
void board_host_irq(void) { ABSENT("usb2 interrupt"); }
int board_host_irq_before(void) { ABSENT("usb2 interrupt before"); }
int board_host_irq_after(void) { ABSENT("usb2 interrupt after"); }
void board_host_irq_wait(void) { ABSENT("usb2 interrupt wait"); }
void board_host_irq_stop(void) {}
int board_host_irq_retire(uint64_t deadline) { (void)deadline; return 1; }
int board_host_irq_deadline_init(void) { return 1; }
/* No GPU, so no GPU share is admitted. Its header checks the stand-in's signature. */
#include "../../apps/os/gpu-share.h"
int os_gpu_share_admit(const struct ss_gpu_share *s, const char *n, unsigned p, uint32_t main_core, uint32_t worker_cores,
                       uint32_t *peer_core)
{ (void)s; (void)n; (void)p; (void)main_core; (void)worker_cores; (void)peer_core; return 0; }
void board_host_irq_schedule(uint64_t deadline, int ready) { (void)deadline; (void)ready; }

/* The CPU-return units (apps/os/cpu-return*.c) are not linked: no stop command reaches the virtual board, and the paths
 * that would use them test os_stop_requested() before any other entry. */
#include "../../apps/os/cpu-return.h"
uint32_t os_cpu_return_entry_refusal;
int os_stop_requested(void) { return 0; }
int os_cpu_return_failing(void) { return 0; }
uint64_t os_stop_deadline_us(void) { return 0; }
int os_cpu_return_pmic_fault(uint32_t site,uint32_t value,const void *caller)
{ (void)site;(void)value;(void)caller;return 0; }
uint64_t os_cpu_return_cutoff(void) { return UINT64_MAX; }
int os_cpu_return_owner_failure(uint32_t site,uint32_t value,const void *caller) { (void)site;(void)value;(void)caller;return 0; }
void os_cpu_return_pmic(void) {}
int os_stop_supervise(void *supervisor) { (void)supervisor; ABSENT("stop supervise"); }
/* The stop routine is in apps/os/cpu-return.c too, which is not linked: its start, which every boot calls,
 * registers nothing here, no stop command is taken, no terminal needs EL1, and a CRITICAL reading takes the thermal
 * owner's failure path. */
int os_cpu_return_start(void) { return 1; }
int os_cpu_return_task_privileged(void (*entry)(void *), void *context) { (void)entry; (void)context; return 0; }
int os_stop_acceptable(enum os_stop_target t) { (void)t; return 0; }
int os_stop_request(enum os_stop_target t) { (void)t; return 0; }
int os_stop_critical(uint32_t site, uint32_t value, const void *caller) { (void)site; (void)value; (void)caller; return 0; }
void os_cpu_return_begin(const uint8_t *data, size_t bytes) { (void)data; (void)bytes; ABSENT("cpu return begin"); }
void os_cpu_return_thermal_done(void) { ABSENT("cpu return thermal"); }
int os_cpu_return_devices_ready(void) { ABSENT("cpu return devices"); }
int os_cpu_return_entry_guard(const struct a733_cpu_clock *c, const struct a733_thermal_policy *p, uint64_t now,
    int (*read)(void *, uintptr_t, uint32_t *), void *context)
{ (void)c; (void)p; (void)now; (void)read; (void)context; ABSENT("cpu return entry guard"); }

/* The scan producer (apps/os/radio_scan.c) runs in the radio owner, which finds no radio here. */
void os_radio_scan_step(struct board_radio *r, int result) { (void)r; (void)result; ABSENT("radio scan"); }

/* The virtual board has no physical radio. */
struct board_radio;
int board_radio_shutdown(struct board_radio *radio,uint64_t deadline)
{ (void)radio;(void)deadline;return 0; }

/* The virtual board has no SD controller. An application that lists
 * sunstone-a733-os-sd in its LIBRARIES links the card interrupt route
 * (apps/os/image-tables.c); no interrupt reaches this entry. */
void os_sd_irq(void) { ABSENT("sd interrupt"); }

/* The fixed-state USB transport (board.c) has no controller: the route table
 * names the USB0 handler, and nothing raises its line. The transport carries
 * no requests, so the wake-ups of the real owner have nothing to wake. */
void os_usb0_irq(void) { ABSENT("usb0 interrupt"); }
void os_usb0_notify(void) {}
void os_usb0_lease_renewed(void) {}
