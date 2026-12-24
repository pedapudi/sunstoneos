/* The OS services: the one declaration of each service, its entry in the fixed start list, whether it is a core service
 * (its hardware starts at boot) or an optional one (its hardware starts on the first open or call), and the tasks the
 * supervisor watches. Everything else is derived from these rows: the service ids, the start list
 * (apps/os/image-tables.c), the supervision table and the progress the supervisor requires (apps/os/services.c), and the
 * image's deadline-owner slots (OS_DEADLINE_OWNERS).
 *
 * A core service that fails to start fails the boot. An optional service creates its tasks at boot unless disabled and
 * touches its hardware only after os_service_open; one whose hardware is absent fails its open and never the boot.
 *
 * Python reads the rows as written: one X(...) per line, arguments separated by commas, no nested parentheses except in
 * a macro name the rows already use. This header declares no functions, so host models can include it alone. */
#ifndef SUNSTONE_OS_SERVICES_H
#define SUNSTONE_OS_SERVICES_H

/* The build options that still select a service's code. OS_WITH_x(...) is its arguments when the option is on and
 * nothing when it is off; each goes when its option goes (docs/designs/one-os-image.md). */
#define OS_ALWAYS(...) __VA_ARGS__
/* The video decoder service is an object library (SUNSTONE_A733_OS_VIDEO_DECODE): an image links it when its application
 * lists sunstone-a733-os-video-decode in LIBRARIES. */
#ifdef SUNSTONE_A733_OS_VIDEO_DECODE
#define OS_WITH_VIDEO_DECODE(...) __VA_ARGS__
#else
#define OS_WITH_VIDEO_DECODE(...)
#endif
/* The video encoder service likewise (SUNSTONE_A733_OS_VIDEO_ENCODE): an image links it when its application lists
 * sunstone-a733-os-video-encode in LIBRARIES. */
#ifdef SUNSTONE_A733_OS_VIDEO_ENCODE
#define OS_WITH_VIDEO_ENCODE(...) __VA_ARGS__
#else
#define OS_WITH_VIDEO_ENCODE(...)
#endif
#ifdef SUNSTONE_TLBI_ISSUER
#define OS_WITH_TLBI(...) __VA_ARGS__
#else
#define OS_WITH_TLBI(...)
#endif
/* The SSH service (apps/os/ssh.c, include/sunstone_ssh.h): an image links it when its application lists
 * sunstone-a733-os-ssh in LIBRARIES. */
#ifdef SUNSTONE_A733_OS_SSH
#define OS_WITH_SSH(...) __VA_ARGS__
#else
#define OS_WITH_SSH(...)
#endif
/* Device groups the build can omit. */
#ifdef SUNSTONE_OMIT_RADIO
#define OS_WITH_RADIO(...)
#else
#define OS_WITH_RADIO OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_BLUETOOTH
#define OS_WITH_BLUETOOTH(...)
#else
#define OS_WITH_BLUETOOTH OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_GPU
#define OS_WITH_GPU(...)
#else
#define OS_WITH_GPU OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_NPU
#define OS_WITH_NPU(...)
#else
#define OS_WITH_NPU OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_DISPLAY
#define OS_WITH_DISPLAY(...)
#else
#define OS_WITH_DISPLAY OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_CAMERA
#define OS_WITH_CAMERA(...)
#else
#define OS_WITH_CAMERA OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_PCIE
#define OS_WITH_PCIE(...)
#else
#define OS_WITH_PCIE OS_ALWAYS
#endif
#ifdef SUNSTONE_OMIT_DEINTERLACE
#define OS_WITH_DEINTERLACE(...)
#else
#define OS_WITH_DEINTERLACE OS_ALWAYS
#endif
/* X(NAME, name, prefix, start, with, owners, class): a service (OS_SERVICE_NAME is its id) and its entry of the fixed
 * start list, in list order, before the application's own (apps/os/start.c). The entry's functions are
 * prefix_pins and start. They register pins and providers before the scheduler. Boot-selectable services defer task
 * creation to prefix_launch. class is OS_CORE or OS_OPTIONAL. owners counts tasks that register a deadline owner
 * (sunstone_deadline_register): the tasks the service creates, and the tasks those tasks
 * create. The count assumes that each creation call creates one task. checks/deadline-owners.py derives the same number
 * from the linked code of each image and refuses a column that differs. The dma row creates the single owner task
 * shared by DMA0 and I2S0 audio capture (apps/os/dma.c, apps/os/audio.c), so audio counts 0. The npu row counts the queue's idle power owner, which the queue's open starts.
 * The large row counts none. The sd row's task, the SD0 owner, registers when it opens the card for the first storage
 * call. The board's own tasks (apps/os/main.c) are not start entries: the PMIC and USB0 are core, and the USB host
 * (Type-C, port power, USB2) and the radio (owner and network client) are the optional services USB_HOST and RADIO. */
#ifdef SUNSTONE_MICROPYTHON
#define OS_SSH_DEADLINE_OWNERS 1u
#else
#define OS_SSH_DEADLINE_OWNERS 0u
#endif
#define OS_CORE 1
#define OS_OPTIONAL 0
#define OS_SERVICE_ROWS(X) \
    X(THERMAL, "thermal", os_thermal, os_thermal_start, OS_ALWAYS, 1, OS_CORE) \
    X(LARGE, "large", os_large, os_large_start, OS_ALWAYS, 0, OS_CORE) \
    X(CE, "ce", os_ce, os_ce_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(TLBI, "tlbi", os_tlbi, os_tlbi_start, OS_WITH_TLBI, 1, OS_CORE) \
    X(NPU, "npu", os_npu, os_npu_start, OS_WITH_NPU, 4, OS_OPTIONAL) \
    X(AUDIO, "audio", os_audio, os_capture_start, OS_ALWAYS, 0, OS_OPTIONAL) \
    X(DMA, "dma", os_dma, os_dma_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(RADIO, "radio", os_radio, os_radio_start, OS_WITH_RADIO, 0, OS_OPTIONAL) \
    X(BLUETOOTH, "bluetooth", os_bluetooth, os_bluetooth_start, OS_WITH_BLUETOOTH, 0, OS_OPTIONAL) \
    X(I2C, "i2c", os_i2c, os_i2c_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(SERIAL, "serial", os_serial, os_serial_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(HIO, "hio", os_hio, os_hio_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(RTC, "rtc", os_rtc, os_rtc_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(G2D, "g2d", os_g2d, os_g2d_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(VIDEO_DECODE, "video-decode", os_video_decode, os_video_decode_start, OS_WITH_VIDEO_DECODE, 1, OS_OPTIONAL) \
    X(VIDEO_ENCODE, "video-encode", os_video_encode, os_video_encode_start, OS_WITH_VIDEO_ENCODE, 1, OS_OPTIONAL) \
    X(GPU, "gpu-queue", os_gpu_queue, os_gpu_queue_start_entry, OS_WITH_GPU, 1, OS_OPTIONAL) \
    X(SD, "sd", os_sd, os_sd_start, OS_ALWAYS, 1, OS_CORE) \
    X(STORAGE, "storage", os_storage, os_storage_start, OS_ALWAYS, 0, OS_CORE) \
    X(SSH, "ssh", os_ssh, os_ssh_start, OS_WITH_SSH, OS_SSH_DEADLINE_OWNERS, OS_OPTIONAL) \
    X(ADC, "adc", os_adc, os_adc_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(SPI, "spi", os_spi, os_spi_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(DEINTERLACE, "deinterlace", os_deinterlace, os_deinterlace_start, OS_WITH_DEINTERLACE, 1, OS_OPTIONAL) \
    X(PCIE, "pcie", os_pcie, os_pcie_start, OS_WITH_PCIE, 1, OS_OPTIONAL) \
    X(CAMERA, "camera", os_camera, os_camera_start, OS_WITH_CAMERA, 1, OS_OPTIONAL) \
    X(DISPLAY, "display", os_display, os_display_start, OS_WITH_DISPLAY, 1, OS_OPTIONAL) \
    X(CONSOLE, "console", os_console, os_console_start, OS_ALWAYS, 0, OS_CORE)
/* Every row has an id in every image, linked or not, so that the core and the separately built service libraries
 * agree on the numbers. The optional service of the board's USB host tasks follows the rows' ids. */
#define OS_SERVICE_ID_(NAME, name, prefix, start, with, owners, class) OS_SERVICE_##NAME,
enum os_service { OS_SERVICE_ROWS(OS_SERVICE_ID_) OS_SERVICE_USB_HOST, OS_SERVICE_COUNT };

/* Activation lasts for the boot. Closing a device does not reset its service. */
enum os_activation { OS_UNSTARTED, OS_REQUESTED, OS_READY, OS_FAILED };
enum os_activation os_service_status(enum os_service);

/* X(NAME, name, window_us, service, with): a task the supervisor watches, after the board's five and the application
 * (OS_TASK_NAME, in this order). It must report within window_us once its service has started
 * (os_service_started(service)); OS_SERVICE_COUNT names no service: the task reports from boot. A core service's task
 * reports from boot and stops being watched once a device fault fails its service (thermal: apps/os/thermal.c). Every id
 * is in every image.
 * The Bluetooth controller service runs on the radio owner and reports as RADIO. */
#define OS_SUPERVISED_ROWS(X) \
    X(THERMAL, "thermal", 1000000, OS_SERVICE_THERMAL, OS_ALWAYS) \
    X(NPU, "npu", 5000000, OS_SERVICE_NPU, OS_ALWAYS) \
    X(RADIO, "radio", 1000000, OS_SERVICE_RADIO, OS_ALWAYS) \
    X(NETWORK, "network", 1000000, OS_SERVICE_RADIO, OS_ALWAYS)

/* What the rows define. The supervised tasks' ids: the board's five (apps/os/board.h BOARD_SERVICE_*), the
 * application, then the rows. */
#define OS_TASK_ID_(NAME, name, window_us, service, with) with(OS_TASK_##NAME,)
enum { OS_TASK_APPLICATION = 5, OS_SUPERVISED_ROWS(OS_TASK_ID_) OS_TASKS };
/* The supervised tasks whose first work waits for the storage service's startup pass: the radio's bring-up reads the
 * module's profile and firmware from the volume (apps/os/radio.c), and the network client waits for that bring-up. Their
 * windows start when the pass settles (os_storage_settled_us), or at their service's open if that is later. Bluetooth
 * opens the radio before the scheduler starts, so a window from the open alone would count the card's open and mount
 * (a full tuning sweep among them) against the radio, which can do nothing until they end. */
#define OS_TASKS_AFTER_VOLUME ((1u << OS_TASK_RADIO) | (1u << OS_TASK_NETWORK))
/* The deadline owners of the image, one slot each (runtime/deadline.c): every task that can register one. The image's
 * own tables size the slots from this sum (apps/os/image-tables.c), since only they see the services that the image
 * links per application (the video decoder and encoder). The terms:
 * - each linked start entry's owners column (the dma entry creates the one owner task shared by DMA0 and I2S0);
 * - the board's seven registering tasks (apps/os/main.c): board-usb0 (apps/os/usb0-wait.h), board-typec and
 *   board-power (apps/os/typec-wait.h), board-usb2, board-radio, board-net and board-watchdog, the supervisor.
 *   board-pmic registers none;
 * - the supervised application's main task (apps/os/application.c);
 * - the background load's tasks (runtime/bg_load.c), a measurement option;
 * - the latency diagnostic's wake tasks in its precise mode (apps/latency/workload.c), a measurement option. */
#ifndef SUNSTONE_OMIT_RADIO
#define OS_BOARD_DEADLINE_OWNERS 7u
#else
#define OS_BOARD_DEADLINE_OWNERS 5u
#endif
#define OS_APPLICATION_DEADLINE_OWNERS 1u
#ifdef SUNSTONE_BG_LOAD
#include "sunstone_bg_count.h"
#define OS_BG_DEADLINES SUNSTONE_BG_TASKS
#else
#define OS_BG_DEADLINES 0u
#endif
/* The latency diagnostic's precise mode registers its eight wake tasks, one per core (apps/latency/workload.c,
 * latency_workload_init); checks/deadline-owners.py counts them from the wake task's TCB array. */
#define OS_LATENCY_PRECISE_OWNERS 8u
#ifdef SUNSTONE_LATENCY_PRECISE
#define OS_LATENCY_DEADLINES OS_LATENCY_PRECISE_OWNERS
#else
#define OS_LATENCY_DEADLINES 0u
#endif
#define OS_START_OWNERS_(NAME, name, prefix, start, with, owners, class) with((owners) +)
#define OS_DEADLINE_OWNERS (OS_SERVICE_ROWS(OS_START_OWNERS_) 0u + \
    OS_BOARD_DEADLINE_OWNERS + OS_APPLICATION_DEADLINE_OWNERS + OS_BG_DEADLINES + \
    OS_LATENCY_DEADLINES)
/* The supervision table's rows after the application's, and the service each one follows, indexed by task id. Of the
 * board's five, the PMIC and USB0 report from boot and Type-C, power and USB2 once the USB host has started. */
#define OS_TASK_ENTRY_(NAME, name, window_us, service, with) with({name, window_us},)
#define OS_TASK_TABLE OS_SUPERVISED_ROWS(OS_TASK_ENTRY_)
#define OS_TASK_SERVICE_(NAME, name, window_us, service, with) with([OS_TASK_##NAME] = (service),)
#define OS_TASK_SERVICES {[0] = OS_SERVICE_COUNT, [1] = OS_SERVICE_COUNT, [2] = OS_SERVICE_USB_HOST, [3] = OS_SERVICE_USB_HOST, \
    [4] = OS_SERVICE_USB_HOST, [OS_TASK_APPLICATION] = OS_SERVICE_COUNT, OS_SUPERVISED_ROWS(OS_TASK_SERVICE_)}
/* The start list's entries and their prototypes (struct os_application, apps/os/application.h). */
#define OS_START_PROTOTYPE_(NAME, name, prefix, start, with, owners, class) \
    int prefix##_pins(struct a733_pin_handoff *); int start(void);
#define OS_START_PROTOTYPES OS_SERVICE_ROWS(OS_START_PROTOTYPE_)
#define OS_START_ENTRY_(NAME, name, prefix, start, with, owners, class) with({name, prefix##_pins, start},)
#define OS_START_TABLE OS_SERVICE_ROWS(OS_START_ENTRY_)
/* Only the final image sees the full set of application-selected providers. */
#define OS_LINKED_NAME_(NAME, name, prefix, start, with, owners, class) with([OS_SERVICE_##NAME] = name,)
#define OS_LINKED_NAMES {OS_SERVICE_ROWS(OS_LINKED_NAME_) [OS_SERVICE_USB_HOST] = "usb2"}
#define OS_SERVICE_CLASS_(NAME, name, prefix, start, with, owners, class) [OS_SERVICE_##NAME] = (class),
#define OS_SERVICE_CLASSES {OS_SERVICE_ROWS(OS_SERVICE_CLASS_) [OS_SERVICE_USB_HOST] = OS_OPTIONAL}

/* OS task priorities. Every OS task creation in apps/os/ takes its priority from this table.
 *
 * Call-dependency rule: an OS owner runs at or above the base priority of every OS task that calls it and waits for it.
 * Real call edges are checked at runtime on every submit/call path (include/os_priority_order.h: os_owner_priority_check
 * in a733_power_domains_native.c, storage.c, sd_owner.c, board-radio.c, bluetooth.c, ce.c, client.c, typec_native.c,
 * npu_service.c, npu.c, gpu_queue.c, pvr_gpu_service.c, and through os_owner_lend in device-owner.c, ssh.c,
 * python-service.c, storage.c, sd_owner.c, bluetooth.c, npu.c, tcp.c and pvr_gpu_service.c). An application's task is
 * exempt: it may run above the owner, and where it waits it lends the owner its priority. apps/os/image-tables.c
 * enforces the band boundaries and the strict radio-over-client rule at build time.
 *
 * Levels (kernel/scheduler/bands.h groups them into reschedule bands):
 *   0: idle
 *   1: an application's main task when the application does not choose (OS_PRIORITY_APPLICATION, below every OS task)
 *   2: network client (strictly below board-radio) and console
 *   3: compute and higher-level services (SSH, MicroPython, video decode/encode, NPU app/power)
 *   4: I/O, storage, power and device owners (including board-pmic, board-typec, board-power)
 *   5: real-time DMA0 / I2S0 audio capture owner (never calls PMIC; preempts 0.8 ms PMIC bus steps on core 0)
 *   6: supervisor (board-watchdog)
 *   7: CPU return stop terminals
 * An application task may take any level from 0 to configMAX_PRIORITIES - 1, at, between or above these
 * (docs/designs/scheduler-realtime.md, "Priorities"); nothing lowers it. */
enum { OS_PRIORITY_APPLICATION = 1u, OS_PRIORITY_BOARD_WATCHDOG = 6u, OS_PRIORITY_CPU_RETURN = 7u };
#define OS_OWNER_PRIORITY_ROWS(X) \
    X(BOARD_NET, 2u) \
    X(CONSOLE, 2u) \
    X(PYTHON, 3u) \
    X(SSH, 3u) \
    X(VIDEO_DECODE, 3u) \
    X(VIDEO_ENCODE, 3u) \
    X(NPU_APP, 3u) \
    X(NPU_POWER, 3u) \
    X(BOARD_PMIC, 4u) \
    X(BOARD_TYPEC, 4u) \
    X(BOARD_POWER, 4u) \
    X(STORAGE, 4u) \
    X(SD, 4u) \
    X(BOARD_RADIO, 4u) \
    X(BOARD_USB0, 4u) \
    X(BOARD_USB2, 4u) \
    X(THERMAL, 4u) \
    X(CE, 4u) \
    X(TLBI, 4u) \
    X(NPU_BOOT, 4u) \
    X(NPU_SERVICE, 4u) \
    X(GPU, 4u) \
    X(I2C, 4u) \
    X(SERIAL, 4u) \
    X(HIO, 4u) \
    X(RTC, 4u) \
    X(G2D, 4u) \
    X(ADC, 4u) \
    X(SPI, 4u) \
    X(DEINTERLACE, 4u) \
    X(PCIE, 4u) \
    X(CAMERA, 4u) \
    X(DISPLAY, 4u) \
    X(DMA, 5u)

#define OS_PRIORITY_ENUM_(NAME, prio) OS_PRIORITY_##NAME = (prio),
enum { OS_OWNER_PRIORITY_ROWS(OS_PRIORITY_ENUM_) };

#define OS_CHECK_OWNER_BOUNDS_(NAME, prio) \
    _Static_assert((OS_PRIORITY_##NAME) > OS_PRIORITY_APPLICATION && \
                   (OS_PRIORITY_##NAME) < OS_PRIORITY_BOARD_WATCHDOG, \
                   "every OS service priority must lie strictly above the default application level and below board-watchdog");
#define OS_OWNER_PRIORITY_ASSERTS(max_prio) \
    _Static_assert(OS_PRIORITY_BOARD_WATCHDOG > OS_PRIORITY_APPLICATION && \
                   OS_PRIORITY_CPU_RETURN > OS_PRIORITY_BOARD_WATCHDOG && \
                   OS_PRIORITY_CPU_RETURN < (max_prio), \
                   "watchdog and stop terminal priorities must sit strictly above services and below configMAX_PRIORITIES"); \
    _Static_assert(OS_PRIORITY_BOARD_RADIO > OS_PRIORITY_BOARD_NET, \
                   "network client strictly below radio owner; equal priority stalled uploads for 120 ms"); \
    OS_OWNER_PRIORITY_ROWS(OS_CHECK_OWNER_BOUNDS_)
#endif
