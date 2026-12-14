#ifndef SUNSTONE_OS_H
#define SUNSTONE_OS_H
/* Integrated OS image (docs/os-image.md): the board composition plus a
 * continuous thermal service, optional I2S microphone receive, an optional
 * radio owner (the Wi-Fi station and the Bluetooth controller), one fixed interrupt table and
 * one fixed start list. */
#include "a733_board.h"
#include "os-boot.h"
#include "sunstone_app.h"
#include "sunstone_session.h"
struct a733_native_usb_config;
struct a733_rail_holder;
struct a733_clock_holder;
int os_board_providers_init(const struct a733_native_usb_config *,void (*)(void *),
    struct a733_rail_holder *,unsigned,struct a733_clock_holder *,unsigned);
enum os_pck_media_client { OS_PCK_G2D, OS_PCK_VIDEO_DECODE, OS_PCK_VIDEO_ENCODE, OS_PCK_MEDIA_COUNT };
unsigned os_pck_media_client(enum os_pck_media_client);
/* EL0-safe load hint. True before thermal policy initialization and while
 * throttled or failed. It grants no clock or voltage change. */
int os_thermal_throttled(void);
#include "npu.h"
#include "a733_dma_platform.h"
#include "a733_dma_startup.h"
#include "a733_cpu_clock.h"
/* The OS runs until it is stopped, so a driver configuration's lifetime bound, where the driver's interface has one, is
 * this value: beyond every counter value, as drivers only subtract from it or compare with it. Each wait is bounded by
 * its own operation, and a stop publishes the bound that ends it (os_stop_deadline_us, apps/os/cpu-return.h). */
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
/* DMA0's established facts in the handoff the OS derives: the watchdog owns recovery (A733_DMA_HANDOFF_REQUIRED). */
#define OS_AUDIO_DMA_ESTABLISHED UINT32_C(0x3f)
/* DMA0 is the OS's from startup (apps/os/dma-open.c): Secure EL3 opens it before EL1, sets every channel Non-secure and
 * routes every channel to the CPU, and EL1 adopts it for the RAM-copy service and the I2S stream, which share it through
 * one owner (apps/os/dma.c). */
#define OS_DMA0_CPU_ROUTE UINT32_C(0xffff)
/* DMA0's owner token in the clock registry. */
#define OS_DMA0_OWNER UINT64_C(0x304144534f533733)
/* The RAM-copy service's channel: channel 1, beside the I2S stream's channel 0. */
#define OS_DMA_COPY_CHANNELS UINT16_C(0x0002)
#define OS_DMA_STREAM_CHANNELS UINT16_C(0x0001)
/* The handoff of DMA0 as the EL3 step leaves it, for the given service channels and startup deadline: the board fabric,
 * this boot's generation as the lease, the routes above and the established facts. */
int os_dma0_handoff(uint16_t service_channels,uint64_t deadline_us,struct a733_dma_handoff *out);
/* The services, their ids (OS_SERVICE_*), their start entries, whether each is a core or an optional service, and the
 * supervised tasks' ids (OS_TASK_*) come from one declaration (apps/os/os-services.h). */
#include "os-services.h"
/* An optional service's life (apps/os/services.c). Its start entry creates its tasks at boot; its hardware is touched
 * only after the first open, which the application makes by calling the service (ss_npu_open, ss_capture_open, a
 * socket call, ...). A core service is open from boot.
 * - os_service_open: idempotent, from any task. The first call marks the service started and wakes the owner task the
 *   service registered. 1 once the service runs, 0 while its hardware is coming up, -1 when it failed: its hardware
 *   is absent or its bring-up failed, which fails the open and never the boot.
 * - os_service_started: one atomic load; 1 once opened, also while it is coming up or after it failed.
 * - os_service_owner: the task that os_service_open wakes (a task notification), set before the scheduler starts.
 * - os_service_await: the owner task blocks until its service is opened.
 * - os_service_ready, os_service_absent: the owner publishes the result of its bring-up, and the open's callers see it.
 * The supervisor requires progress only from the tasks of started services. */
struct tskTaskControlBlock;
int os_service_open(enum os_service);
int os_service_started(enum os_service);
int os_service_running(enum os_service);
void os_service_owner(enum os_service,struct tskTaskControlBlock *);
void os_service_await(enum os_service);
void os_service_ready(enum os_service);
void os_service_absent(enum os_service);
/* The worker cores of a main task on main_core, and the one a single extra task takes first (apps/os/application.c). */
uint32_t os_worker_cores(unsigned main_core);
unsigned os_first_worker(unsigned main_core);
unsigned os_preferred_worker(uint32_t candidate_cores);
/* USB0 provider retention records its guard before the generic failure path. */
void board_usb0_provider_fail(void *);

/* Fixed start list entries; each runs at the board hook of the same name. */
struct a733_pin_handoff;
void os_thermal_task(void *);
int os_thermal_task_privileged(void (*)(void *),void *);
int os_thermal_pins(struct a733_pin_handoff *);
int os_thermal_start(void);
struct tskTaskControlBlock;
/* Published before the GPU and gpu-linear startups; immutable after task creation. */
struct tskTaskControlBlock *os_thermal_task_handle(void);
/* IRQ context, from the fixed interrupt table on CPU0. */
void os_thermal_irq(void);
/* Before the scheduler, after the thermal mappings: reads the CPU clock configuration once (apps/os/cpu.c); 0 only
 * when a register read fails. os_cpu_boot_point_ok is 1 afterwards. */
int os_cpu_admit(void);
int os_cpu_boot_point_ok(void);
/* Thermal task, after each thermal step once the policy has its first reading: one bounded CPU clock step, which
 * raises the clusters to the speed bin's top operating points and then follows the thermal level. -1 fails the board. */
struct a733_thermal_policy;
int os_cpu_clock_step(const struct a733_thermal_policy *);
/* Thermal task: 1 when the next owner pass is due within a tick (apps/os/cpu.c). */
int os_cpu_clock_busy(void);
/* EL0-safe: 1 once the boot's raise has finished, whatever its result. */
int os_cpu_clock_ready(void);
/* The RAM-copy service (include/sunstone_dma.h, apps/os/dma.c). The audio service's pool is DMA0's one owner and carries
 * the copy channels: os_audio_dma_pool gives that pool once the stream is bound (NULL before), and os_dma_copy_data the
 * copy buffers that os_dma_memory allocated for it. */
int os_dma_task_privileged(void (*)(void *),void *);
int os_dma_pins(struct a733_pin_handoff *);
int os_dma_start(void);
void os_dma0_irq(void);
int os_dma_return_ready(void);
int os_dma_copy_data(void **,size_t *);
struct a733_dma_pool_session;
struct a733_dma_pool_session *os_audio_dma_pool(void);
/* The header I2C class (include/sunstone_i2c.h, apps/os/i2c.c): every bus the board description routes to the header. A
 * bus is touched only between its open and its close. */
void os_i2c_task(void *);
int os_i2c_task_privileged(void (*)(void *),void *);
int os_i2c_pins(struct a733_pin_handoff *);
int os_i2c_start(void);
void os_i2c_irq_twi0(void);
void os_i2c_irq_twi1(void);
void os_i2c_irq_twi2(void);
void os_i2c_irq_twi3(void);
void os_i2c_irq_s_twi2(void);
/* The serial class (include/sunstone_serial.h, apps/os/serial.c): every UART the board description lists, each with the
 * receive ring and interrupt-event trace its open asks for. A port is touched only between its open and its close.
 * flags: bit 0 normal mode (header pins), bit 1 loopback. */
#include "sunstone_serial.h"
void os_serial_task(void *);
int os_serial_task_privileged(void (*)(void *),void *);
int os_serial_pins(struct a733_pin_handoff *);
int os_serial_start(void);
void os_serial_irq_uart2(void);
void os_serial_irq_uart3(void);
void os_serial_irq_uart4(void);
void os_serial_irq_uart5(void);
void os_serial_irq_uart6(void);
void os_serial_irq_s_uart0(void);
void os_serial_irq_s_uart1(void);
/* The header GPIO and PWM classes (include/sunstone_gpio.h, include/sunstone_pwm.h, apps/os/hio.c). */
#include "sunstone_gpio.h"
#include "sunstone_pwm.h"
void os_hio_task(void *);
int os_hio_task_privileged(void (*)(void *),void *);
int os_hio_pins(struct a733_pin_handoff *);
int os_hio_start(void);
void os_hio_irq(void);
/* The RTC class (include/sunstone_rtc.h, apps/os/rtc.c). */
void os_rtc_task(void *);
int os_rtc_task_privileged(void (*)(void *),void *);
int os_rtc_pins(struct a733_pin_handoff *);
int os_rtc_start(void);
void os_rtc_irq(void);
/* The capture stream (audio-stream.h); its start entry is
 * os_audio_stream_open, which the composition calls with the client's
 * configuration. */
#include "audio-stream.h"
void os_audio_task(void *);
int os_audio_task_privileged(void (*)(void *),void *);
int os_audio_pins(struct a733_pin_handoff *);
void os_audio_irq(void);
/* The radio service's start entry (apps/os/radio.c): it registers the radio's stop step and touches nothing of the
 * module, whose owner and network client tasks main.c creates. */
int os_radio_task_privileged(void (*)(void *),void *);
int os_radio_pins(struct a733_pin_handoff *);
int os_radio_start(void);
/* Open the radio service for the Wi-Fi station: the result of os_service_open(OS_SERVICE_RADIO). The first network
 * call makes it (sunstone_net_call_post). A radio that the Bluetooth controller opened alone, with a plain
 * os_service_open, was built without the station and holds the module at the firmware stage. */
int os_radio_station_open(void);
/* Radio owner task, once the radio service is opened (apps/os/main.c): reads the module's profile and firmware from
 * /sunstone/firmware/ on the volume and starts the module with the owner and client tasks given. 1 started; 0 when
 * the files or the module are absent, which fails the service's open and leaves the module untouched or shut down. */
struct board_radio;
int os_radio_bring_up(struct board_radio *,struct tskTaskControlBlock *owner,struct tskTaskControlBlock *client,
    atomic_uint *watchdog_state);
/* The radio profile that os_radio_bring_up read; NULL before. */
struct board_radio_profile;
const struct board_radio_profile *os_radio_profile(void);
/* The radio owner publishes scan progress and the registered return step's
 * terminal result through this observer. It starts no shutdown of its own. */
struct board_radio;
void os_radio_scan_step(struct board_radio *,int result);
/* The CE owner's unqualified entropy reservoir (apps/os/ce.c), in every image. want: once per consumer task, which the
 * owner notifies after each refill and on a failure; the first call starts the bring-up. 1 registered, 0 not (no owner
 * yet, or no free slot). ready: the reservoir holds at least 128 bytes. bytes: all or nothing, from any task. */
void os_ce_irq(void);
int os_ce_entropy_want(TaskHandle_t waiter);
int os_ce_entropy_ready(void);
int os_ce_entropy_failed(void);
int os_ce_entropy_bytes(void *,uint8_t *,size_t);
void os_ce_entropy_stats(unsigned *blocks,unsigned *irqs,unsigned *wait_wakes,unsigned *wait_deadline_wakes);
/* The board's radio, for the OS services that serve its module's clients (apps/os/main.patch). */
struct board_radio;
struct board_radio *os_board_radio(void);
void os_gpu_client_memory(void);
#define OS_GPU_CLIENT 7u
#define OS_GPU_FIRMWARE_OWNER UINT64_C(0x4f53475055464d31)
#define OS_GPU_SESSION_OWNER UINT32_C(0x4f534731)
#define OS_STOP_DETAIL_GPU_LOSS UINT64_C(0x4750554c)
enum { OS_GPU_CALL_LOST=-1,OS_GPU_CALL_TIMEOUT=-2 };
int os_gpu_queue_task_privileged(void (*)(void *),void *);
int os_gpu_queue_pins(struct a733_pin_handoff *);
int os_gpu_queue_start_entry(void);
void os_gpu_queue_irq(void);
unsigned os_gpu_queue_state(void);
int os_gpu_queue_thermal(void);
int os_gpu_queue_retire(void);
int os_gpu_retire(void);
int os_gpu_return_ready(void);
int os_gpu_return_started(void);
/* The recognizer's capture source: the I2S microphone. */
int os_capture(unsigned g,const uint8_t **wav,size_t *bytes);

/* Resident services after the board's own (apps/board/application.h): the linked application reports as the first of them,
 * then the services of OS_SUPERVISED_ROWS (apps/os/os-services.h), whose ids OS_SERVICE_* are defined there. The
 * supervisor requires progress only from the services the session grants (apps/os/services.c). */
struct os_task_row { const char *name; uint64_t window_us; };
extern const struct os_task_row os_task_rows[OS_TASKS];
/* The application's window, which replaces its row's (ss_progress_window; apps/os/services.c). */
extern uint64_t os_application_window_us;
void board_service_progress(unsigned);
/* Bind this service once to its owning task and fixed deadline slot. A fresh
 * wait certificate supports a separately bounded operation health deadline. */
int board_service_deadline_register(unsigned);
/* Declare the next wait's operation budget, within the admitted session.
 * An alarm may mature normally; the owner must then check the device and
 * report real progress within its service window and this absolute budget. */
int board_service_blocked_until(unsigned,uint64_t);
/* The certificate of a wait that ends at its first argument's time: that end plus the service's window, within the
 * second argument (the caller's own hard cutoff; UINT64_MAX for none) and the session (apps/os/services.c). */
int board_service_blocked_wait(unsigned,uint64_t,uint64_t);
void os_usb0_notify(void);
int os_application_finished(void);
int os_application_succeeded(void);
/* Interval between watchdog renewals while every service is in its window. */
#define OS_RENEW_US 1000000u
/* 1 when every service has fresh progress or a valid bounded wait certificate;
 * 0 on expired/failed/stale state; -1 before every required owner has reported.
 * now_us uses the architectural counter's microsecond epoch. */
int os_services_healthy(uint64_t now_us);
/* Resident WDT0 renewal from the supervising task (watchdog.c); 1 renewed. */
int os_watchdog_reload(void *supervisor);
/* The next WDT0 reset's destination in GP2 (apps/os/watchdog.c): running 1 boots the card again, 0 enters FEL. A card
 * boot (os_boot()->boot_source) that serves asks for the card again; a bench boot always returns to FEL. */
int os_watchdog_policy(void *supervisor,int running);
#endif
