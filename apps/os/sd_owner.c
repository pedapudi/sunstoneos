/* The single SD0 owner task of the OS image (docs/sd-card.md). Every image links the card's write path; a session writes
 * only when it grants SS_DEVICE_CARD_WRITE, and then only inside the bounds that are its first input (write_granted).
 *
 * The native adapter admits register access only from the task that opened the card, so one task, the owner, performs
 * every card operation. It serves two mailboxes, each holding at most one request: the loader's reads (high priority)
 * and the writer's reads and write pieces (low priority). A write piece fits in the device's admitted buffer, and
 * the owner looks at the loader's mailbox between pieces, so a model-loading read waits for at most the piece in flight.
 * Each request lives on its caller's stack, and the caller sleeps on a task notification until the owner finishes it; the
 * owner sleeps on one until a request arrives. Tasks that wait for the card to open wait on one event-group bit. Controller completion and bounded register waits are served inside a request by apps/os/large_sd.c.
 *
 * os_large_device() here is the loader's entry (large_sd.c names its own open os_sd_open_owner_device) and returns a proxy
 * whose requests the owner runs. */
#include <sunstone_stack_callbacks.h>
#include "FreeRTOS.h"
#include "sunstone_task_capacity.h"
#include "task.h"
#include "event_groups.h"
#include "sd_hw.h"
#include "sd-file-region.h"
#include "quiesce.h"
#include "cpu-return.h"
#include "os_space.h"
#include "os-task.h"
#include "../board/application.h"
#include "os.h"
#include "application.h"
#include "sunstone_crumb.h"
#include "fat32_rw.h"
#include "sunstone_deadline.h"
#include "sunstone_storage.h"
#include "a733_storage_bounds.h"
#include "a733_storage_digest.h"
#include <stdatomic.h>
#include <string.h>

#define OWNER_STACK_WORDS 2048u
#define OWNER_PRIORITY (tskIDLE_PRIORITY + 2)
#include "sunstone_notify.h"
#define WAIT_INDEX SS_NOTIFY_REQUEST_WAIT   /* notification index a caller sleeps on; index 0 is the owner's */

enum kind { K_READ, K_ASYNC_READ, K_WRITE, K_ENABLE, K_UNIT, K_REGION, K_CLOSE, K_TRANSACTION, K_CLASSIFIED_WRITE, K_WRITE_RANGE, K_RELEASE_REGION };
struct request {
    enum kind kind;
    uint64_t sector;
    uint32_t count;
    uint8_t *buffer;
    const uint8_t *source;
    size_t bytes;
    TaskHandle_t waiter;
    uint32_t value, token;
    unsigned event, operation, phase;
    _Atomic uint64_t write_until_us;
    atomic_int done;               /* 0 pending, 1 succeeded, -1 failed */
};
static _Atomic(struct request *) loader_slot, writer_slot;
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
    return kind == K_WRITE || kind == K_CLASSIFIED_WRITE || kind == K_WRITE_RANGE;
}
static atomic_int ready, closed;           /* 0 starting, 1 open, -1 failed */
static uint32_t unit_sectors;
static _Atomic uint64_t idle_us, wake_count, first_us;
static _Atomic uint32_t owner_core_mask, caller_core_mask;
static struct os_large_device proxy;
#include "sd_note.h"
extern uint64_t os_sd_diag[4];
extern uint64_t os_sd_mode[5];                  /* apps/os/large_sd.c: the bus speed mode and its steps */

enum { SD_UNOPENED, SD_STARTING, SD_OPEN, SD_CLOSED, SD_FAILED };
static atomic_uint storage_state, posting;
static unsigned writes_enabled;
/* Owner-only fields; the supervisor observes one coherent release snapshot.
 * The high word names the write session, the low byte its unsafe phase. */
static struct {
    uint32_t session, serial, token;
    unsigned operation, active, consistent, dirty, failed, phase;
} transaction;
static atomic_uint_fast64_t retirement;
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
/* The card closes to new work once the stop reaches it. A returning stop comes after the application's finish, which
 * unmounted the volume, so it closes at once. A resident stop first lets the application finish and the storage service
 * unmount (the WORK and QUEUES classes, apps/os/storage.c), which still write; the card closes with its DEVICES class.
 * Weak: the host checks of the returning lifetime link no resident stop. */
extern int os_stop_resident(void) __attribute__((weak));
int os_sd_closing(void)
{return os_stop_requested()&&(!os_stop_resident||!os_stop_resident()||os_quiesce_requested(&storage_quiesce));}
int os_sd_quiesce_register(void)
{
    SS_STACK_TARGET(os_quiesce.step, storage_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    return os_quiesce_register(&storage_quiesce);
}

/* The card's write grant. The owner's rule (AGENTS.md, "images refuse writes unless their session grants them") was a build
 * option before every image linked the write path: an image without SUNSTONE_A733_OS_SD_WRITE had no write path, and the
 * runner admitted write-capable images only with the coordinator's approval of their exact bounds. The session now carries
 * the grant: SS_DEVICE_CARD_WRITE in its sealed device set, with the bounds as its first input, whose SHA-256 the sealed
 * session holds (the runner admits exactly that input, tools/storage_bounds.py). Any other bounds, and any bounds in a
 * session without the bit, enable nothing, so the native filter never binds a write range (a733_mmc_platform_native.c) and
 * the card stays read-only. The runner reads this marker to know that the image enforces the session's grant. */
__attribute__((used, retain)) const uint32_t os_card_write_session_gate = 1;
int os_sd_session_bounds(const uint8_t **blob, size_t *bytes)
{
    if (!(os_session_devices() & SS_DEVICE_CARD_WRITE)) return 0;
    unsigned inputs = 0;
    const struct ss_input_fact *in = os_session_inputs(&inputs);
    if (!in || !inputs || !in[0].bytes) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)in[0].address;
    uint8_t hash[32];
    storage_digest_bytes(p, (size_t)in[0].bytes, hash);
    if (memcmp(hash, in[0].sha256, sizeof hash)) return 0;
    *blob = p;
    *bytes = (size_t)in[0].bytes;
    return 1;
}
static int write_granted(const uint8_t *blob, size_t bytes)
{
    const uint8_t *granted;
    size_t granted_bytes;
    return blob && os_sd_session_bounds(&granted, &granted_bytes) && granted_bytes == bytes && !memcmp(granted, blob, bytes);
}

/* The waiter is read before `done` is stored, because the request lives on the waiter's stack and is gone once the waiter
 * sees `done`. The main task waits in its OS wait (post), which a notification on its own index ends. */
static void finish(struct request *r, int ok)
{
    TaskHandle_t waiter = r->waiter;
    atomic_store_explicit(&r->done, ok ? 1 : -1, memory_order_release);
    if (!waiter) return;
    xTaskNotifyGiveIndexed(waiter, WAIT_INDEX);
    if (waiter == os_application_main_task()) os_application_wake_task(waiter);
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
    const struct os_large_device *d = hw->device;
    int ok = 0;
    if (is_write(r->kind)) {
        active_write = r;
        os_sd_write_progress(OS_SD_BOUND_WRITE_US);
    }
    switch (r->kind) {
    case K_READ:
        ok = SS_STACK_CALL(os_sd_hw.sync_read, d->sync.read)(d->sync.context, r->sector, r->count, r->buffer) == 1;
        break;
    case K_ASYNC_READ:
        /* The loader's pipelined request: start it, sleep until it finishes, and leave the verdict in `done`. */
        ok = SS_STACK_CALL(os_sd_hw.async_submit, d->async.submit)(d->async.context, r->sector, r->count, r->buffer) == 1 &&
            SS_STACK_CALL(os_sd_hw.wait_async, hw->wait_async)();
        break;
    case K_WRITE:
    case K_CLASSIFIED_WRITE:
        if (retirement_write(r->kind == K_WRITE ? FWR_PHASE_RAW : r->phase, r->token))
            ok = SS_STACK_CALL(os_sd_hw.write_piece, hw->write_piece)(r->sector, r->count, r->source);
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
            ok = retirement_write(FWR_PHASE_DATA, r->token) && SS_STACK_CALL(os_sd_hw.write_piece, hw->write_piece)(sector, n, data);
            retirement_written(ok);
            if (ok && left > n && os_quiesce_requested(&storage_quiesce)) ok = 0;
            sector += n; left -= n; data += (size_t)n * 512u;
        }
        break;
    }
    case K_TRANSACTION: ok = retirement_event(r->event, r->operation, &r->token); break;
    case K_ENABLE:
        /* Stage 26: the session does not grant these bounds (write_granted); like the other enable refusals, a result. */
        if (!write_granted(r->source, r->bytes)) { if (!os_sd_diag[0]) os_sd_diag[0] = 26; ok = 0; break; }
        ok = !writes_enabled && transaction.session != UINT32_MAX &&
            SS_STACK_CALL(os_sd_hw.enable_writes, hw->enable_writes)(r->source, r->bytes);
        if(ok){writes_enabled=1;ok=retirement_enable();}
        break;
    case K_UNIT: ok = SS_STACK_CALL(os_sd_hw.allocation_unit, hw->allocation_unit)(&r->value); break;
    case K_REGION: ok = SS_STACK_CALL(os_sd_hw.set_write_region, hw->set_write_region)(r->buffer, r->bytes); break;
    case K_RELEASE_REGION:
        ok = !transaction.active && !transaction.failed && SS_STACK_CALL(os_sd_hw.release_write_region, hw->release_write_region)(r->buffer, r->bytes);
        break;
    case K_CLOSE:
        if(writes_enabled&&(atomic_load_explicit(&retirement,memory_order_acquire)&255u))break;
        SS_STACK_CALL(os_sd_hw.close, hw->close)();ok=hw->closed&&SS_STACK_CALL(os_sd_hw.closed, hw->closed)();
        if(ok){atomic_store(&closed,1);atomic_store_explicit(&storage_state,SD_CLOSED,memory_order_release);}
        else atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        break;
    }
    /* A refused request leaves its stage as a note, except the enable refusals (stages 20 to 24: preconditions, parse, verify mismatch, binding;
     * 26: no session grant), which are results the application reports. The first failure record names the SD0 binding when it came first, and a thermal or
     * watchdog stop that follows the controller's retention cannot hide it. */
    if (!ok && !((os_sd_diag[0] >= 20 && os_sd_diag[0] <= 24) || os_sd_diag[0] == 26)) {
        /* A failed write also carries its pieces written and the bus timing in the record's aux field (bits 30:16 of the site word). */
        uint32_t aux = (os_sd_diag[0] == 33 || os_sd_diag[0] == 34 || (os_sd_diag[0] >= 37 && os_sd_diag[0] <= 40)) ? (uint32_t)(os_sd_diag[2] & 0x7fff) : 0;
        board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(APPLICATION) | aux << 16, diag_word(), SUNSTONE_CRUMB_HERE());
    }
    /* A failed async read reports -1 from poll; the proxy's poll reads the stored result. */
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
    struct request *r=atomic_exchange(&loader_slot,NULL);
    if(r)finish(r,0);
    r=atomic_exchange(&writer_slot,NULL);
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
    SS_STACK_CALL(os_sd_hw.close, hw->close)();
    if(!hw->closed||!SS_STACK_CALL(os_sd_hw.closed, hw->closed)()){
        atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x904,
            diag_word(),SUNSTONE_CRUMB_HERE());
        return 1;
    }
    atomic_store_explicit(&storage_state,SD_CLOSED,memory_order_release);
    os_quiesce_complete(&storage_quiesce);return 1;
}

/* A CPU return requested before the first storage call's open prevents the open's first hardware access. */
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
    atomic_store(&ready, result);
    (void)xEventGroupSetBits(ready_group, READY_BIT);
    TaskHandle_t m = atomic_load(&main_waiting);
    if (m) os_application_wake_task(m);
}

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
        return 0;
    }
    publish_ready(1);
    return 1;
}

/* TTBR0 and the task tag as the owner's first instruction found them: the QEMU check requires the kernel's table, and the board report
 * carries both (ss_storage_owner_space). */
static volatile uint64_t entry_ttbr0;
static volatile uint8_t entry_seen, entry_tagged;
uint64_t os_sd_owner_entry_ttbr(void) { return entry_ttbr0; }
/* The owner exists from the OS start, but the card stays unpowered until the first storage call asks for it (start): the
 * owner sleeps on its request notification and opens the card when it finds the state STARTING. */
static void owner_main(void *unused)
{
    uint64_t ttbr;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    entry_ttbr0 = ttbr;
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
            struct request *r = atomic_exchange(&loader_slot, NULL);        /* reads first */
            if (r) { serve(r); continue; }
            r = atomic_exchange(&writer_slot, NULL);                        /* then one write-side piece */
            if (r) { serve(r); continue; }
            break;
        }
    }
}

/* The time `bound` from now, or the session's end if that is sooner. */
static uint64_t bound_from_now(uint64_t bound)
{
    const uint64_t now = sunstone_deadline_now_us(), session = board.session.deadline_us;
    return now < session && session - now > bound ? now + bound : session;
}
/* The main task's wait for a condition, up to `limit`, in its OS wait (os_application_wait_unless): the supervisor counts
 * the main task as blocked up to the limit plus its progress window, so a wait longer than the window does not stop the
 * watchdog's renewal. A write may replace the limit after the owner observes card progress or begins a bounded recovery.
 * Waking at the previous limit observes an extension. The owner wakes the main task when it shortens a limit. */
static void main_wait(uint64_t limit, int (*done)(void), const _Atomic uint64_t *write_until_us)
{
    while (!done()) {
        if (write_until_us)
            limit = atomic_load_explicit(write_until_us, memory_order_acquire);
        if (sunstone_deadline_now_us() >= limit) return;
        board_service_progress(OS_SERVICE_APPLICATION);
        if (os_application_wait_unless(limit, SS_STACK_BIND(app_wait_unless, done)) == SUNSTONE_DEADLINE_ERROR) return;
    }
}
/* Set when the loader has released the card (os_large_device_close): it posts no request after that. */
static atomic_int loader_done;
/* How long the main task may wait for request r before its first expected progress (apps/os/sd_hw.h derives each term): the
 * bound of r's kind; a term per unit of r->count (the enable's backup sectors it re-reads, a run's sectors), with the first
 * unit's extra for the ladder's walk; and one loader request served ahead while the image's loader may still read the card. */
static uint64_t request_bound_us(const struct request *r)
{
    static const struct { uint64_t fixed_us, per_unit_us, first_unit_us; } bound[] = {
        [K_READ] = {OS_SD_BOUND_READ_US, 0, 0},       [K_ASYNC_READ] = {OS_SD_BOUND_READ_US, 0, 0},
        [K_WRITE] = {OS_SD_BOUND_WRITE_US, 0, 0},
        [K_CLASSIFIED_WRITE] = {OS_SD_BOUND_WRITE_US, 0, 0},
        [K_ENABLE] = {OS_SD_BOUND_STEP_US, OS_SD_BOUND_BACKUP_SECTOR_US, OS_SD_BOUND_BACKUP_FIRST_US},
        [K_UNIT] = {OS_SD_BOUND_UNIT_US, 0, 0},       [K_REGION] = {OS_SD_BOUND_STEP_US, 0, 0},
        [K_RELEASE_REGION] = {OS_SD_BOUND_STEP_US, 0, 0},
        [K_TRANSACTION] = {OS_SD_BOUND_STEP_US, 0, 0}, [K_CLOSE] = {OS_SD_BOUND_CLOSE_US, 0, 0},
        [K_WRITE_RANGE] = {OS_SD_BOUND_WRITE_US, 0, 0},
    };
    uint64_t us = bound[r->kind].fixed_us + (uint64_t)r->count * bound[r->kind].per_unit_us + (r->count ? bound[r->kind].first_unit_us : 0);
    if (os_large_reads_card() && !atomic_load(&loader_done)) us += OS_SD_BOUND_LOADER_US;
    return us;
}
static _Atomic(struct request *) main_request;      /* the main task's request while it waits for it (post) */
static int main_request_done(void)
{
    struct request *r = atomic_load(&main_request);
    return r && atomic_load_explicit(&r->done, memory_order_acquire);
}
/* The caller's wait for request r, which is posted. The main task first waits in its OS wait, up to its request's bound. The owner holds the
 * request until it finishes, so past the bound the main task waits on as any caller does, and the supervisor stops the watchdog's renewal one
 * progress window later. */
static void wait_request(struct request *r)
{
    if (xTaskGetCurrentTaskHandle() == os_application_main_task()) {
        atomic_store(&main_request, r);
        if (is_write(r->kind)) main_wait(0, main_request_done, &r->write_until_us);
        else main_wait(bound_from_now(request_bound_us(r)), main_request_done, NULL);
        atomic_store(&main_request, NULL);
    }
    while (!atomic_load_explicit(&r->done, memory_order_acquire)) ulTaskNotifyTakeIndexed(WAIT_INDEX, pdTRUE, portMAX_DELAY);
}
static int post(_Atomic(struct request *) *slot, struct request *r, int wait)
{
    atomic_fetch_add(&posting,1);
    if(atomic_load(&closed)||os_sd_closing()){
        atomic_fetch_sub_explicit(&posting,1,memory_order_release);return 0;
    }
    atomic_fetch_or(&caller_core_mask, 1u << portGET_CORE_ID());
    atomic_init(&r->done, 0);
    atomic_init(&r->write_until_us, is_write(r->kind) ? bound_from_now(request_bound_us(r)) : 0);
    r->waiter = wait || r->kind == K_ASYNC_READ || r->kind == K_WRITE_RANGE ? xTaskGetCurrentTaskHandle() : NULL;
    struct request *none = NULL;
    int posted=atomic_compare_exchange_strong(slot,&none,r);
    atomic_fetch_sub_explicit(&posting,1,memory_order_release);
    if(!posted)return 0;                    /* one request per mailbox */
    xTaskNotifyGive(owner);
    if (!wait) return 1;
    wait_request(r);
    return atomic_load(&r->done) == 1;
}

/* The owner reads the CCU and drives SMHC0, so the scheduler creates it at EL1 (board_application_task_privileged). */
int os_sd_task_privileged(void (*entry)(void *), void *context) { (void)context; return entry == owner_main; }
/* The card's pins are the loader's binding's (os_large_sd_pins, apps/os/large_sd.c). */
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
        main_wait(limit, open_published, NULL);
        atomic_store(&main_waiting, NULL);
        if (open_published() || sunstone_deadline_now_us() >= limit) return atomic_load(&ready) == 1;
    }
    const uint64_t now = sunstone_deadline_now_us();
    const TickType_t ticks = now < limit ? (TickType_t)((limit - now + 999u) / 1000u * configTICK_RATE_HZ / 1000u) + 1u : 0;
    (void)xEventGroupWaitBits(ready_group, READY_BIT, pdFALSE, pdTRUE, ticks);
    return atomic_load(&ready) == 1;
}

/* The card for any task of the application or the loader: the first call asks the owner to open it, and every call made
 * before the open has finished waits for its result. */
static int start(void)
{
    if(os_sd_closing())return 0;
    unsigned state=SD_UNOPENED;
    if(atomic_compare_exchange_strong_explicit(&storage_state,&state,SD_STARTING,memory_order_acq_rel,memory_order_acquire))
        xTaskNotifyGive(owner);
    else if(state!=SD_STARTING&&state!=SD_OPEN)return 0;
    return wait_ready();
}

/* --- the loader's view -------------------------------------------------------------------------------------------- */
static struct request loader_sync, loader_async;
static int proxy_read(void *c, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)c;
    loader_sync = (struct request){.kind = K_READ, .sector = sector, .count = count, .buffer = out};
    return post(&loader_slot, &loader_sync, 1);
}
static int proxy_submit(void *c, uint64_t sector, uint32_t count, uint8_t *buffer)
{
    (void)c;
    loader_async = (struct request){.kind = K_ASYNC_READ, .sector = sector, .count = count, .buffer = buffer};
    return post(&loader_slot, &loader_async, 0);                          /* returns once queued; the loader polls */
}
static int proxy_poll(void *c)
{
    (void)c;
    int d;
    while (!(d=atomic_load_explicit(&loader_async.done,memory_order_acquire)))
        (void)ulTaskNotifyTakeIndexed(WAIT_INDEX,pdTRUE,portMAX_DELAY);
    return d;                                                              /* 1 done, -1 failed */
}
const struct os_large_device *os_large_device(void)
{
    if (!start()) return 0;
    proxy = (struct os_large_device){
        {NULL, SS_STACK_BIND(fat32_device.read, proxy_read), hw->sectors},
        {NULL, SS_STACK_BIND(fat32_async.submit, proxy_submit), SS_STACK_BIND(fat32_async.poll, proxy_poll)},
                                     hw->device->partition_first, hw->device->partition_sectors, hw->device->buffers, hw->device->buffer_sectors};
    return &proxy;
}
/* The card stays open for the writer; the loader's release only ends the term a loader read adds to a request's bound. */
void os_large_device_close(void) { atomic_store(&loader_done, 1); }

/* --- the writer's view -------------------------------------------------------------------------------------------- */
/* Each request is built on its caller's stack and held there until the owner finishes it (post waits), so a task whose
 * post is refused because the mailbox holds another task's request changes nothing of that request. */
static int writer_read(void *c, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)c;
    for (uint32_t done = 0; done < count;) {
        uint32_t n = count - done < hw->device->buffer_sectors ? count - done : hw->device->buffer_sectors;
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
static int writer_write(void *c, uint64_t sector, uint32_t count, const uint8_t *data)
{
    (void)c;
    if (!hw || !count || count > hw->device->buffer_sectors) return 0;            /* the service splits at its max_write_sectors */
    struct request r = {.kind = K_WRITE, .sector = sector, .count = count, .source = data};
    return post(&writer_slot, &r, 1);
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
/* Admit the writes: the runner-delivered bounds blob (the first input, kept unchanged), verified against the card. */
static int writes_enable(const uint8_t *blob, size_t bytes)
{
    if (!start()) return 0;
    const uint64_t backups = a733_storage_bounds_backup_sectors(blob, bytes);       /* the enable's count: its re-reads */
    struct request enable = {.kind = K_ENABLE, .count = backups > UINT32_MAX ? UINT32_MAX : (uint32_t)backups, .source = blob, .bytes = bytes};
    if (!post(&writer_slot, &enable, 1)) return 0;
    struct request unit = {.kind = K_UNIT};
    if (!post(&writer_slot, &unit, 1)) return 0;
    unit_sectors = unit.value;
    return 1;
}
static int reads_open(void)
{
    if (!start()) return 0;
    struct request unit = {.kind = K_UNIT};
    if (!post(&writer_slot, &unit, 1)) return 0;
    unit_sectors = unit.value;
    return 1;
}
/* Register the application's flush buffer so the FAT32 service flushes from it straight into the controller. */
static int write_region(uint8_t *base, size_t bytes)
{
    if (!start()) return 0;
    struct request r = {.kind = K_REGION, .buffer = base, .bytes = bytes};
    return post(&writer_slot, &r, 1);
}
/* The block device for the FAT32 write service; call after os_sd_writes_enable. */
static int writer_device(struct fwr_device *d)
{
    if (!hw || atomic_load(&ready) != 1) return 0;
    SS_STACK_TARGET(fwr_device.yield, 0);
    *d = (struct fwr_device){
        .context = NULL, .read = SS_STACK_BIND(fwr_device.read, writer_read),
        .write = SS_STACK_BIND(fwr_device.write, writer_write), .yield = NULL,
        .write_start = SS_STACK_BIND(fwr_device.write_start, writer_write_start),
        .write_status = SS_STACK_BIND(fwr_device.write_status, writer_write_status), .sectors = hw->sectors,
        .au_sectors = unit_sectors, .max_write_sectors = hw->device->buffer_sectors,
        .transaction = SS_STACK_BIND(fwr_device.transaction, writer_transaction),
        .write_classified = SS_STACK_BIND(fwr_device.write_classified, writer_classified),
    };
    return 1;
}

int os_sd_file_writable(void)
{
    return !!(atomic_load_explicit(&retirement, memory_order_acquire) >> 32);
}
int os_sd_release_file_region(void *base, size_t bytes)
{
    struct request r = { .kind = K_RELEASE_REGION, .buffer = base, .bytes = bytes };
    return post(&writer_slot, &r, 1);
}

/* --- the storage service (apps/os/storage.c, sd-file-region.h) ------------------------------------------------------- */
int os_sd_writes_enable(const void *bounds, size_t bytes) { return writes_enable(bounds, bytes); }
int os_sd_reads_open(void) { return reads_open(); }
int os_sd_file_region(void *base, size_t bytes) { return write_region(base, bytes); }
int os_sd_file_device(struct fwr_device *d) { return writer_device(d); }

/* --- the application kit (include/sunstone_storage.h) ------------------------------------------------------------------- */
/* In an image that links the storage service, its worker is the card's only user: the volume has one writer. */
extern int os_storage_start(void) __attribute__((weak));
int ss_storage_enable(const void *bounds, size_t bytes) { return !os_storage_start && writes_enable(bounds, bytes); }
int ss_storage_open_read(void) { return !os_storage_start && reads_open(); }
int ss_storage_region(void *base, size_t bytes) { return !os_storage_start && write_region(base, bytes); }
int ss_storage_device(struct fwr_device *d) { return !os_storage_start && writer_device(d); }
int ss_storage_close(void)
{
    if (!hw || os_storage_start) return 0;
    struct request r = {.kind = K_CLOSE};
    return post(&writer_slot, &r, 1);
}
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
    *out = !entry_seen ? 0 : (uint64_t)(entry_ttbr0 == os_space_kernel_ttbr ? 1 : 2) | (uint64_t)entry_tagged << 2;
    return 1;
}
int ss_storage_owner_stats(struct ss_storage_owner_stats *out)
{
    if (!out || atomic_load_explicit(&ready,memory_order_acquire)!=1) return 0;
    uint64_t now = sunstone_deadline_now_us();
    uint64_t slept = atomic_load(&idle_us) + SS_STACK_CALL(os_sd_hw.owner_sleep_us, hw->owner_sleep_us)();
    *out = (struct ss_storage_owner_stats){now - first_us, slept, atomic_load(&wake_count) + SS_STACK_CALL(os_sd_hw.owner_wakes, hw->owner_wakes)(),
                                                     0, atomic_load(&owner_core_mask), atomic_load(&caller_core_mask)};
    SS_STACK_CALL(os_sd_hw.irq_counts, hw->irq_counts)(out->irq_entries, &out->irq_stray, &out->irq_recheck);
    for (unsigned c = 0; c < 8; ++c) if (out->irq_entries[c]) out->irq_cores |= 1u << c;
    return 1;
}
