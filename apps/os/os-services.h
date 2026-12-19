/* The OS services: the one declaration of each service, its entry in the fixed start list, whether it is a core service
 * (its hardware starts at boot) or an optional one (its hardware starts on the first open or call), and the tasks the
 * supervisor watches. Everything else is derived from these rows: the service ids, the start list
 * (apps/os/image-tables.c), the supervision table and the progress the supervisor requires (apps/os/services.c), and the
 * image's deadline-owner slots (OS_DEADLINE_OWNERS).
 *
 * Every linked service is available to the application: there is nothing to declare or grant. A core service that fails
 * to start fails the boot, because the OS cannot run without it. An optional service creates its tasks at boot and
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
/* X(NAME, name, prefix, start, with, owners, class): a service (OS_SERVICE_NAME is its id) and its entry of the fixed
 * start list, in list order, before the application's own (apps/os/start.c). The entry's functions are
 * prefix_pins and start; they run before the scheduler, declare the service's pins and create its
 * tasks. class is OS_CORE or OS_OPTIONAL (above). owners is the number of tasks the entry can create whose entry function
 * registers a deadline owner (sunstone_deadline_register): the tasks its start function creates, and the tasks those tasks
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
    X(NPU, "npu", os_npu, os_npu_start, OS_ALWAYS, 4, OS_OPTIONAL) \
    X(AUDIO, "audio", os_audio, os_capture_start, OS_ALWAYS, 0, OS_OPTIONAL) \
    X(DMA, "dma", os_dma, os_dma_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(RADIO, "radio", os_radio, os_radio_start, OS_ALWAYS, 0, OS_OPTIONAL) \
    X(BLUETOOTH, "bluetooth", os_bluetooth, os_bluetooth_start, OS_ALWAYS, 0, OS_OPTIONAL) \
    X(I2C, "i2c", os_i2c, os_i2c_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(SERIAL, "serial", os_serial, os_serial_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(HIO, "hio", os_hio, os_hio_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(RTC, "rtc", os_rtc, os_rtc_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(G2D, "g2d", os_g2d, os_g2d_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(VIDEO_DECODE, "video-decode", os_video_decode, os_video_decode_start, OS_WITH_VIDEO_DECODE, 1, OS_OPTIONAL) \
    X(VIDEO_ENCODE, "video-encode", os_video_encode, os_video_encode_start, OS_WITH_VIDEO_ENCODE, 1, OS_OPTIONAL) \
    X(GPU, "gpu-queue", os_gpu_queue, os_gpu_queue_start_entry, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(SD, "sd", os_sd, os_sd_start, OS_ALWAYS, 1, OS_CORE) \
    X(STORAGE, "storage", os_storage, os_storage_start, OS_ALWAYS, 0, OS_CORE) \
    X(SSH, "ssh", os_ssh, os_ssh_start, OS_WITH_SSH, OS_SSH_DEADLINE_OWNERS, OS_OPTIONAL) \
    X(ADC, "adc", os_adc, os_adc_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(SPI, "spi", os_spi, os_spi_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(DEINTERLACE, "deinterlace", os_deinterlace, os_deinterlace_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(PCIE, "pcie", os_pcie, os_pcie_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(CAMERA, "camera", os_camera, os_camera_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(DISPLAY, "display", os_display, os_display_start, OS_ALWAYS, 1, OS_OPTIONAL) \
    X(CONSOLE, "console", os_console, os_console_start, OS_ALWAYS, 0, OS_CORE)
/* Every row has an id in every image, linked or not, so that the core and the separately built service libraries
 * agree on the numbers. The optional service of the board's USB host tasks follows the rows' ids. */
#define OS_SERVICE_ID_(NAME, name, prefix, start, with, owners, class) OS_SERVICE_##NAME,
enum os_service { OS_SERVICE_ROWS(OS_SERVICE_ID_) OS_SERVICE_USB_HOST, OS_SERVICE_COUNT };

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
#define OS_BOARD_DEADLINE_OWNERS 7u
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
#define OS_SERVICE_CLASS_(NAME, name, prefix, start, with, owners, class) [OS_SERVICE_##NAME] = (class),
#define OS_SERVICE_CLASSES {OS_SERVICE_ROWS(OS_SERVICE_CLASS_) [OS_SERVICE_USB_HOST] = OS_OPTIONAL}

/* OS task priorities derived from synchronous call-wait dependencies (OS_OWNER_WAIT_ROWS).
 * Every OS task creation in apps/os/ takes its priority from this table, and apps/os/image-tables.c enforces every
 * edge at compile time so a priority inversion refuses the build.
 *
 * Bands (kernel/scheduler/bands.h): 0 idle, 1 application cap, 2-3 lower OS and compute owners, 4-5 I/O owners,
 * 6 supervisor, 7 stop terminals.
 *
 * Exception: BOARD_PMIC stays at 3 while its power steps still busy-spin up to 1 ms (A733_POWER_PMIC_SPIN_US); its
 * callers sleep while waiting for it rather than spinning. */
enum { OS_PRIORITY_APPLICATION = 1u, OS_PRIORITY_BOARD_WATCHDOG = 6u, OS_PRIORITY_CPU_RETURN = 7u };
#define OS_OWNER_PRIORITY_ROWS(X) \
    X(BOARD_NET, 2u) \
    X(CONSOLE, 2u) \
    X(PYTHON, 2u) \
    X(BOARD_PMIC, 3u) \
    X(SSH, 3u) \
    X(VIDEO_DECODE, 3u) \
    X(VIDEO_ENCODE, 3u) \
    X(NPU_APP, 3u) \
    X(NPU_POWER, 3u) \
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
    X(BOARD_TYPEC, 5u) \
    X(BOARD_POWER, 5u) \
    X(DMA, 5u)

#define OS_PRIORITY_ENUM_(NAME, prio) OS_PRIORITY_##NAME = (prio),
enum { OS_OWNER_PRIORITY_ROWS(OS_PRIORITY_ENUM_) };

/* X(CALLER, CALLEE, STRICT, REASON): every synchronous owner call edge (notification wait, no mutex priority
 * inheritance), plus strict ordering edges required by scheduling containment:
 *   STRICT == 0: OS_PRIORITY_CALLEE >= OS_PRIORITY_CALLER (no priority inversion across notification waits)
 *   STRICT == 1: OS_PRIORITY_CALLEE >  OS_PRIORITY_CALLER (strictly outranks on a shared core)
 * BOARD_PMIC (3) is omitted until its 1 ms busy-spin becomes a deadline wait. */
#define OS_OWNER_WAIT_ROWS(X) \
    X(BOARD_NET, BOARD_RADIO, 1, "network client strictly below radio owner; equal priority stalled uploads for 120 ms") \
    X(SSH, BOARD_RADIO, 1, "SSH runs strictly below the Wi-Fi network owner") \
    X(SSH, STORAGE, 0, "SSH calls storage synchronously for files, keys and settings") \
    X(SSH, CE, 0, "SSH draws TRNG entropy from CE") \
    X(CONSOLE, BOARD_USB0, 0, "console writes through USB0") \
    X(CONSOLE, STORAGE, 0, "console setup commands call storage synchronously") \
    X(PYTHON, STORAGE, 0, "MicroPython reads and writes files through storage") \
    X(PYTHON, BOARD_RADIO, 0, "MicroPython sockets call the radio owner") \
    X(BOARD_RADIO, STORAGE, 0, "radio bring-up reads firmware and profiles synchronously from storage") \
    X(BOARD_RADIO, CE, 0, "radio station draws TRNG entropy from CE") \
    X(STORAGE, SD, 0, "storage submits sector transfers synchronously to sd-owner") \
    X(NPU_APP, NPU_BOOT, 0, "NPU client waits on NPU bootstrap") \
    X(NPU_APP, NPU_SERVICE, 0, "NPU client calls NPU runtime service") \
    X(VIDEO_DECODE, BOARD_RADIO, 1, "I/O network owner outranks video decode compute on the elastic pool") \
    X(VIDEO_ENCODE, BOARD_RADIO, 1, "I/O network owner outranks video encode compute on the elastic pool") \
    X(BOARD_WATCHDOG, CPU_RETURN, 1, "stop terminals outrank the supervisor")

#define OS_CHECK_OWNER_BOUNDS_(NAME, prio) \
    _Static_assert((OS_PRIORITY_##NAME) > OS_PRIORITY_APPLICATION && \
                   (OS_PRIORITY_##NAME) < OS_PRIORITY_BOARD_WATCHDOG, \
                   "every OS service priority must lie strictly above applications and below board-watchdog");
#define OS_CHECK_WAIT_EDGE_(CALLER, CALLEE, STRICT, REASON) \
    _Static_assert((STRICT) ? ((OS_PRIORITY_##CALLEE) > (OS_PRIORITY_##CALLER)) \
                            : ((OS_PRIORITY_##CALLEE) >= (OS_PRIORITY_##CALLER)), REASON);
#define OS_OWNER_PRIORITY_ASSERTS(max_prio, app_cap) \
    _Static_assert(OS_PRIORITY_APPLICATION == (app_cap), \
                   "application priority cap must match OS_SPACE_SERVICE_CORE_PRIORITY"); \
    _Static_assert(OS_PRIORITY_BOARD_WATCHDOG > OS_PRIORITY_APPLICATION && \
                   OS_PRIORITY_CPU_RETURN > OS_PRIORITY_BOARD_WATCHDOG && \
                   OS_PRIORITY_CPU_RETURN < (max_prio), \
                   "watchdog and stop terminal priorities must sit strictly above services and below configMAX_PRIORITIES"); \
    OS_OWNER_PRIORITY_ROWS(OS_CHECK_OWNER_BOUNDS_) \
    OS_OWNER_WAIT_ROWS(OS_CHECK_WAIT_EDGE_)
#endif
