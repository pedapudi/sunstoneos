#ifndef SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_OS_APPLICATION_H
#include "sunstone_app.h"
#include "sunstone_wait.h"
#include "sunstone_host.h"
#include "FreeRTOS.h"
#include "task.h"
/* Immutable image binding (apps/os/image-tables.c): the registered name and the entry points; all null in an image without
 * an application. */
struct ss_application {
    const char *name;
    void (*init)(void);
    void (*main)(void);
};
extern const struct ss_application ss_application;
/* The fixed result record in image RAM: a struct ss_result and room for the 48-byte failure record, so that a failure
 * publishes without allocating. ss_finish fills it when the result fits; for an application that declares a larger
 * result (ss_result_bytes) it holds SS_RESULT_PUBLISHED and the address and size of the published record, which the OS
 * takes below 4 GiB; a failure overwrites it. */
extern uint8_t ss_result_record[];
#define OS_RESULT_FIXED_BYTES (sizeof(struct ss_result)+sizeof(struct ss_failure))
/* The record the host reads now: the fixed record, or the published one of an application that declared its size. */
const struct ss_result *os_application_result(void);
/* The payload capacity of the record ss_finish fills; 0 before os_result_memory. */
size_t os_application_result_capacity(void);
/* os_large_prepare: take the published record, before the application's tables are built. */
int os_result_memory(void);
/* Allocate the application entry stacks after its init hook has set their sizes. */
int os_large_application_stacks(const uint32_t *bytes, void **stacks, unsigned count);
/* Run-time memory at EL1 (apps/os/large.c), for the memory service (apps/os/memory.c): a umem status. */
struct os_memory_prepare_times { uint64_t zero_ticks, clean_ticks; };
int os_large_acquire(uint64_t bytes, unsigned access, uint64_t heap_end, uint64_t *base,
                     struct os_memory_prepare_times *times);
/* The native memory benchmark's form of ss_memory_acquire, with preparation times in counter ticks. */
int sunstone_memory_acquire_measured(uint64_t bytes, unsigned access, void **base, struct os_memory_prepare_times *times);
int os_large_release(uint64_t base, unsigned held);
/* Memory a device class takes for the application at open (os_memory_held_acquire): mapped with the CPU access given, never
 * with GPU access, and given back only through os_large_release(base, 1). */
int os_large_acquire_held(uint64_t bytes, unsigned access, uint32_t devices, uint64_t *base);
/* os_memory_held_acquire and os_memory_held_release, the memory service's form of both, are in owner-memory.h. */
#include "owner-memory.h"
int os_large_gpu_lease(const void *context, uint64_t address, uint64_t *bytes, unsigned *access);
int os_large_gpu_lease_drop(const void *context, uint64_t address);
void *os_memory_shared_acquire(size_t bytes);
/* The counts of a long run's leak check (apps/os/pools.c): the bytes the ledger's owners hold and the ledger's own entry
 * storage (large.c), and the bytes in the kernel heap's allocated blocks (shared-heap.c). */
void os_ledger_usage(uint64_t *held, uint64_t *meta);
size_t os_heap_in_use(void);
void os_memory_shared_release(void *base);
int os_large_shared_acquire(uint64_t bytes, uint64_t *base);
int os_large_shared_release(uint64_t base);
struct a733_pin_handoff;
struct os_application {
    const char *name;
    int (*pins)(struct a733_pin_handoff *);
    int (*start)(void);
};
extern const struct os_application os_applications[];
extern const unsigned os_application_count;
int os_application_pins(struct a733_pin_handoff *);
int os_application_start(void);
int os_application_prepare(void);
struct pvr_compute_queue;
void os_application_gpu_peer_memory(void);
unsigned os_application_gpu_peer_count(void);
int os_application_gpu_peer_capacity(unsigned *count);
int os_application_gpu_share_bind(struct pvr_compute_queue *);
/* 1 while the board runs and the application has not finished; -1 afterwards. */
int os_application_live(void);
/* 1 once the volume's startup mount has settled: mounted, or no volume (apps/os/storage.c). The application starts
 * after it, and the storage worker wakes the main task (os_application_wake_main) when it holds. */
int os_storage_settled(void);
/* 1 when a task was placed on a Cortex-A76 core before the scheduler started (ss_main_task and the init hook's creations). */
unsigned os_application_activity_generation(void);
int os_application_finished(void);
/* Finished, or suspended by a stop's application step: no application task runs or waits again. */
int os_application_stopped(void);
/* The application's main task; NULL before the application starts. */
TaskHandle_t os_application_main_task(void);
/* Wake the main task from its OS wait, or keep the wake for its next wait (apps/os/application.c). */
void os_application_wake_main(void);
/* The same wake-up for the task that submitted a request, from a task or from an interrupt handler. */
void os_application_wake_task(TaskHandle_t);
/* With the waiter list locked, wake a registered task. Return 0 if it has no wait in progress. */
int os_application_wake_task_locked(TaskHandle_t);
void os_application_wake_task_from_isr(TaskHandle_t,long *woken); /* a BaseType_t pointer */
/* Publish the state before calling changed. A wait subscribes before it tests ready(context).
 * Like os_application_wait_ready, it can also return on another wake or at the deadline. */
enum wake_source {
    WAIT_TASK=0, WAIT_USB=SS_WAIT_USB, WAIT_SERIAL=SS_WAIT_SERIAL,
    WAIT_TIME=SS_WAIT_TIME, WAIT_GPIO=SS_WAIT_GPIO, WAIT_RTC=16
};
int os_application_wait_event(enum wake_source source,uint64_t until,int (*ready)(void *),void *context);
void os_application_changed(enum wake_source source);
void os_application_changed_from_isr(enum wake_source source,long *woken);
/* Publish a change on any UART to the tasks in ss_serial_wait. */
void os_application_serial_changed(void);
void os_application_serial_changed_from_isr(long *woken);
/* The OS wait of the calling task to an absolute time in microseconds (sunstone_deadline_now_us epoch), ended early by a
 * wake-up or when unless() returns nonzero after the wait is registered. */
int os_application_wait_unless(uint64_t until,int (*unless)(void));
/* The same with a condition that takes a context: ready(context) nonzero ends the wait. */
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context);
/* The same with no certificate and no time: for a wait that has outlived the one it was certified for (apps/os/device-owner.c). */
int os_application_wait_overdue(int (*ready)(void *),void *context);
/* The low 32 bits of the return address of the application's latest ss_progress call (0 before the first): where its
 * waiting loop is. The cutoff failure of the return supervisor records it. */
uint32_t os_application_progress_site(void);
void os_application_usb_ready(void);
/* Logs the application main milestone once main has been entered (include/sunstone_log.h). */
void os_application_log_main(void);
int os_application_export_live(void);
/* Reserve the reply pages before building the application's mappings. */
int os_host_memory(void);
/* The OS's reply page, USB0 owner only, and its payload capacity in bytes. */
#define OS_HOST_CONSOLE_PAGE 4096u
struct ss_host_frame *os_host_frame(void);
size_t os_host_frame_bytes(void);
/* The application's request and reply. The application owns its page while preparing its reply. */
int os_host_offer(const struct ss_host_request *);
struct ss_host_frame *os_host_reply(void);
int os_host_abandon(void);
/* Wake the USB0 owner (apps/os/usb0-wait.h): after the application's reply. No effect before the owner starts. */
void os_usb0_notify(void);
void os_host_delivered(void);
int os_capture_start(void);
int os_audio_client_admit(uint32_t);
#endif
