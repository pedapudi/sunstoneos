/* The single SD0 owner task of the OS image (docs/sd-card.md). Every image links the card's write path. A write leaves
 * the controller only inside the card's fence (include/a733_storage_fence.h), which this task builds from the card's own
 * partition table when the card is opened (fence_build): the FAT32 partition, and only when it begins at or after the
 * boot area and the boot slots. A card without such a partition is read-only. A boot update opens one target's sectors
 * (a slot, or the monitor package) for its duration (os_sd_boot_update_begin).
 *
 * The native adapter admits register access only from the task that opened the card, so one task, the owner, performs
 * every card operation. It serves one mailbox holding at most one request. A write piece fits in the device's admitted
 * buffer. Each request lives on its caller's stack, and the caller sleeps on a task notification until the owner
 * finishes it; the owner sleeps on one until a request arrives. Tasks that wait for the card to open wait on one
 * event-group bit. Controller completion and bounded register waits are served inside a request by apps/os/large_sd.c. */
#include "FreeRTOS.h"
#include "sunstone_task_capacity.h"
#include "task.h"
#include "event_groups.h"
#include "sd_hw.h"
#include "sd-file-region.h"
#include "storage.h"
#include "quiesce.h"
#include "cpu-return.h"
#include "os-task.h"
#include "os_priority_order.h"
#include "board.h"
#include "os.h"
#include "application.h"
#include "sunstone_crumb.h"
#include "fat32_rw.h"
#include "sunstone_deadline.h"
#include "sunstone_storage.h"
#include "a733_storage_fence.h"
#include "os-boot.h"
#include <errno.h>
#include <stdatomic.h>
#include <string.h>

#define OWNER_STACK_WORDS 4096u
#define OWNER_PRIORITY OS_PRIORITY_SD
#include "sunstone_notify.h"
#define WAIT_INDEX SS_NOTIFY_REQUEST_WAIT   /* notification index a caller sleeps on; index 0 is the owner's */

enum kind { K_READ, K_FENCE, K_UNIT, K_REGION, K_CLOSE, K_TRANSACTION, K_CLASSIFIED_WRITE, K_WRITE_RANGE, K_RELEASE_REGION, K_BOOT_OPEN, K_BOOT_WRITE, K_BOOT_CLOSE, K_CONFIRM };
struct request {
    enum kind kind;
    union { uint64_t sector, confirm_until; };
    uint32_t count;
    uint8_t *buffer;
    const uint8_t *source;
    size_t bytes;
    TaskHandle_t waiter;
    int indexed;                  /* worker, or main past the supervision bound */
    uint32_t value, token;
    unsigned event, operation, phase;
    _Atomic uint64_t write_until_us;
    atomic_int done;               /* 0 pending, 1 succeeded, -1 failed */
};
static _Atomic(struct request *) writer_slot;
static _Atomic(TaskHandle_t) owner;
/* Set once, after the open's result is in `ready`: every task that waits for the open (start) waits for this bit, and it
 * stays set, so a later caller returns at once. */
#define READY_BIT ((EventBits_t)1)
static StaticEventGroup_t ready_storage;
static EventGroupHandle_t ready_group;
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(sd_owner, owner_tcb);
static const struct os_sd_hw *hw;
static struct request *active_write; /* The owner alone accesses this pointer. */
static int is_write(enum kind kind)
{
    return kind == K_CLASSIFIED_WRITE || kind == K_WRITE_RANGE || kind == K_BOOT_WRITE;
}
static atomic_int ready, closed;           /* 0 starting, 1 open, -1 failed */
static uint32_t unit_sectors, boot_unit;
static _Atomic uint64_t idle_us, wake_count, first_us;
static _Atomic uint32_t owner_core_mask, caller_core_mask;
#include "sd_note.h"
extern uint64_t os_sd_diag[4];
extern uint64_t os_sd_mode[5];                  /* apps/os/large_sd.c: the bus speed mode and its steps */

enum { SD_UNOPENED, SD_STARTING, SD_OPEN, SD_CLOSED, SD_FAILED };
static atomic_uint storage_state, posting;
/* Owner-only: 1 once the fence is bound to the card; 1 while a boot update's window is open. */
static unsigned writes_enabled, boot_open;
/* Owner-only fields; the supervisor observes one coherent release snapshot.
 * The high word names the write session, the low byte its unsafe phase. */
static struct {
    uint32_t session, serial, token;
    unsigned operation, active, consistent, dirty, failed, phase;
} transaction;
static atomic_uint_fast64_t retirement;
static atomic_int writes_revoked;
static void retirement_publish(void)
{
    unsigned phase = transaction.failed ? FWR_PHASE_FAILED : transaction.dirty ? transaction.phase :
                     transaction.consistent ? FWR_PHASE_DATA : FWR_PHASE_UNVERIFIED;
    atomic_store_explicit(&retirement, (uint64_t)transaction.session << 32 | phase, memory_order_release);
}
static int retirement_enable(void)
{
    if (transaction.session == UINT32_MAX) return 0;
    ++transaction.session;
    transaction.consistent = 1;             /* this session has changed no sector */
    transaction.active = transaction.dirty = transaction.failed = 0;
    retirement_publish();
    return 1;
}
static int retirement_event(unsigned event, unsigned operation, uint32_t *token)
{
    if (event == FWR_TX_BEGIN) {
        if (transaction.active || transaction.serial == UINT32_MAX ||
            operation < FWR_OP_MOUNT || operation > FWR_OP_RENAME ||
            (operation != FWR_OP_MOUNT && (!transaction.consistent || transaction.failed))) return 0;
        transaction.token = ++transaction.serial;
        transaction.operation = operation; transaction.active = 1;
        transaction.dirty = 0;
        if (operation == FWR_OP_MOUNT) transaction.consistent = transaction.failed = 0;
        *token = transaction.token;
    } else {
        if (!transaction.active || *token != transaction.token || operation != transaction.operation) return 0;
        if (event != FWR_TX_COMMIT && event != FWR_TX_ABORT) return 0;
        transaction.active = 0;
        if (event == FWR_TX_COMMIT && !transaction.failed) {
            transaction.consistent = 1; transaction.dirty = 0;
        } else if (transaction.dirty) transaction.failed = 1;
    }
    retirement_publish();
    return !transaction.failed;
}
static int retirement_write(unsigned phase, uint32_t token)
{
    if (phase == FWR_PHASE_RAW) {
        if(transaction.active){transaction.failed=1;retirement_publish();return 0;}
        transaction.consistent = 0; transaction.dirty = 1; transaction.phase = phase;
    } else if (phase > FWR_PHASE_CLEAN2 ||
               (phase != FWR_PHASE_DATA && (!transaction.active || token != transaction.token)) ||
               (phase == FWR_PHASE_DATA && token != (transaction.active ? transaction.token : 0))) {
        transaction.failed = 1; retirement_publish(); return 0;
    } else if (phase != FWR_PHASE_DATA) {
        transaction.dirty = 1; transaction.phase = phase;
    }
    retirement_publish();                 /* precedes the first destructive command */
    return !transaction.failed;
}
static void retirement_written(int ok)
{
    if (!ok) transaction.failed = 1;
    retirement_publish();
}
static int retirement_fault(struct os_quiesce *q)
{
    uint64_t state = atomic_load_explicit(&retirement, memory_order_acquire);
    unsigned phase = (unsigned)state & 255u;
    if (!(state >> 32) || !phase) return 0;
    (void)os_quiesce_fault(q, SUNSTONE_CRUMB_FAIL_BOARD << 12 | (0x920u + phase),
                           (uint32_t)(state >> 32), SUNSTONE_CRUMB_HERE());
    return 1;
}
static uint32_t diag_word(void);
static enum os_quiesce_result storage_quiesce_step(struct os_quiesce *q)
{
    unsigned state=SD_UNOPENED;
    if(atomic_compare_exchange_strong_explicit(&storage_state,&state,SD_CLOSED,memory_order_acq_rel,memory_order_acquire))
        return OS_QUIESCE_DONE;             /* no task can open after this claim */
    if(state==SD_CLOSED)return OS_QUIESCE_DONE;
    if(state==SD_FAILED){
        /* The open's own note (open_card) is overwritten by this record, so this record carries the open's diagnostic word as its value. */
        (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x901,diag_word(),SUNSTONE_CRUMB_HERE());
        return OS_QUIESCE_FAULT;
    }
    xTaskNotifyGive(owner);                /* wake an IRQ/timer wait to observe the shared deadline */
    if(retirement_fault(q))return OS_QUIESCE_FAULT;
    return os_quiesce_result(q);
}
static struct os_quiesce storage_quiesce={.owner=OS_QUIESCE_STORAGE,
    .order=OS_QUIESCE_DEVICES,.step=storage_quiesce_step};
/* The card closes to new work once the stop reaches it. A stop first lets the application finish and the storage service
 * unmount (the WORK and QUEUES classes, apps/os/storage.c), which still write; the card closes with its DEVICES class.
 * Weak: the host checks link no stop. */
extern int os_stop_resident(void) __attribute__((weak));
int os_sd_closing(void)
{return os_stop_requested()&&(!os_stop_resident||!os_stop_resident()||os_quiesce_requested(&storage_quiesce));}
int os_sd_quiesce_register(void)
{
    return os_quiesce_register(&storage_quiesce);
}

/* The fence for the card in the slot, built from its own sector 0, its size and its CID, with a boot update's window
 * when one is open. 0 leaves the card read-only: no FAT32 partition in the table, or one that begins below the boot
 * area's end (A733_STORAGE_FENCE_FLOOR). Stage 26 names that result for the diagnostic words. */
static size_t fence_build(const struct a733_storage_fence_window *window, uint8_t blob[A733_STORAGE_FENCE_BYTES])
{
    uint8_t sector0[512];
    const struct os_sd_device *d = hw->device;
    if (!hw->cid || d->sync.read(d->sync.context, 0, 1, sector0) != 1) return 0;
    const size_t bytes = a733_storage_fence_build(sector0, hw->sectors, hw->cid, window, blob);
    if (!bytes && !os_sd_diag[0]) os_sd_diag[0] = 26;
    return bytes;
}

/* Owner only. Never accept another write if the partition-only fence
 * could not be restored after a boot update. */
static int boot_window(const struct a733_storage_fence_window *window)
{
    uint8_t blob[A733_STORAGE_FENCE_BYTES];
    if (window ? boot_open : !boot_open) return 0;
    size_t bytes = fence_build(window, blob);
    if (!bytes || !hw->fence_renew(blob, bytes)) {
        if (!window) atomic_store_explicit(&writes_revoked, 1, memory_order_release);
        return 0;
    }
    boot_open = window != NULL;
    return 1;
}

/* Stage 2 verified the payloads. Bind both current headers to its report
 * before changing the default, including the digest field itself. */
static int slot_matches(unsigned slot, const uint8_t expected[32], struct slot_header *header)
{
    const struct fat32_device *d = &hw->device->sync;
    uint8_t digest[32];
    if (d->read(d->context, a733_card_header(boot_unit, slot), 1, (uint8_t *)header) != 1) return 0;
    storage_digest_bytes(header, offsetof(struct slot_header, sha256), digest);
    return !memcmp(digest, expected, 32) && !memcmp(header->sha256, expected, 32);
}

/* One request on the owner. No caller supplies a sector or any header
 * bytes. A stop can cancel publication up to the write's admission.
 * Once admitted, finish the transfer and close even on failed readback. */
static int confirm_trial(uint64_t until)
{
    const struct os_boot *b = os_boot();
    const struct a733_card_trial *t = &b->trial;
    if (!t->attempt || b->boot_source != A733_BOOT_SOURCE_CARD || b->slot > 1 ||
        hw->sectors != b->card_sectors || !hw->cid || memcmp(hw->cid, t->cid, sizeof t->cid) ||
        !boot_unit || t->unit != boot_unit || transaction.active || transaction.failed ||
        !transaction.consistent || os_stop_requested() || sunstone_deadline_now_us() >= until) return 0;
    const unsigned slot = b->slot;
    struct slot_header h;
    if (!slot_matches(slot ^ 1u, t->fallback, &h) || os_stop_requested() || sunstone_deadline_now_us() >= until ||
        !slot_matches(slot, t->candidate, &h) || os_stop_requested() || sunstone_deadline_now_us() >= until ||
        h.slot != slot || h.generation != b->generation || h.flags != (SLOT_FLAG_AUTONOMOUS | SLOT_FLAG_PENDING))
        return 0;
    h.flags = SLOT_FLAG_AUTONOMOUS;
    storage_digest_bytes(&h, offsetof(struct slot_header, sha256), h.sha256);
    uint8_t expected[32];
    memcpy(expected, h.sha256, sizeof expected);
    const struct a733_storage_fence_window window = {slot, h.extent[0].first_sector, 1, boot_unit};
    if (!boot_window(&window)) return 0;
    int ok = !os_stop_requested() && os_trial_healthy() && hw->live() && !os_stop_requested() &&
             sunstone_deadline_now_us() < until &&
             hw->write_piece(a733_card_header(boot_unit, slot), 1, (const uint8_t *)&h) &&
             slot_matches(slot, expected, &h);
    return boot_window(NULL) && ok;
}

/* Publish under the lock that protects the switch to an indexed wait.
 * Once done is visible, the caller can release the request immediately. */
static void finish(struct request *r, int ok)
{
    taskENTER_CRITICAL();
    TaskHandle_t waiter = r->waiter;
    const int indexed = r->indexed;
    atomic_store_explicit(&r->done, ok ? 1 : -1, memory_order_release);
    if (waiter) {
        if (indexed) xTaskNotifyGiveIndexed(waiter, WAIT_INDEX);
        else (void)os_application_wake_task_locked(waiter);
    }
    taskEXIT_CRITICAL();
}

/* The note for a refused request or a failed open (the first-failure record's value): bits 7:0 the stage, 23:8 its detail (the low 16 bits:
 * result | platform stage << 8), 26:24 INTID 193 before the owner masked it (enabled, pending, active), 30:28 after the mask settled.
 * A failed identification (stage 7) has its own layout, marked by bit 31: 7:0 what stage ENTER_1V8 found (a733_mmc_platform.h enter_obs),
 * 11:8 the platform stage, 14:12 the platform result, then the PF bank as the first open found it (17:16 power mode, PIO 0x40 bits 11:10;
 * 19:18 voltage status, PIO 0x48 bits 11:10; 20 selector, PIO 0x70 bit 0) and as the reopen found it (22:21, 24:23, 25), and 30:26 the first
 * open's PIO 0x70 bits 5:1. */
extern uint32_t os_sd_bank_first[3], os_sd_bank_reopen[3];
static uint32_t bank_fields(const uint32_t raw[3])
{
    return (raw[0] >> 10 & 3u) | (raw[1] >> 10 & 3u) << 2 | (raw[2] & 1u) << 4;
}
static uint32_t diag_word(void)
{
    if (os_sd_diag[0] == 7)
        return (uint32_t)(os_sd_diag[1] >> 40 & 0xff) | (uint32_t)(os_sd_diag[1] >> 8 & 15) << 8 | (uint32_t)(os_sd_diag[1] & 7) << 12 |
               bank_fields(os_sd_bank_first) << 16 | bank_fields(os_sd_bank_reopen) << 21 | (os_sd_bank_first[2] >> 1 & 31u) << 26 | 1u << 31;
    if (os_sd_diag[0] >= 30)                         /* a refused request: stage in 5:0, then the 26 bits of large_sd.c PLATX (stages 33 and 34: write_fail's core error, protocol step and interrupt status) */
        return os_sd_note_value((unsigned)os_sd_diag[0], os_sd_diag[1]);
    return (uint32_t)(os_sd_diag[0] & 0xff) | (uint32_t)(os_sd_diag[1] & 0xffff) << 8 | (uint32_t)(os_sd_diag[2] & 7) << 24 |
           (uint32_t)(os_sd_diag[3] & 7) << 28;
}
static uint64_t bound_from_now(uint64_t bound);
void os_sd_write_progress(uint64_t allowance_us)
{
    struct request *r = active_write;
    if (!r) return;
    const uint64_t limit = bound_from_now(allowance_us);
    const uint64_t previous = atomic_exchange_explicit(&r->write_until_us, limit, memory_order_acq_rel);
    if (limit < previous && r->waiter == os_application_main_task())
        os_application_wake_task(r->waiter);
}
static void serve(struct request *r)
{
    const struct os_sd_device *d = hw->device;
    int ok = 0;
    const int writing = is_write(r->kind);
    const int needs_fence = writing || r->kind == K_TRANSACTION || r->kind == K_BOOT_OPEN ||
                            r->kind == K_BOOT_CLOSE || r->kind == K_CONFIRM;
    if ((r->kind == K_FENCE || needs_fence) &&
        (atomic_load_explicit(&writes_revoked, memory_order_relaxed) || !hw->write_admitted() ||
         (needs_fence && !writes_enabled))) {
        finish(r, 0);
        return;
    }
    if (writing) {
        active_write = r;
        os_sd_write_progress(OS_SD_BOUND_WRITE_US);
    }
    switch (r->kind) {
    case K_READ:
        ok = d->sync.read(d->sync.context, r->sector, r->count, r->buffer) == 1;
        break;
    case K_CLASSIFIED_WRITE:
        if (retirement_write(r->phase, r->token))
            ok = hw->write_piece(r->sector, r->count, r->source);
        retirement_written(ok);
        break;
    case K_WRITE_RANGE: {
        /* File data written behind the caller: the pieces of one run, each as the caller's own synchronous writes would be, from the first
         * sector in the pieces' alignment. A stop request between pieces ends the run. */
        uint64_t sector = r->sector;
        uint32_t left = r->count;
        const uint8_t *data = r->source;
        ok = 1;
        while (left && ok) {
            uint32_t n = fwr_write_piece_sectors(sector, left, d->buffer_sectors, unit_sectors);
            ok = retirement_write(FWR_PHASE_DATA, r->token) && hw->write_piece(sector, n, data);
            retirement_written(ok);
            if (ok && left > n && os_quiesce_requested(&storage_quiesce)) ok = 0;
            sector += n; left -= n; data += (size_t)n * 512u;
        }
        break;
    }
    case K_TRANSACTION: ok = retirement_event(r->event, r->operation, &r->token); break;
    case K_FENCE: {
        /* Once per open card. A card that gets no fence stays read-only, which is a result and not a failure. */
        uint8_t blob[A733_STORAGE_FENCE_BYTES];
        size_t bytes = 0;
        ok = !writes_enabled && transaction.session != UINT32_MAX && (bytes = fence_build(NULL, blob)) != 0 &&
            hw->fence(blob, bytes);
        if(ok){writes_enabled=1;ok=retirement_enable();}
        break;
    }
    case K_CONFIRM: ok = confirm_trial(r->confirm_until); break;
    case K_BOOT_CLOSE: ok = boot_window(NULL); break;
    case K_BOOT_OPEN: {
        const struct a733_storage_fence_window window = {r->value, r->sector, r->count, boot_unit};
        ok = boot_window(&window);
        break;
    }
    case K_BOOT_WRITE: {
        /* Pieces of one run inside the open window; the bound fence refuses anything else at the command. */
        uint64_t sector = r->sector;
        uint32_t left = r->count;
        const uint8_t *data = r->source;
        ok = boot_open != 0;
        while (left && ok) {
            const uint32_t n = left < d->buffer_sectors ? left : d->buffer_sectors;
            ok = hw->write_piece(sector, n, data);
            sector += n; left -= n; data += (size_t)n * 512u;
        }
        break;
    }
    case K_UNIT: ok = hw->allocation_unit(&r->value, &boot_unit); break;
    case K_REGION: ok = hw->set_write_region(r->buffer, r->bytes); break;
    case K_RELEASE_REGION:
        ok = !transaction.active && !transaction.failed && hw->release_write_region(r->buffer, r->bytes);
        break;
    case K_CLOSE:
        if(writes_enabled&&(atomic_load_explicit(&retirement,memory_order_acquire)&255u))break;
        hw->close();ok=hw->closed&&hw->closed();
        if(ok){atomic_store(&closed,1);atomic_store_explicit(&storage_state,SD_CLOSED,memory_order_release);}
        else atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        break;
    }
    /* A refused request leaves its stage as a note, except the fence's refusals (stages 20 to 25: preconditions, parse, verify, binding, another card;
     * 26: the card's table gives no fence), which leave the card read-only. The first failure record names the SD0 binding when it came first, and a thermal or
     * watchdog stop that follows the controller's retention cannot hide it. */
    if (!ok && (r->kind != K_CONFIRM || os_sd_diag[0]) && !(os_sd_diag[0] >= 20 && os_sd_diag[0] <= 26)) {
        /* A failed write also carries its pieces written and the bus timing in the record's aux field (bits 30:16 of the site word). */
        uint32_t aux = (os_sd_diag[0] == 33 || os_sd_diag[0] == 34 || (os_sd_diag[0] >= 37 && os_sd_diag[0] <= 40)) ? (uint32_t)(os_sd_diag[2] & 0x7fff) : 0;
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(APPLICATION) | aux << 16, diag_word(), SUNSTONE_CRUMB_HERE());
    }
    active_write = NULL;
    finish(r, ok);
}

/* Hardware requests finish before this step. The owner record proves the
 * filesystem's last completed transaction without consulting application RAM. */
static int owner_quiesce_step(void)
{
    if(!os_quiesce_requested(&storage_quiesce))return 0;
    atomic_store(&closed,1);                  /* close admission before draining publishers */
    if(os_quiesce_result(&storage_quiesce)==OS_QUIESCE_FAULT)return 1;
    if(atomic_load_explicit(&posting,memory_order_acquire))return 1;
    struct request *r=atomic_exchange(&writer_slot,NULL);
    if(r)finish(r,0);
    if(atomic_load_explicit(&storage_state,memory_order_acquire)==SD_CLOSED){
        os_quiesce_complete(&storage_quiesce);return 1;
    }
    if(retirement_fault(&storage_quiesce))return 1;
    if(!hw){
        atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x903,
            diag_word(),SUNSTONE_CRUMB_HERE());
        return 1;
    }
    hw->close();
    if(!hw->closed||!hw->closed()){
        atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x904,
            diag_word(),SUNSTONE_CRUMB_HERE());
        return 1;
    }
    atomic_store_explicit(&storage_state,SD_CLOSED,memory_order_release);
    os_quiesce_complete(&storage_quiesce);return 1;
}

/* A stop requested before the first storage call's open prevents the open's first hardware access. */
static int owner_open_allowed(void)
{
    if(!os_sd_closing())return 1;
    atomic_store_explicit(&storage_state,SD_CLOSED,memory_order_release);
    os_quiesce_complete(&storage_quiesce);return 0;
}

/* The open's result for every task that waits for it (start): the result first, then the bit, which wakes every waiter. */
static _Atomic(TaskHandle_t) main_waiting;      /* the main task while it waits for the open (wait_ready) */
static void publish_ready(int result)
{
    taskENTER_CRITICAL();
    atomic_store(&ready, result);
    TaskHandle_t m = atomic_load(&main_waiting);
    if (m) (void)os_application_wake_task_locked(m);
    taskEXIT_CRITICAL();
    (void)xEventGroupSetBits(ready_group, READY_BIT);
}

/* The SD0 platform's fault number (apps/os/large_sd.c; weak: the host checks of the owner link no binding). The card's
 * failure is noted by the open (open_card) or by the stop's record, not by an owner record when it happens, so the number
 * is marked noted here: later faults do not stand aside for it (os_quiesce_note_recorded). */
extern uint32_t os_sd_fault_order(void) __attribute__((weak));
static void platform_fault_noted(void){if(os_sd_fault_order)os_quiesce_order_noted(os_sd_fault_order());}
/* Open the card for the first storage call. The open's waits are bounded by the owner's own deadline slot
 * (os_sd_open_owner registers it), so every caller of start hears the result. */
static int open_card(void)
{
    if (!owner_open_allowed()) { publish_ready(-1); return 0; }
    hw = os_sd_open_owner();
    atomic_store_explicit(&storage_state,hw?SD_OPEN:SD_FAILED,memory_order_release);
    atomic_store(&first_us, sunstone_deadline_now_us());
    if (!hw) {
        /* A failed open leaves the controller's state uncertain and the platform register lock retained, which the thermal service
         * then reports as its own failure. Note the open's stage before any caller hears the failure, so that the record names
         * the SD0 binding (the diagnostic word: stage in bits 7:0, its detail above). */
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(APPLICATION), diag_word(), SUNSTONE_CRUMB_HERE());
        publish_ready(-1);
        platform_fault_noted();
        return 0;
    }
    publish_ready(1);
    return 1;
}

/* The task tag as the owner's first instruction found it: the board report carries it (ss_storage_owner_space). */
static volatile uint8_t entry_seen, entry_tagged;
/* The owner exists from the OS start, but the card stays unpowered until the first storage call asks for it (start): the
 * owner sleeps on its request notification and opens the card when it finds the state STARTING. */
static void owner_main(void *unused)
{
    entry_tagged = xTaskGetApplicationTaskTag(NULL) != NULL;
    entry_seen = 1;
    (void)unused;
    for (;;) {
        const int open = hw != NULL;
        uint64_t slept_from = sunstone_deadline_now_us();
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!open) {
            if (atomic_load_explicit(&storage_state, memory_order_acquire) != SD_STARTING) continue;
            if (!open_card()) for (;;) vTaskSuspend(NULL);
            continue;
        }
        atomic_fetch_add(&idle_us, sunstone_deadline_now_us() - slept_from);
        atomic_fetch_add(&wake_count, 1);
        atomic_fetch_or(&owner_core_mask, 1u << portGET_CORE_ID());
        for (;;) {
            if(owner_quiesce_step())break;
            struct request *r = atomic_exchange(&writer_slot, NULL);
            if (r) { serve(r); platform_fault_noted(); continue; }
            break;
        }
    }
}

/* The time `bound` from now. */
static uint64_t bound_from_now(uint64_t bound)
{
    return sunstone_deadline_now_us() + bound;
}
/* How long the main task may wait for request r before its first expected progress (apps/os/sd_hw.h derives each term). */
static uint64_t request_bound_us(const struct request *r)
{
    static const uint64_t bound[] = {
        [K_READ] = OS_SD_BOUND_FILE_READ_US, [K_FENCE] = OS_SD_BOUND_STEP_US + OS_SD_BOUND_READ_US,
        [K_UNIT] = OS_SD_BOUND_UNIT_US, [K_REGION] = OS_SD_BOUND_STEP_US, [K_CLOSE] = OS_SD_BOUND_CLOSE_US,
        [K_TRANSACTION] = OS_SD_BOUND_STEP_US, [K_CLASSIFIED_WRITE] = OS_SD_BOUND_WRITE_US,
        [K_WRITE_RANGE] = OS_SD_BOUND_WRITE_US, [K_RELEASE_REGION] = OS_SD_BOUND_STEP_US,
        [K_BOOT_OPEN] = OS_SD_BOUND_STEP_US + OS_SD_BOUND_READ_US, [K_BOOT_WRITE] = OS_SD_BOUND_WRITE_US,
        [K_BOOT_CLOSE] = OS_SD_BOUND_STEP_US + OS_SD_BOUND_READ_US, [K_CONFIRM] = OS_RENEW_US,
    };
    return bound[r->kind];
}
static int request_done(void *context)
{
    struct request *r = context;
    return atomic_load_explicit(&r->done, memory_order_acquire);
}
static void wait_request(struct request *r)
{
    /* A caller above the owner lends it its priority while it waits (include/os_priority_order.h). */
    const int lent = os_owner_lend(owner, OS_PRIORITY_SD);
    if (xTaskGetCurrentTaskHandle() == os_application_main_task()) {
        uint64_t limit = bound_from_now(request_bound_us(r));
        while (!request_done(r)) {
            if (is_write(r->kind)) limit = atomic_load_explicit(&r->write_until_us, memory_order_acquire);
            if (sunstone_deadline_now_us() >= limit) break;
            board_service_progress(OS_TASK_APPLICATION);
            if (os_application_wait_ready(limit, request_done, r) == SUNSTONE_DEADLINE_ERROR) break;
        }
        /* A second deadline wait would replace the watchdog's record of the
         * expired wait. Use the worker index until the owner returns the loan. */
        if (!request_done(r)) {
            taskENTER_CRITICAL();
            r->indexed = 1;
            taskEXIT_CRITICAL();
        }
    }
    while (!request_done(r)) ulTaskNotifyTakeIndexed(WAIT_INDEX, pdTRUE, portMAX_DELAY);
    os_owner_lend_end(lent);
}
static int post(_Atomic(struct request *) *slot, struct request *r, int wait)
{
    os_owner_priority_check(OS_PRIORITY_SD);
    atomic_fetch_add(&posting,1);
    if(atomic_load(&closed)||os_sd_closing()){
        atomic_fetch_sub_explicit(&posting,1,memory_order_release);return 0;
    }
    atomic_fetch_or(&caller_core_mask, 1u << portGET_CORE_ID());
    atomic_init(&r->done, 0);
    atomic_init(&r->write_until_us, is_write(r->kind) ? bound_from_now(request_bound_us(r)) : 0);
    r->waiter = wait || r->kind == K_WRITE_RANGE ? xTaskGetCurrentTaskHandle() : NULL;
    r->indexed = r->waiter != os_application_main_task();
    struct request *none = NULL;
    int posted=atomic_compare_exchange_strong(slot,&none,r);
    atomic_fetch_sub_explicit(&posting,1,memory_order_release);
    if(!posted)return 0;                    /* one request per mailbox */
    xTaskNotifyGive(owner);
    if (!wait) return 1;
    wait_request(r);
    return atomic_load(&r->done) == 1;
}

/* The card's pins are the binding's (os_large_sd_pins, apps/os/large_sd.c). */
int os_sd_pins(struct a733_pin_handoff *pins) { return pins != NULL; }
/* The start entry of the SD0 owner (apps/os/os-services.h, in every image): the owner task, which opens nothing until a storage
 * call asks. It is an OS service task and runs in the kernel's table from its first instruction (include/os_space.h). */
int os_sd_start(void)
{
    ready_group = xEventGroupCreateStatic(&ready_storage);
    owner = os_guarded_task_create(owner_main, "sd-owner", OWNER_STACK_WORDS, NULL, OWNER_PRIORITY, &owner_tcb);
    return ready_group != NULL && owner != NULL;
}

/* The owner task: for the QEMU check that it holds no application tag. */
TaskHandle_t os_sd_owner_task(void) { return owner; }
/* The cores on which the owner has served requests, one bit each. */
uint32_t os_sd_owner_cores_served(void) { return atomic_load(&owner_core_mask); }

static int open_published(void) { return atomic_load(&ready) != 0; }
/* Wait for the open's result, up to OS_SD_OPEN_BOUND_US (sd_hw.h); an open that has not finished by then answers 0. The
 * bit is set after the result is stored and is never cleared, and a task notification cannot end an event-group wait. The
 * main task first waits in its OS wait, which the owner ends (publish_ready) and which rechecks the result once it is
 * registered; if that wait is refused, it waits for the bit as the other callers do. The callers hold no deadline slot of
 * their own. */
static int wait_ready(void)
{
    const uint64_t limit = bound_from_now(OS_SD_OPEN_BOUND_US);
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (self == os_application_main_task()) {
        atomic_store(&main_waiting, self);
        while (!open_published() && sunstone_deadline_now_us() < limit) {
            board_service_progress(OS_TASK_APPLICATION);
            if (os_application_wait_unless(limit, open_published) == SUNSTONE_DEADLINE_ERROR) break;
        }
        atomic_store(&main_waiting, NULL);
        if (open_published() || sunstone_deadline_now_us() >= limit) return atomic_load(&ready) == 1;
    }
    const uint64_t now = sunstone_deadline_now_us();
    const TickType_t ticks = now < limit ? (TickType_t)((limit - now + 999u) / 1000u * configTICK_RATE_HZ / 1000u) + 1u : 0;
    (void)xEventGroupWaitBits(ready_group, READY_BIT, pdFALSE, pdTRUE, ticks);
    return atomic_load(&ready) == 1;
}

/* The card for the storage service: the first call asks the owner to open it, and every call made before the open has
 * finished waits for its result. */
static int start(void)
{
    if(os_sd_closing())return 0;
    unsigned state=SD_UNOPENED;
    if(atomic_compare_exchange_strong_explicit(&storage_state,&state,SD_STARTING,memory_order_acq_rel,memory_order_acquire))
        xTaskNotifyGive(owner);
    else if(state!=SD_STARTING&&state!=SD_OPEN)return 0;
    /* The open's waiters lend the owner their priority until the result or the bound (include/os_priority_order.h). */
    const int lent=os_owner_lend(owner,OS_PRIORITY_SD);
    const int opened=wait_ready();
    os_owner_lend_end(lent);
    return opened;
}

/* --- the writer's view -------------------------------------------------------------------------------------------- */
/* Each request is built on its caller's stack and held there until the owner finishes it (post waits), so a task whose
 * post is refused because the mailbox holds another task's request changes nothing of that request. */
static int writer_read(void *c, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)c;
    /* Reject an invalid tail before the first command can modify the output buffer. */
    if (!out || !count || sector >= hw->sectors || count > hw->sectors - sector) return 0;
    for (uint32_t done = 0; done < count;) {
        uint32_t n = count - done < OS_SD_READ_SECTORS ? count - done : OS_SD_READ_SECTORS;
        struct request r = {.kind = K_READ, .sector = sector + done, .count = n, .buffer = out + (size_t)done * 512u};
        if (!post(&writer_slot, &r, 1)) return 0;
        done += n;
    }
    return 1;
}
/* Write-behind (struct fwr_device write_start and write_status): one run of file data at a time, posted without waiting. The request
 * lives here until write_status sees it finished; the task that posted it is notified when it does. */
static struct request flight;
static int flight_posted;
static int writer_write_start(void *c, uint64_t sector, uint32_t count, const uint8_t *data, uint32_t token)
{
    (void)c;
    if (flight_posted || !count) return 0;
    flight = (struct request){.kind = K_WRITE_RANGE, .sector = sector, .count = count, .source = data, .token = token};
    if (!post(&writer_slot, &flight, 0)) return 0;
    flight_posted = 1;
    return 1;
}
static int writer_write_status(void *c, int wait)
{
    (void)c;
    if (!flight_posted) return -1;
    if (wait && !atomic_load_explicit(&flight.done, memory_order_acquire)) wait_request(&flight);
    int done = atomic_load_explicit(&flight.done, memory_order_acquire);
    if (!done) return 0;
    flight_posted = 0;
    return done == 1 ? 1 : -1;
}
/* Every write of the volume is classified by the filesystem (writer_classified); the device's plain write is not one. */
static int writer_write(void *c, uint64_t sector, uint32_t count, const uint8_t *data)
{
    (void)c; (void)sector; (void)count; (void)data;
    return 0;
}
static int writer_transaction(void *c, unsigned event, unsigned operation, uint32_t *token)
{
    (void)c;
    struct request r = {.kind=K_TRANSACTION,.event=event,.operation=operation,.token=*token};
    if (!post(&writer_slot, &r, 1)) return 0;
    *token=r.token;
    return 1;
}
static int writer_classified(void *c, uint64_t sector, uint32_t count, const uint8_t *data, unsigned phase, uint32_t token)
{
    (void)c;
    if (!hw || !count || count > hw->device->buffer_sectors) return 0;
    struct request r = {.kind=K_CLASSIFIED_WRITE,.sector=sector,.count=count,.source=data,.phase=phase,.token=token};
    return post(&writer_slot, &r, 1);
}
/* Open the card. The owner then binds the write path to the card's fence; 1 with the card open, read-only when it has
 * no fence (os_sd_file_writable tells). */
static int card_open(void)
{
    if (!start()) return 0;
    struct request fence = {.kind = K_FENCE};
    (void)post(&writer_slot, &fence, 1);
    struct request unit = {.kind = K_UNIT};
    if (!post(&writer_slot, &unit, 1)) return 0;
    unit_sectors = unit.value;
    return 1;
}
/* Register the storage service's flush buffer so the FAT32 service flushes from it straight into the controller. */
static int write_region(uint8_t *base, size_t bytes)
{
    if (!start()) return 0;
    struct request r = {.kind = K_REGION, .buffer = base, .bytes = bytes};
    return post(&writer_slot, &r, 1);
}
/* The block device for the FAT32 write service; call after os_sd_card_open. */
static int writer_device(struct fwr_device *d)
{
    if (!hw || atomic_load(&ready) != 1) return 0;
    *d = (struct fwr_device){
        .context = NULL, .read = writer_read, .sectors = hw->sectors,
        .au_sectors = unit_sectors, .max_write_sectors = hw->device->buffer_sectors,
    };
    if (os_sd_file_writable()) {
        d->write = writer_write;
        d->write_start = writer_write_start;
        d->write_status = writer_write_status;
        d->transaction = writer_transaction;
        d->write_classified = writer_classified;
    }
    return 1;
}

int os_sd_file_writable(void)
{
    return (atomic_load_explicit(&retirement, memory_order_acquire) >> 32) &&
           !atomic_load_explicit(&writes_revoked, memory_order_acquire) && hw->write_admitted();
}
int os_sd_release_file_region(void *base, size_t bytes)
{
    struct request r = { .kind = K_RELEASE_REGION, .buffer = base, .bytes = bytes };
    return post(&writer_slot, &r, 1);
}

/* --- the storage service (apps/os/storage.c, sd-file-region.h) ------------------------------------------------------- */
int os_sd_card_open(void) { return card_open(); }
int os_sd_file_region(void *base, size_t bytes) { return write_region(base, bytes); }
int os_sd_file_device(struct fwr_device *d) { return writer_device(d); }

/* --- a boot update (sd-file-region.h) ------------------------------------------------------------------------------ */
int os_sd_boot_update_begin(unsigned target, uint64_t first_sector, uint64_t sectors)
{
    const struct a733_storage_fence_window window = {target, first_sector, sectors, boot_unit};
    if (!hw || sectors > UINT32_MAX || !a733_storage_fence_window_valid(&window)) return 0;
    struct request r = {.kind = K_BOOT_OPEN, .value = target, .sector = first_sector, .count = (uint32_t)sectors};
    return post(&writer_slot, &r, 1);
}
int os_sd_boot_write(uint64_t sector, uint32_t count, const uint8_t *data)
{
    if (!hw || !count || !data) return 0;
    struct request r = {.kind = K_BOOT_WRITE, .sector = sector, .count = count, .source = data};
    return post(&writer_slot, &r, 1);
}
int os_sd_boot_update_end(void)
{
    if (!hw) return 0;
    struct request r = {.kind = K_BOOT_CLOSE};
    return post(&writer_slot, &r, 1);
}

static int post_confirmation(struct os_volume *volume, void *context)
{
    (void)volume;
    return post(&writer_slot, context, 1) ? 1 : -EIO;
}

int ss_card_boot_confirm(void)
{
    static int requested;
    if (!os_boot()->trial.attempt) return 0;
    if (!os_application_main_task() || xTaskGetCurrentTaskHandle() != os_application_main_task()) return -EPERM;
    if (requested || os_stop_requested() || os_application_live() != 1) return -EBUSY;
    requested = 1;
    /* Allow one watchdog renewal interval for admission, then one write,
     * readback and close. A card in prolonged recovery may exceed this
     * allowance. Keep the job alive but stop certifying a healthy trial. */
    struct request r = {.kind = K_CONFIRM, .confirm_until = bound_from_now(OS_RENEW_US)};
    const uint64_t until = r.confirm_until + OS_SD_WRITE_STOP_US + OS_SD_WRITE_BLOCK_US +
                           2 * (OS_SD_STEP_US + OS_SD_READ_US(1));
    return os_storage_exclusive_until(post_confirmation, &r, until);
}

/* --- the card as a block device for an application (include/sunstone_storage.h) --------------------------------------- */
/* On a bench boot the volume is the runner's image in DRAM and nothing else opens the card, so the application that opens it
 * is the owner's only client and its requests never meet another in the mailbox. On a card boot the storage service has
 * mounted the card's partition: a second writer of that volume could not keep it consistent, so the open is refused. */
_Static_assert(SS_CARD_SLOT_A == A733_STORAGE_FENCE_SLOT_A && SS_CARD_SLOT_B == A733_STORAGE_FENCE_SLOT_B &&
               SS_CARD_MONITOR == A733_STORAGE_FENCE_MONITOR, "the application's boot targets are the fence's");
static atomic_int card_client;
/* Reserve the bench client for reads until shutdown. Only ss_card_open publishes
 * state 2, which permits boot updates. This path never posts K_FENCE or K_UNIT. */
int ss_card_open_read_only(struct fat32_device *device, uint32_t cid[4], uint32_t minimum, uint32_t *limit)
{
    int none = 0;
    if (!limit) return 0;
    *limit = OS_SD_READ_SECTORS;
    if (!device || !cid || minimum > *limit || os_boot()->boot_source != A733_BOOT_SOURCE_BENCH ||
        os_boot()->bench_sd_write.sectors || !atomic_compare_exchange_strong(&card_client, &none, 1)) return 0;
    /* Identification alone leaves close_ready false. Collect one untimed
     * sector before any refusal based on the identified card or counters. */
    uint8_t scratch[512];
    if (!start() || !writer_read(NULL, 0, 1, scratch)) return 0;
    if (!hw->cid || !hw->sector_addressed || hw->write_admitted()) return 0;
    memcpy(cid, hw->cid, sizeof(uint32_t) * 4);
    *device = (struct fat32_device){.read = writer_read, .sectors = hw->sectors};
    return 1;
}

int ss_card_open(void *region, size_t bytes, struct fwr_device *device)
{
    if (!device || (!region) != (!bytes)) return -EINVAL;
    if (os_boot()->boot_source != A733_BOOT_SOURCE_BENCH) return -EBUSY;
    int none = 0;
    if (!atomic_compare_exchange_strong(&card_client, &none, 1)) return -EBUSY;
    if (!card_open() || (region && !write_region(region, bytes)) || !writer_device(device)) {
        atomic_store(&card_client, 0);
        return -ENODEV;
    }
    atomic_store(&card_client, 2);
    return os_sd_file_writable() ? 2 : 1;
}
static int card_client_open(void) { return atomic_load(&card_client) == 2; }
uint32_t ss_card_boot_unit(void) { return card_client_open() ? boot_unit : 0; }
int ss_card_boot_begin(unsigned target, uint64_t first, uint64_t sectors)
{ return card_client_open() && os_sd_boot_update_begin(target, first, sectors); }
int ss_card_boot_write(uint64_t sector, uint32_t count, const void *data)
{ return card_client_open() && os_sd_boot_write(sector, count, data); }
int ss_card_boot_end(void) { return card_client_open() && os_sd_boot_update_end(); }

/* --- the application kit (include/sunstone_storage.h): diagnostics ------------------------------------------------------- */
int ss_storage_diagnostic(uint64_t out[4])
{
    if (!out) return 0;
    for (unsigned i = 0; i < 4; ++i) out[i] = os_sd_diag[i];
    return 1;
}
int ss_storage_mode(uint64_t out[5])
{
    if (!out) return 0;
    for (unsigned i = 0; i < 5; ++i) out[i] = os_sd_mode[i];
    return 1;
}
extern uint8_t os_sd_pf_open, os_sd_pf_closed;
int ss_storage_pf_bank(uint64_t *out)
{
    if (!out) return 0;
    *out = bank_fields(os_sd_bank_first) | bank_fields(os_sd_bank_reopen) << 5 | (uint64_t)(os_sd_pf_open & 7u) << 10 | (uint64_t)(os_sd_pf_closed & 15u) << 13;
    return 1;
}
int ss_storage_owner_space(uint64_t *out)
{
    if (!out) return 0;
    /* Every task runs in the kernel's table (include/os_space.h): bits 1:0 are 1 once the owner has run. */
    *out = !entry_seen ? 0 : 1 | (uint64_t)entry_tagged << 2;
    return 1;
}
int ss_storage_owner_stats(struct ss_storage_owner_stats *out)
{
    if (!out || atomic_load_explicit(&ready,memory_order_acquire)!=1) return 0;
    uint64_t now = sunstone_deadline_now_us();
    uint64_t slept = atomic_load(&idle_us) + hw->owner_sleep_us();
    *out = (struct ss_storage_owner_stats){
        .elapsed_us = now - first_us, .asleep_us = slept,
        .wakes = atomic_load(&wake_count) + hw->owner_wakes(),
        .owner_cores = atomic_load(&owner_core_mask), .caller_cores = atomic_load(&caller_core_mask)};
    hw->irq_counts(out->irq_entries, &out->irq_stray, &out->irq_recheck);
    for (unsigned c = 0; c < 8; ++c) if (out->irq_entries[c]) out->irq_cores |= 1u << c;
    return 1;
}
