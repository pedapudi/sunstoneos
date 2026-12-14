/* Services and hardware that the virtual OS board does not have, so the
 * image links without them.
 *
 * The session's workload (2, which has no USB host and no radio) selects the
 * tasks that exist: the board starts no Type-C, power, USB host, radio or
 * network task, so none of these functions runs. An entry that does run
 * panics with its name, which turns a workload mismatch into a named stop.
 * Every image links the GPU queue; the virtual board does not (it has no
 * PowerVR GPU and no EL3 fault page, which the GPU owner reads for a previous
 * boot's GPU loss), and answers below as for a session without the GPU grant.
 * The NPU and I2S capture services are linked, as in every image, and their
 * session grants are absent. */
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
int a733_typec_native_init(struct a733_typec_native *n, const struct a733_typec_native_config *c)
{ (void)n; (void)c; ABSENT("typec init"); }
int a733_typec_native_power_poll(struct a733_typec_native *n) { (void)n; ABSENT("typec power poll"); }
int a733_usb2_native_init(struct a733_usb2_native *n, const struct a733_usb2_platform_config *c,
    struct a733_platform_locks *l, void *t, struct device_memory_pool *p,
    struct a733_clock_leases *k, struct a733_rail_leases *r, struct a733_pmic *m,
    struct a733_gpu_resource_manager *g, struct a733_typec *y,
    int (*admit)(void *, const struct a733_usb2_platform_config *), void *context)
{ (void)n; (void)c; (void)l; (void)t; (void)p; (void)k; (void)r; (void)m; (void)g; (void)y; (void)admit; (void)context;
  ABSENT("usb2 init"); }
enum a733_usb2_device_kind a733_usb2_device_kind(struct a733_usb2_native *n) { (void)n; ABSENT("usb2 device kind"); }
void board_host_task(void *unused) { (void)unused; ABSENT("usb host task"); }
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
int board_radio_watchdog(struct board_radio *r, uint64_t *progress, uint64_t *deadline)
{ (void)r; (void)progress; (void)deadline; ABSENT("radio watchdog"); }
/* The radio quiesce's expiry records the radio's trail (apps/os/radio.c); there is no radio here and no trail. */
struct board_radio *os_board_radio(void) { return 0; }
uint32_t board_radio_trail(const struct board_radio *r) { (void)r; return 0; }
int board_radio_profile_runtime(struct board_radio_profile *o, const struct board_radio_profile *i,
    const struct a733_board_session *s, uint8_t d[32])
{ (void)o; (void)i; (void)s; (void)d; ABSENT("radio profile"); }

/* No Bluetooth controller: the radio owner, which would start it, is absent; the route table names its UART line. */
int os_bluetooth_start(void) { return 1; }
int os_bluetooth_task_privileged(void (*entry)(void *), void *context) { (void)entry; (void)context; return 0; }
int os_bluetooth_pins(struct a733_pin_handoff *pins) { return pins != 0; }
void os_bluetooth_irq(void) { ABSENT("bluetooth interrupt"); }

/* No GPU (see the head of this file): each entry answers as apps/os/gpu.c does for a session that does not grant it. */
#include "gpu_queue.h"
#include "perf.h"
struct ss_gpu_share;
struct ss_grant;
int os_gpu_queue_start_entry(void) { return 1; }
int os_gpu_queue_task_privileged(void (*entry)(void *), void *context) { (void)entry; (void)context; return 0; }
int os_gpu_queue_pins(struct a733_pin_handoff *pins) { return pins != 0; }
void os_gpu_queue_irq(void) { ABSENT("GPU interrupt"); }
void os_gpu_client_memory(void) {}
unsigned os_gpu_queue_state(void) { return 0; }
int os_gpu_queue_quiesce(void) { return 1; }
int os_gpu_retire(void) { return 1; }
int os_gpu_share_admit(const struct ss_gpu_share *s, const char *n, unsigned p, const struct ss_grant *g, struct ss_grant *q)
{ (void)s; (void)n; (void)p; (void)g; (void)q; return 0; }
int gpu_queue_wait(struct gpu_queue_context c, struct gpu_queue_record *out, uint32_t ticks)
{ (void)c; (void)out; (void)ticks; return GPU_QUEUE_REFUSED; }
int os_gpu_perf_owner(void) { return 0; }
int os_gpu_perf_ready(void) { return 0; }
enum a733_perf_status os_gpu_perf_action(enum a733_perf_action a, uint32_t v, uint64_t d, int s, struct a733_perf_point *p)
{ (void)a; (void)v; (void)d; (void)s; (void)p; return A733_PERF_REFUSED; }

/* The USB2 host owner and its ledger-backed NC memory (apps/os/client.c, usb-memory.c) are not linked: workload 2 starts
 * no host task, and a failing application's host snapshot is empty. */
struct device_memory_pool *a733_memory_uncached_init(void) { ABSENT("usb host memory"); }
uint32_t os_usb_host_snapshot(void) { return 0; }

/* The returning lifetime's units (apps/os/cpu-return*.c) are not linked: the virtual board's scenarios run the supervised
 * and resident lifetimes, whose paths test os_returning() or os_stop_requested() before any other entry. */
#include "../../apps/os/cpu-return.h"
uint32_t os_cpu_return_entry_refusal;
int os_stop_requested(void) { return 0; }
int os_cpu_return_failing(void) { return 0; }
uint64_t os_stop_deadline_us(void) { return 0; }
int os_cpu_return_pmic_fault(uint32_t site,uint32_t value,const void *caller)
{ (void)site;(void)value;(void)caller;return 0; }
uint64_t os_cpu_return_cutoff(void) { return UINT64_MAX; }
/* The stop routine is in apps/os/cpu-return.c too, which is not linked: its start, which every lifetime now calls,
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

/* The scan producer (apps/os/radio_scan.c) runs in the radio owner, which workload 2 does not start. */
void os_radio_scan_step(struct board_radio *r, int result) { (void)r; (void)result; ABSENT("radio scan"); }

/* The virtual board does not grant the physical radio. */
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
/* The route table also names the Type-C provider's PL9 handler (apps/os/typec-wait.h, linked through the OS patch of
 * the board main); the virtual board has no Type-C port, so nothing raises its line. */
void os_typec_irq(void) { ABSENT("typec interrupt"); }
