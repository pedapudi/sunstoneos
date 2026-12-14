/* Fixture for checks/usb-memory-alias.py: os_usb_memory_alias (platform/a733-smp-cached/memory.c) with its ledger,
 * application space, address translation and table operations supplied here. Every operation the binding makes is
 * logged, so the driver can see what a refusal left untouched and the order of a binding. */
#include <stdint.h>
#include "a733_usb_memory.h"
#include "aarch64_device_memory.h"
#include "app_region.h"
#include "umem.h"
#include "umem_cpu.h"

int os_usb_memory_alias(uint64_t parent_base, uint64_t parent_bytes);

const uint64_t fixture_parent_bytes = A733_USB_MEMORY_PARENT_BYTES;
/* Inputs, written by the driver before each call. The variants: 1 faults the translation at fixture_fault_va, 2 returns
 * another physical page, 3 the write-back attribute and 4 a non-shareable result. */
uint64_t fixture_extent_base, fixture_extent_bytes, fixture_fault_va;
unsigned fixture_present, fixture_owner, fixture_policy, fixture_space_active, fixture_variant;
/* The log: one {kind, address, value} triple per operation. */
enum { LOG_STORE = 1, LOG_DSB_ISH, LOG_ISB, LOG_TLBI, LOG_TRANSLATE };
uint64_t fixture_log[8192][3];
unsigned fixture_logged;

static void log_op(uint64_t kind, uint64_t address, uint64_t value)
{
    if (fixture_logged < sizeof(fixture_log) / sizeof(fixture_log[0])) {
        fixture_log[fixture_logged][0] = kind;
        fixture_log[fixture_logged][1] = address;
        fixture_log[fixture_logged][2] = value;
    }
    ++fixture_logged;
}

static struct umem ledger;
static struct app_space space;
struct umem *os_large_umem(void) { return &ledger; }
const struct app_space *os_large_space(void) { return fixture_space_active ? &space : 0; }

int umem_lookup(struct umem *u, uint64_t base, struct umem_buf *out)
{
    (void)u; (void)out;
    return fixture_present && base >= fixture_extent_base && base - fixture_extent_base < fixture_extent_bytes ? 0 : -1;
}

int umem_describe(const struct umem *u, const struct umem_buf *b, struct umem_extent *e, int *state)
{
    (void)u; (void)b; (void)state;
    e->base = fixture_extent_base;
    e->bytes = fixture_extent_bytes;
    e->owner = (uint16_t)fixture_owner;
    e->policy = (uint8_t)fixture_policy;
    e->access = 0;
    return 0;
}

/* The kernel's identity view of NC memory: physical equal to virtual, MAIR attribute 0x44, Inner Shareable. */
int aarch64_device_translate(uintptr_t va, int write, struct aarch64_translation *tr)
{
    log_op(LOG_TRANSLATE, va, (uint64_t)write);
    if (fixture_variant == 1 && va == fixture_fault_va) return 0;
    tr->physical = fixture_variant == 2 ? va ^ 0x1000u : va;
    tr->attributes = fixture_variant == 3 ? 0xffu : 0x44u;
    tr->shareability = fixture_variant == 4 ? 0u : 3u;
    return 1;
}

static void store(void *ctx, uint64_t *entry, uint64_t value) { (void)ctx; log_op(LOG_STORE, (uintptr_t)entry, value); }
static void dsb_ish(void *ctx) { (void)ctx; log_op(LOG_DSB_ISH, 0, 0); }
static void isb(void *ctx) { (void)ctx; log_op(LOG_ISB, 0, 0); }
static void tlbi_va_all_asids(void *ctx, uint64_t va) { (void)ctx; log_op(LOG_TLBI, va, 0); }
static int dc_civac(void *ctx, uint64_t va, uint64_t bytes) { (void)ctx; (void)va; (void)bytes; return -1; }
static void tlbi_asid(void *ctx, uint16_t asid) { (void)ctx; (void)asid; }
const struct umem_cpu_ops umem_cpu_el1 = {0, store, dsb_ish, isb, tlbi_va_all_asids, dc_civac, tlbi_asid};
