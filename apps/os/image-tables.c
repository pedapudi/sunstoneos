/* The image's fixed composition: the application binding, the result record and span table, the OS service tables and
 * the interrupt routes. The image's build compiles this file with the application's name and entry
 * (cmake/sunstone-image.cmake): SUNSTONE_APPLICATION_NAME, a string, and SUNSTONE_APPLICATION_ENTRY, the name with '-'
 * replaced by '_'. An image without an application defines neither. */
#include "os.h"
#include "application.h"
#include "irq_table.h"
#include "a733_smp_placement.h"
#include "sunstone_stack_callbacks.h"
#include "../board/application.h"
#ifdef SUNSTONE_A733_OS_USB_JPEG
#include "../jpeg/a733_jpeg_application.h"
#endif

#ifdef SUNSTONE_IMAGE_TASK_COUNTS
#include "sunstone_task_capacity.h"
#include <limits.h>

SS_LINKED_TASKS(board, board.tasks);
extern const unsigned __start_sunstone_task_counts[], __stop_sunstone_task_counts[];
extern int ss_kernel_admit_owner_tasks(unsigned count);

#ifndef SUNSTONE_APPLICATION_TASK_COUNT
#define SUNSTONE_APPLICATION_TASK_COUNT 0u
#endif
_Static_assert(SUNSTONE_APPLICATION_TASK_COUNT <= UINT_MAX - configNUMBER_OF_CORES,
               "The application's declared task count exceeds the scheduler's index type");
const unsigned os_stack_task_base __attribute__((used, retain)) =
    configNUMBER_OF_CORES + SUNSTONE_APPLICATION_TASK_COUNT;

int os_scheduler_tasks_prepare(void)
{
    unsigned count = os_stack_task_base;
#ifdef SUNSTONE_A733_OS_GPU
    unsigned peers;
    if (!os_application_gpu_peer_capacity(&peers) || peers > UINT_MAX - count) return 0;
    count += peers;
#endif
    for (const unsigned *part = __start_sunstone_task_counts; part != __stop_sunstone_task_counts; ++part) {
        if (*part > UINT_MAX - count) return 0;
        count += *part;
    }
    return ss_kernel_admit_owner_tasks(count);
}
#endif
/* One record for each PCK consumer in this image. USB2 and NPU take their
 * records only when the session grants them. */
static struct a733_gpu_resource_client pck_clients[
    3 /* USB2, NPU, G2D */
#ifdef SUNSTONE_A733_OS_GPU
    +1
#endif
#ifdef SUNSTONE_A733_OS_VIDEO_DECODE
    +1
#endif
#ifdef SUNSTONE_A733_OS_VIDEO_ENCODE
    +1
#endif
#ifdef SUNSTONE_A733_OS_USB_JPEG
    +1
#endif
];
static unsigned media_pck_clients[OS_PCK_MEDIA_COUNT];
unsigned os_pck_media_client(enum os_pck_media_client role){return media_pck_clients[role];}
static void register_media_pck(enum os_pck_media_client role,size_t *count)
{
    unsigned id=0;
    for(size_t i=0;i<*count;){
        if(pck_clients[i].id==id){++id;i=0;}
        else ++i;
    }
    media_pck_clients[role]=id;
    pck_clients[(*count)++].id=id;
}
int os_board_providers_init(const struct a733_native_usb_config *config,void (*fail)(void *),
    struct a733_rail_holder *rail_holders,unsigned rail_holder_count,
    struct a733_clock_holder *clock_holders,unsigned clock_holder_count)
{
    const struct os_session *session=os_session_admitted();
    if(!session)return 0;
    SS_STACK_ARRAY(os_applications.task_privileged,os_applications,task_privileged);
    SS_STACK_ARRAY(os_applications.pins,os_applications,pins);
    SS_STACK_ARRAY(os_applications.start,os_applications,start);
    size_t count=0;
    if(a733_board_host_workload(session->board.workload))pck_clients[count++].id=session->board.pck_client;
    if(session->granted&OS_GRANT_NPU)pck_clients[count++].id=session->npu.pck_client;
#ifdef SUNSTONE_A733_OS_GPU
    pck_clients[count++].id=OS_GPU_CLIENT;
#endif
#ifdef SUNSTONE_A733_OS_USB_JPEG
    size_t bytes=0;
    const struct a733_jpeg_session *jpeg=os_session_extent(board_session_sealed(),SS_EXTENT_JPEG,&bytes);
    if(!jpeg || bytes!=sizeof(*jpeg) || jpeg->pck_client>UINT32_MAX)return 0;
    pck_clients[count++].id=(unsigned)jpeg->pck_client;
#endif
    register_media_pck(OS_PCK_G2D,&count);
#ifdef SUNSTONE_A733_OS_VIDEO_DECODE
    register_media_pck(OS_PCK_VIDEO_DECODE,&count);
#endif
#ifdef SUNSTONE_A733_OS_VIDEO_ENCODE
    register_media_pck(OS_PCK_VIDEO_ENCODE,&count);
#endif
    return a733_native_usb_init_clients(&providers.shared,config,
        SS_STACK_BIND(a733_native_usb.live,board_live),fail,NULL,
        rail_holders,rail_holder_count,clock_holders,clock_holder_count,pck_clients,count);
}
#ifdef SUNSTONE_APPLICATION_ENTRY
#define ENTRY_(name, suffix) name##suffix
#define ENTRY(name, suffix) ENTRY_(name, suffix)
extern void ENTRY(SUNSTONE_APPLICATION_ENTRY, _init)(void) __attribute__((weak));
extern void ENTRY(SUNSTONE_APPLICATION_ENTRY, _main)(const struct ss_grant *);
const struct ss_application ss_application = {SUNSTONE_APPLICATION_NAME, ENTRY(SUNSTONE_APPLICATION_ENTRY, _init),
                                              ENTRY(SUNSTONE_APPLICATION_ENTRY, _main)};
#define APPLICATION_ROW SUNSTONE_APPLICATION_NAME
#else
const struct ss_application ss_application = {0};
#define APPLICATION_ROW "os-core"
#endif
__attribute__((used,retain,aligned(8))) uint8_t ss_result_record[OS_RESULT_FIXED_BYTES];
/* The start entries and supervised tasks of the OS services (apps/os/os-services.h). */
OS_START_PROTOTYPES
/* One deadline slot for each task of the image that can register a deadline owner (apps/os/os-services.h,
 * OS_DEADLINE_OWNERS; runtime/deadline.c). Only these tables see every service the image links. */
#ifdef SUNSTONE_DEADLINE_IMAGE_SLOTS
#include "sunstone_deadline_slot.h"
struct sunstone_deadline_slot sunstone_deadline_slots[OS_DEADLINE_OWNERS];
/* Bit i is set while slot i waits on CPU0's deadline timer (runtime/deadline.c). */
atomic_uint_fast64_t sunstone_deadline_published[(OS_DEADLINE_OWNERS + 63u) / 64u];
const unsigned sunstone_deadline_slot_count = OS_DEADLINE_OWNERS;
#endif
__attribute__((used,retain)) const struct os_application os_applications[] = {
    OS_START_TABLE
#ifdef SUNSTONE_APPLICATION_ENTRY
    {SUNSTONE_APPLICATION_NAME,os_application_task_privileged,os_application_pins,os_application_start},
#endif
};
const unsigned os_application_count=sizeof(os_applications)/sizeof(os_applications[0]);
#ifdef SUNSTONE_SYSINFO_LOG
#include "sunstone_log_owner.h"
/* The sealed prefix holds both startup markers, the stage-2 handoff milestone and the name of every linked start hook. */
#define LOG_START_WORDS(name, prefix, start, with, owners) with(+ SS_LOG_RECORD_WORDS(sizeof(name)-1))
uint64_t os_log_boot_words[SS_LOG_RECORD_WORDS(sizeof(OS_LOG_START)-1) + SS_LOG_RECORD_WORDS(sizeof(OS_LOG_READY)-1)
                           + SS_LOG_RECORD_WORDS(OS_LOG_MILESTONE_BYTES)
                           OS_START_ROWS(LOG_START_WORDS)
#ifdef SUNSTONE_APPLICATION_ENTRY
                           + SS_LOG_RECORD_WORDS(sizeof(SUNSTONE_APPLICATION_NAME)-1)
#endif
                           ];
const size_t os_log_boot_capacity = sizeof(os_log_boot_words) / sizeof(os_log_boot_words[0]);
/* Default live retention holds the three radio state records together. The image builder can
 * set SUNSTONE_LOG_BYTES_PER_CORE; an application may supply its own SS_LOG_STORAGE declaration. */
#ifndef SUNSTONE_LOG_BYTES_PER_CORE
#define SUNSTONE_LOG_BYTES_PER_CORE (sizeof(uint64_t) * (SS_LOG_RECORD_WORDS(sizeof(OS_LOG_SCANNED)-1) + \
    SS_LOG_RECORD_WORDS(sizeof(OS_LOG_DOWN)-1) + SS_LOG_RECORD_WORDS(sizeof(OS_LOG_FAILED)-1)))
#endif
#pragma weak ss_log_image_storage
SS_LOG_STORAGE(SUNSTONE_LOG_BYTES_PER_CORE);
#endif
__attribute__((used,retain)) const struct os_service os_services[OS_SERVICES] = {
    {"board-pmic",1000000},{"board-usb0",1000000},{"board-typec",1000000},
    {"board-power",1000000},{"board-usb2",1000000},
    {APPLICATION_ROW,0},      /* the window is os_application_window_us (ss_progress_window) */
    OS_SERVICE_TABLE
};
#ifdef SUNSTONE_BOARD_USB2_IRQ
extern void board_host_irq(void);
#endif
#ifdef SUNSTONE_A733_HW_FACTS
extern void os_hw_facts_irq(void);
#endif
#if defined(SUNSTONE_A733_OS_HEADSET) && defined(SUNSTONE_A733_OS_HEADSET_IRQ)
extern void os_headset_uart_irq(void);
#endif
#if defined(SUNSTONE_A733_OS_SD_WRITE) || defined(SUNSTONE_A733_OS_LARGE_SD)
extern void os_sd_irq(void);
#endif
#ifdef SUNSTONE_A733_RADIO_IRQ
extern void os_radio_irq(void);
#endif
#if defined(SUNSTONE_A733_RADIO_IRQ) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
extern void os_ce_irq(void);
#endif
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
extern void os_bluetooth_irq(void);
#if defined(SUNSTONE_A733_OS_HEADSET) && defined(SUNSTONE_A733_OS_HEADSET_IRQ)
/* UART1 has one owner per session: the session admission grants the bluetooth device or the headset, never both
 * (apps/os/session.c). The line goes to whichever the session granted. */
static void os_uart1_irq(void){if(os_granted(OS_GRANT_HEADSET))os_headset_uart_irq();else os_bluetooth_irq();}
#endif
#endif
extern void os_g2d_irq(void);
extern void os_video_decode_irq(void);
extern void os_video_encode_irq(void);
extern void os_usb0_irq(void);
extern void os_typec_irq(void);
const struct a733_irq_route a733_irq_routes[] = {
    {71,0,0xd8,os_thermal_irq},
    /* GPIOL (r_pio GIC_SPI 198), whose one EINT is PL9, the FUSB302 INT_N; the Type-C provider (apps/os/typec-wait.h)
     * enables the line. */
    {230,0,0xd8,os_typec_irq},
#ifdef SUNSTONE_BOARD_USB2_IRQ
    {187,0,0xd8,board_host_irq},
#endif
    /* The NPU's line, in every image; the hardware-facts probe takes it itself. */
#ifndef SUNSTONE_A733_HW_FACTS
    {97,OS_NPU_CORE,0xd8,os_npu_irq},
#endif
#if defined(SUNSTONE_A733_OS_SD_WRITE) || defined(SUNSTONE_A733_OS_LARGE_SD)
    {193,0,0xd8,os_sd_irq},
#endif
    /* UART1: the headset's port, or the Bluetooth controller service's H4 port (apps/os/bluetooth.c). The service runs
     * on the radio owner, so in the radio station's build the line goes to the radio owner's core
     * (A733_SMP_NETWORK_CORE), and the handler's notification wakes its owner on the same core. The headset owner, when
     * the session grants it instead, excludes its handler with the kernel critical section on any core. */
#if defined(SUNSTONE_A733_OS_HEADSET) && defined(SUNSTONE_A733_OS_HEADSET_IRQ) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    {35,A733_SMP_NETWORK_CORE,0xd8,os_uart1_irq},
#elif defined(SUNSTONE_A733_OS_HEADSET) && defined(SUNSTONE_A733_OS_HEADSET_IRQ)
    {35,0,0xd8,os_headset_uart_irq},
#elif defined(SUNSTONE_A733_OS_RADIO_SCAN)
    {35,A733_SMP_NETWORK_CORE,0xd8,os_bluetooth_irq},
#endif
    /* Every linked service's line is routed here, and each owner enables its line at start or at open. A line whose owner
     * never starts stays quiet: its controller is unpowered or held in reset until the owner starts it, as for a device that
     * a session does not grant. The radio module's line is routed in the radio station's build (SUNSTONE_A733_OS_RADIO_SCAN),
     * the one image whose sessions start its owner. It goes to the radio owner's core (A733_SMP_NETWORK_CORE), where
     * a733_radio_events_begin requires it. */
#if defined(SUNSTONE_A733_RADIO_IRQ) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    {194,A733_SMP_NETWORK_CORE,0xd8,os_radio_irq},
#endif
    /* Non-secure Crypto Engine completion interrupt (GIC SPI 168, INTID 200): the CE belongs to the radio
     * service (apps/os/ce_probe.c) and runs in the radio owner task on A733_SMP_NETWORK_CORE. Secure INTID 201
     * stays permanently masked. */
#if defined(SUNSTONE_A733_RADIO_IRQ) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    {200,A733_SMP_NETWORK_CORE,0xd8,os_ce_irq},
#endif
    /* DMA0's one line: in an image with the RAM-copy service the handler of whichever of the two the session granted.
     * The I2S stream owns the line in resident images and in the returning audio fixture. The hardware-facts
     * probe takes the line itself. */
#ifndef SUNSTONE_A733_HW_FACTS
#ifdef SUNSTONE_A733_OS_DMA
    {143,0,0xd8,os_dma0_irq},
#elif defined(SUNSTONE_IMAGE_RESIDENT) || defined(SUNSTONE_A733_OS_AUDIO_RETURN)
    {143,0,0xd8,os_audio_irq},
#endif
#endif
    /* The GPU (GIC_SPI 63) on the service core, where os_gpu_queue_start_entry runs its worker. */
#ifdef SUNSTONE_A733_OS_GPU
    {95,A733_SMP_SERVICE_CORE,0xd8,os_gpu_queue_irq},
#endif
    /* The header GPIO class's one bank (GPIOD, non-secure, INTID 105): its owner enables the line at the first edge pin's open. */
    {105,0,0xd8,os_hio_irq},
    /* The I2C buses (include/sunstone_i2c.h) and serial ports (include/sunstone_serial.h, the console UART0 and the
     * Bluetooth UART1 excepted): every image links both owners, and each enables a line at its open. */
    {43,0,0xd8,os_i2c_irq_twi0},
    {44,0,0xd8,os_i2c_irq_twi1},
    {45,0,0xd8,os_i2c_irq_twi2},
    {46,0,0xd8,os_i2c_irq_twi3},
    {237,0,0xd8,os_i2c_irq_s_twi2},
    {36,0,0xd8,os_serial_irq_uart2},
    {37,0,0xd8,os_serial_irq_uart3},
    {38,0,0xd8,os_serial_irq_uart4},
    {39,0,0xd8,os_serial_irq_uart5},
    {40,0,0xd8,os_serial_irq_uart6},
    {233,0,0xd8,os_serial_irq_s_uart0},
    {234,0,0xd8,os_serial_irq_s_uart1},
    /* The RTC alarm (GIC_SPI 196): every image starts its owner, which disarms an alarm left from before the boot. */
    {228,0,0xd8,os_rtc_irq},
    /* The G2D (GIC_SPI 51) in every image, and the video decoder (ve@1c0e000, GIC_SPI 49) where it is linked; each
     * service enables its INTID in its own start entry (docs/designs/one-os-image.md). */
    {83,0,0xd8,os_g2d_irq},
#ifdef SUNSTONE_A733_OS_VIDEO_DECODE
    {81,0,0xd8,os_video_decode_irq},
#endif
    /* The video encoder (ve2@1c10000, GIC_SPI 48) where it is linked. */
#ifdef SUNSTONE_A733_OS_VIDEO_ENCODE
    {80,0,0xd8,os_video_encode_irq},
#endif
    /* The USB0 device controller (udc, GIC_SPI 156) in every image: its owner (apps/os/usb0-wait.h) enables it when the
     * session grants USB0. The returning lifetime refuses USB0 (apps/os/grants.c), so there the MUSB stays as the boot
     * ROM's FEL service left it, enabled and possibly asserted; the CPU return keeps that line's enable and pending bits
     * as the ROM device's state (apps/os/cpu-return-spi.c, rom_held). */
    {188,0,0xd8,os_usb0_irq},
#ifdef SUNSTONE_A733_HW_FACTS
    {97,0,0xd8,os_hw_facts_irq},{143,0,0xd8,os_hw_facts_irq},{95,0,0xd8,os_hw_facts_irq},
#endif
};
#ifdef SUNSTONE_SYSINFO_ACCOUNT
#include "ss_account.h"
struct ss_account_irq ss_account_spi[sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0])];
#endif
const unsigned a733_irq_route_count=sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0]);
#include "cpu-return-spi.h"
/* The CPU return saves each routed interrupt's distributor state: one record for each route. */
struct os_return_irq os_return_irq_saved[sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0])]
    __attribute__((section(".bss.a733_smp_monitor"),aligned(128)));
const unsigned os_return_irq_capacity=sizeof(os_return_irq_saved)/sizeof(os_return_irq_saved[0]);

