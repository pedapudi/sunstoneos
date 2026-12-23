/* The image's fixed composition: the application binding, the result record and span table, the OS service tables and
 * the interrupt routes. The image's build compiles this file with the application's name and entry
 * (cmake/sunstone-image.cmake): SUNSTONE_APPLICATION_NAME, a string, and SUNSTONE_APPLICATION_ENTRY, the name with '-'
 * replaced by '_'. An image without an application defines neither. */
#include "os.h"
#include "application.h"
#include "irq_table.h"
#include "a733_smp_placement.h"
#include "board.h"
#include "device-boot.h"
#include "sunstone_log.h"

/* Enforce the dependency-derived priority table at build time (apps/os/os-services.h). */
OS_OWNER_PRIORITY_ASSERTS(configMAX_PRIORITIES)
#if !defined(INCLUDE_uxTaskPriorityGet) || INCLUDE_uxTaskPriorityGet != 1 || \
    !defined(configUSE_MUTEXES) || configUSE_MUTEXES != 1
#error "OS images require INCLUDE_uxTaskPriorityGet == 1 and configUSE_MUTEXES == 1 for runtime call-dependency checks"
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
#ifndef SUNSTONE_OMIT_GPU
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
/* One record for each PCK consumer in this image (the client numbers are the board's, include/a733_board.h). */
static struct a733_gpu_resource_client pck_clients[
    2 /* USB2, G2D */
    OS_WITH_NPU(+1)
    OS_WITH_GPU(+1)
    OS_WITH_DEINTERLACE(+1)
    OS_WITH_DISPLAY(+1)
    OS_WITH_CAMERA(+1)
    OS_WITH_VIDEO_DECODE(+1)
    OS_WITH_VIDEO_ENCODE(+1)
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
    size_t count=0;
    pck_clients[count++].id=A733_BOARD_USB2_PCK_CLIENT;
    OS_WITH_NPU(pck_clients[count++].id=A733_BOARD_NPU_PCK_CLIENT;)
    OS_WITH_GPU(pck_clients[count++].id=OS_GPU_CLIENT;)
    register_media_pck(OS_PCK_G2D,&count);
    OS_WITH_DEINTERLACE(register_media_pck(OS_PCK_DEINTERLACE,&count);)
    OS_WITH_DISPLAY(register_media_pck(OS_PCK_DISPLAY,&count);)
    OS_WITH_CAMERA(register_media_pck(OS_PCK_CAMERA,&count);)
#ifdef SUNSTONE_A733_OS_VIDEO_DECODE
    register_media_pck(OS_PCK_VIDEO_DECODE,&count);
#endif
#ifdef SUNSTONE_A733_OS_VIDEO_ENCODE
    register_media_pck(OS_PCK_VIDEO_ENCODE,&count);
#endif
    return a733_native_usb_init_clients(&providers.shared,config,
        board_live,fail,NULL,
        rail_holders,rail_holder_count,clock_holders,clock_holder_count,pck_clients,count);
}
#ifdef SUNSTONE_APPLICATION_ENTRY
#define ENTRY_(name, suffix) name##suffix
#define ENTRY(name, suffix) ENTRY_(name, suffix)
extern void ENTRY(SUNSTONE_APPLICATION_ENTRY, _init)(void) __attribute__((weak));
extern void ENTRY(SUNSTONE_APPLICATION_ENTRY, _main)(void);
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
const char *const os_linked_names[OS_SERVICE_COUNT]=OS_LINKED_NAMES;
/* Register the provider rows before scheduling. Only allocate the tasks after the volume's
 * boot options are known. A missing task leaves the device closed and its calls return -1. */
void os_device_tasks_start(unsigned disabled)
{
    unsigned failed = 0;
#define LAUNCH(name, flag) if (!(disabled & OS_DISABLE_##flag) && !os_##name##_launch()) { \
        failed |= OS_DISABLE_##flag; os_log_milestone(#name " task failed"); \
    }
    OS_WITH_DISPLAY(LAUNCH(display, DISPLAY);)
    OS_WITH_CAMERA(LAUNCH(camera, CAMERA);)
    OS_WITH_PCIE(LAUNCH(pcie, PCIE);)
    OS_WITH_DEINTERLACE(LAUNCH(deinterlace, DEINTERLACE);)
#undef LAUNCH
    os_obs_device_boot(disabled, failed);
}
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
    {SUNSTONE_APPLICATION_NAME,os_application_pins,os_application_start},
#endif
};
const unsigned os_application_count=sizeof(os_applications)/sizeof(os_applications[0]);
#ifdef SUNSTONE_SYSINFO_LOG
#include "sunstone_log_owner.h"
/* The sealed prefix holds both startup markers, the stage-2 handoff milestone, the card DRAM restore line,
 * the boot timeline summary line, and the name of every linked start hook. */
#define LOG_START_WORDS(NAME, name, prefix, start, with, owners, class) with(+ SS_LOG_RECORD_WORDS(sizeof(name)-1))
uint64_t os_log_boot_words[SS_LOG_RECORD_WORDS(sizeof(OS_LOG_START)-1) + SS_LOG_RECORD_WORDS(sizeof(OS_LOG_READY)-1)
                           + 2u * SS_LOG_RECORD_WORDS(OS_LOG_MILESTONE_BYTES)
                           + SS_LOG_RECORD_WORDS(OS_LOG_TIMELINE_BYTES)
                           OS_SERVICE_ROWS(LOG_START_WORDS)
#ifdef SUNSTONE_APPLICATION_ENTRY
                           + SS_LOG_RECORD_WORDS(sizeof(SUNSTONE_APPLICATION_NAME)-1)
#endif
                           ];
const size_t os_log_boot_capacity = sizeof(os_log_boot_words) / sizeof(os_log_boot_words[0]);
/* Live retention: SUNSTONE_LOG_BYTES_PER_CORE (sunstone_log_owner.h), or an application's own SS_LOG_STORAGE. */
#pragma weak ss_log_image_storage
SS_LOG_STORAGE(SUNSTONE_LOG_BYTES_PER_CORE);
#endif
__attribute__((used,retain)) const struct os_task_row os_task_rows[OS_TASKS] = {
    {"board-pmic",1000000},{"board-usb0",1000000},{"board-typec",1000000},
    {"board-power",1000000},{"board-usb2",1000000},
    {APPLICATION_ROW,0},      /* the window is os_application_window_us (ss_progress_window) */
    OS_TASK_TABLE
};
extern void board_host_irq(void);
#ifdef SUNSTONE_A733_HW_FACTS
extern void os_hw_facts_irq(void);
#endif
extern void os_sd_irq(void);
#ifdef SUNSTONE_A733_RADIO_IRQ
extern void os_radio_irq(void);
#endif
extern void os_ce_irq(void);
extern void os_bluetooth_irq(void);
extern void os_g2d_irq(void);
extern void os_video_decode_irq(void);
extern void os_video_encode_irq(void);
extern void os_usb0_irq(void);
extern void os_typec_irq(void);
extern void os_adc_irq(void);
extern void os_spi_irq_3(void);
extern void os_deinterlace_irq(void);
extern void os_pcie_irq(void);
extern void os_camera_irq(void);
extern void os_camera_i2c_irq(void);
extern void os_display_irq(void);
const struct a733_irq_route a733_irq_routes[] = {
    {71,0,0xd8,os_thermal_irq},
    /* GPIOL (r_pio GIC_SPI 198), whose one EINT is PL9, the FUSB302 INT_N; the Type-C provider (apps/os/typec-wait.h)
     * enables the line. */
    {230,0,0xd8,os_typec_irq},
    {187,0,0xd8,board_host_irq},
    /* The hardware-facts probe takes the NPU line itself. */
#ifndef SUNSTONE_A733_HW_FACTS
    OS_WITH_NPU({97,OS_NPU_CORE,0xd8,os_npu_irq},)
#endif
    /* SMHC0, the microSD card's controller: its SD0 owner (apps/os/sd_owner.c) is in every image. */
    {193,0,0xd8,os_sd_irq},
    /* UART1: the Bluetooth controller service's H4 port (apps/os/bluetooth.c). The service runs on the radio owner;
     * in elastic pool mode the line routes statically to core 0 (A733_SMP_BLUETOOTH_IRQ_CORE) and the handler wakes
     * the owner across cores under the kernel's interrupt lock. */
    OS_WITH_BLUETOOTH({35,A733_SMP_BLUETOOTH_IRQ_CORE,0xd8,os_bluetooth_irq},)
    /* Every linked service's line is routed here, and each owner enables its line at start or at open. A line whose owner
     * never starts stays quiet: its controller is unpowered or held in reset until the owner starts it. The radio module's
     * line goes to A733_SMP_RADIO_IRQ_CORE, the radio owner's core unless the build splits them; the handler notifies the
     * owner across cores, and a733_radio_events_begin requires this route. */
#ifdef SUNSTONE_A733_RADIO_IRQ
    {194,A733_SMP_RADIO_IRQ_CORE,0xd8,os_radio_irq},
#endif
    /* Non-secure Crypto Engine completion interrupt (GIC SPI 168, INTID 200), in every image: the CE owner
     * (apps/os/ce.c) is bound to the service core and checks portGET_CORE_ID() against this route. Secure INTID 201
     * stays permanently masked. */
    {200,A733_SMP_SERVICE_CORE,0xd8,os_ce_irq},
    /* DMA0's one line: the DMA0 owner (apps/os/dma.c) is bound to the service core and checks portGET_CORE_ID()
     * against this route. The hardware-facts probe takes the line itself. */
#ifndef SUNSTONE_A733_HW_FACTS
    {143,A733_SMP_SERVICE_CORE,0xd8,os_dma0_irq},
#endif
    /* The GPU (GIC_SPI 63) on the service core, where os_gpu_queue_start_entry runs its worker. The hardware-facts probe
     * takes the line itself. */
#ifndef SUNSTONE_A733_HW_FACTS
    OS_WITH_GPU({95,A733_SMP_SERVICE_CORE,0xd8,os_gpu_queue_irq},)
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
    /* The USB0 device controller (udc, GIC_SPI 156) in every image: its owner (apps/os/usb0-wait.h) enables it on
     * every boot. */
    {188,0,0xd8,os_usb0_irq},
    /* GPADC0 (GIC_SPI 38): its owner enables the line only while an open waits for the first conversions (apps/os/adc.c). */
    {70,0,0xd8,os_adc_irq},
    /* SPI3 (GIC_SPI 27), the header's SPI: its owner enables the line at open (apps/os/spi.c). */
    {59,0,0xd8,os_spi_irq_3},
    /* DI301 (GIC_SPI 52): its owner enables the line from the open to the close (apps/os/deinterlace.c). */
    OS_WITH_DEINTERLACE({84,0,0xd8,os_deinterlace_irq},)
    /* PCIE0 SII (GIC_SPI 152): the attached device's INTx; its owner enables the line while a driver of the device
     * waits for it (apps/os/pcie.c os_pcie_intx). */
    OS_WITH_PCIE({184,0,0xd8,os_pcie_irq},)
    /* The CSI camera (apps/os/camera.c): capture DMA0 (vinc00, GIC_SPI 117) and the connectors' sensor buses TWI11
     * (GIC_SPI 22) and TWI9 (GIC_SPI 20). Its owner enables the lines of the open connector. */
    OS_WITH_CAMERA({149,0,0xd8,os_camera_irq},{54,0,0xd8,os_camera_i2c_irq},{52,0,0xd8,os_camera_i2c_irq},)
    /* TCON TV0 (GIC_SPI 57), the display's vertical blank: its owner enables the line while a mode is set (apps/os/display.c). */
    OS_WITH_DISPLAY({89,0,0xd8,os_display_irq},)
#ifdef SUNSTONE_A733_HW_FACTS
    {97,0,0xd8,os_hw_facts_irq},{143,0,0xd8,os_hw_facts_irq},{95,0,0xd8,os_hw_facts_irq},
#endif
};
#ifdef SUNSTONE_SYSINFO_ACCOUNT
#include "ss_account.h"
struct ss_account_irq ss_account_spi[sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0])];
#endif
const unsigned a733_irq_route_count=sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0]);
#ifdef SUNSTONE_A733_RADIO_IRQ
/* What a733_radio_events_begin checks the route and the owner's core against. */
const unsigned a733_radio_irq_core=A733_SMP_RADIO_IRQ_CORE,a733_radio_owner_mask=A733_SMP_RADIO_OWNER_MASK;
#endif

