/* The virtual board's SD0 card (apps/os/sd_hw.h), so that checks/qemu-os-boot.py runs the SD owner (apps/os/sd_owner.c)
 * and an application's ss_card_open on the host. The OS volume of a bench boot is the image in DRAM that the contract names
 * (apps/os/storage.c); the card is free for the application, as it is on the A733 bench.
 *
 * The card is a RAM disk that the check loads at QEMU_OS_CARD_ADDRESS: sector n is at offset 512 n, and the card reports
 * CARD_SECTORS, of which the first DISK_SECTORS are backed (enough for the partition table the owner reads when it builds the
 * fence). The fence is bound as apps/os/large_sd.c binds it, with the same bounds object: copy the blob, parse it, verify it
 * and check that it names this card's CID. The native register filter (a733_mmc_platform_native_bind_bounds) needs the
 * controller: write_piece stands in for it with a RAM copy that a733_storage_bounds_allows limits. A board with no card
 * image (the first sector without the 0x55 0xaa signature) has no card: the open fails as an identification that found
 * none. */
#include "sd_hw.h"
#include "os-boot.h"
#include "a733_storage_bounds.h"
#include <string.h>
#include <stdatomic.h>
#include "FreeRTOS.h"
#include "task.h"
#include "qemu_os.h"
#include "sunstone_deadline.h"
#include "a733_platform_locks.h"
#include "../../apps/os/board.h"

#define DISK ((uint8_t *)(uintptr_t)QEMU_OS_CARD_ADDRESS)
#define DISK_SECTORS 2048u
#define CARD_SECTORS UINT64_C(0x7a00000)

/* As in apps/os/large_sd.c: the bus speed mode (the RAM card has none), the stages of the open, the sectors written and the
 * PF bank records (the RAM card has no PF bank, so zero). */
uint64_t os_sd_mode[5], os_sd_diag[4], os_sd_write_sectors;
uint32_t os_sd_bank_first[3], os_sd_bank_reopen[3];
uint8_t os_sd_pf_open, os_sd_pf_closed;
#define DIAG(stage, detail) (os_sd_diag[0] = (stage), os_sd_diag[1] = (uint64_t)(detail), 0)

static const uint32_t cid[4] = {0x12345678u, 0x9abcdef0u, 0x0fedcba9u, 0x87654321u};
static struct a733_storage_bounds bounds;
static uint8_t fence_blob[2][128];
static unsigned fence_current;
static uint8_t *write_region;
static size_t write_region_bytes;
static int write_approved;

static int ram_read(void *unused, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)unused;
    if (!count || sector + count > DISK_SECTORS) return 0;
    memcpy(out, DISK + sector * 512u, (size_t)count * 512u);
    return 1;
}
static int allocation_unit(uint32_t *sectors, uint32_t *boot_unit) { *sectors = *boot_unit = 8192; return 1; }
static int write_admitted(void) { return write_approved; }
static int fence(const uint8_t *blob, size_t bytes)
{
    if (qemu_os_scenario()->fault == QEMU_OS_FAULT_LOCK_RETAINED) {
        /* A failed controller transaction retains the shared register lock (a733_mmc_platform_retain), which gives it back: every
         * other task keeps the registers. The bind goes on waiting, as a stuck owner would. */
        if (a733_platform_lock_enter(&providers.shared.locks, A733_PLATFORM_REGISTER_LOCK, sunstone_deadline_now_us() + 1000000) != 1 ||
            a733_platform_lock_retain(&providers.shared.locks, A733_PLATFORM_REGISTER_LOCK) != 1) return 0;
        vTaskDelay(pdMS_TO_TICKS(9000));
    }
    if (qemu_os_scenario()->fault == QEMU_OS_FAULT_CLOCKS_FAILED) {
        atomic_store_explicit(&providers.shared.clocks.failed, 1, memory_order_release);
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
    if (!blob || !bytes || bytes > sizeof fence_blob[0] || bounds.state != A733_BOUNDS_EMPTY) return DIAG(20, 0);
    memcpy(fence_blob[0], blob, bytes);
    if (!a733_storage_bounds_parse(&bounds, fence_blob[0], bytes)) return DIAG(22, bytes);
    if (!a733_storage_bounds_verify(&bounds, NULL, NULL)) return DIAG(23, bounds.state);
    if (!a733_storage_bounds_card_is(&bounds, cid)) return DIAG(25, cid[3]);
    return 1;                                         /* stage 24, the native binding, is not modeled */
}
static int fence_renew(const uint8_t *blob, size_t bytes)
{
    if (!blob || !bytes || bytes > sizeof fence_blob[0]) return DIAG(20, 0);
    const unsigned next = fence_current ^ 1u;
    memcpy(fence_blob[next], blob, bytes);
    if (!a733_storage_bounds_renew(&bounds, fence_blob[next], bytes)) return DIAG(22, bytes);
    fence_current = next;
    return 1;
}
static int write_piece(uint64_t sector, uint32_t count, const uint8_t *src)
{
    if (!count || sector + count > DISK_SECTORS || !a733_storage_bounds_allows(&bounds, sector, count)) return 0;
    memcpy(DISK + sector * 512u, src, (size_t)count * 512u);
    os_sd_write_sectors += count;
    return 1;
}
static int live(void) { return 1; }
static int set_write_region(uint8_t *base, size_t bytes)
{
    if (write_region || !base || ((uintptr_t)base & 63u) || bytes < 4096 || (bytes & 511u)) return 0;
    write_region = base; write_region_bytes = bytes;
    return 1;
}
static int release_write_region(uint8_t *base, size_t bytes)
{
    if (!base || write_region != base || write_region_bytes != bytes) return 0;
    write_region = NULL;
    write_region_bytes = 0;
    return 1;
}
static uint64_t owner_sleep_us(void) { return 0; }
static uint64_t owner_wakes(void) { return 0; }
static void irq_counts(uint32_t entries[8], uint32_t *stray, uint32_t *recheck) { for (unsigned c = 0; c < 8; ++c) entries[c] = 0; *stray = 0; *recheck = 0; }
static atomic_uint closed;
void os_sd_close_owner(void) { atomic_store_explicit(&closed, 1, memory_order_release); }
static int hw_closed(void) { return atomic_load_explicit(&closed, memory_order_acquire) != 0; }

static struct os_sd_device device;
static struct os_sd_hw hw;
const struct os_sd_hw *os_sd_open_owner(void)
{
    /* The real open takes the PMIC, the rail and identification: the application waits for it. A hint on its default notification
     * index (a USB attachment change, the USB-ready event, a deadline hint) may arrive meanwhile and must not end the wait. */
    if (qemu_os_scenario()->fault == QEMU_OS_FAULT_STRAY_NOTIFY) {
        vTaskDelay(pdMS_TO_TICKS(10));
        /* The OS gives index 0 to the application only inside its own waits (docs/notifications.md), so the hint comes
         * from another source of notifications to the application task, as a device hint or a task of the application. */
        extern TaskHandle_t os_application_main_task(void);
        xTaskNotifyGive(os_application_main_task());
        vTaskDelay(pdMS_TO_TICKS(40));
    } else {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    /* Identification stage 9 with result 3, as the platform reports a card that does not answer. */
    if (qemu_os_scenario()->fault == QEMU_OS_FAULT_OPEN_FAILS || DISK[510] != 0x55 || DISK[511] != 0xaa) {
        (void)DIAG(7, 0x0903);
        return NULL;
    }
    device = (struct os_sd_device){{0, ram_read, CARD_SECTORS}, 128u * 1024u / 512u};
    const struct os_boot *boot = os_boot();
    write_approved = boot->boot_source == A733_BOOT_SOURCE_CARD || os_boot_bench_sd_matches(boot, cid, CARD_SECTORS, 1);
    hw = (struct os_sd_hw){
        .device = &device, .sectors = CARD_SECTORS, .sector_addressed = 1, .cid = cid,
        .allocation_unit = allocation_unit, .write_admitted = write_admitted, .fence = fence, .fence_renew = fence_renew,
        .write_piece = write_piece, .live = live, .set_write_region = set_write_region,
        .owner_sleep_us = owner_sleep_us, .owner_wakes = owner_wakes, .irq_counts = irq_counts,
        .close = os_sd_close_owner, .closed = hw_closed, .release_write_region = release_write_region,
    };
    return &hw;
}
