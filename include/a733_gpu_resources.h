#ifndef SUNSTONE_A733_GPU_RESOURCES_H
#define SUNSTONE_A733_GPU_RESOURCES_H
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "a733_gpu_power.h"
#include "a733_range.h"

#define A733_GPU_RESOURCE_CLIENTS 16u
#define A733_GPU_RESOURCE_GUARDS 16u
#define A733_GPU_RESOURCE_OSC       (1u << 0)
#define A733_GPU_RESOURCE_PARENT    (1u << 1)
#define A733_GPU_RESOURCE_RAIL      (1u << 2)
#define A733_GPU_RESOURCE_PCK       (1u << 3)
#define A733_GPU_RESOURCE_AHB       (1u << 4)
#define A733_GPU_RESOURCE_MBUS      (1u << 5)
#define A733_GPU_RESOURCE_LOCAL     (1u << 6)
#define A733_GPU_RESOURCE_ALL       127u
/* NPU AHB/MBUS master gates; separate from the GPU AHB/MBUS bits. */
#define A733_GPU_RESOURCE_NPU_FABRIC (1u << 7)
#define A733_GPU_RESOURCE_SUPPORTED (A733_GPU_RESOURCE_ALL | A733_GPU_RESOURCE_NPU_FABRIC)
/* The GPU controller's LOCAL set: its core runs from PLL_GPU0 under the LOCAL
 * lease, so it holds no PERI0 parent (docs/designs/gpu-vendor-default.md).
 * PARENT stays for the NPU and other PERI0 users. */
#define A733_GPU_RESOURCE_GPU       (A733_GPU_RESOURCE_ALL & ~A733_GPU_RESOURCE_PARENT)

enum a733_gpu_resource_result { A733_GPU_RESOURCE_OK, A733_GPU_RESOURCE_INVALID,
    A733_GPU_RESOURCE_BUSY, A733_GPU_RESOURCE_FAULT };
enum a733_gpu_resource_error { A733_GPU_RESOURCE_NO_ERROR, A733_GPU_RESOURCE_IO,
    A733_GPU_RESOURCE_CLOCK, A733_GPU_RESOURCE_TIMEOUT, A733_GPU_RESOURCE_OSCILLATOR,
    A733_GPU_RESOURCE_PLL, A733_GPU_RESOURCE_SUPPLY, A733_GPU_RESOURCE_GATE,
    A733_GPU_RESOURCE_LIVE };
enum a733_gpu_resource_mode { A733_GPU_RESOURCE_FREE, A733_GPU_RESOURCE_STABLE,
    A733_GPU_RESOURCE_CHANGE, A733_GPU_RESOURCE_RETAINED };
struct a733_gpu_resource_rail { uint8_t page_before, chip, revision, enable, voltage, page_after; };
/* All callbacks are bounded and serialized by the manager. They return 1 for
 * success; failure can have effects. now uses monotonic microseconds. read32
 * performs one ordered access. update32 atomically ORs bits into a register
 * under the platform's shared register lock, requires all required bits already
 * set in the same critical section, completes the write, and preserves
 * unrelated bits. It receives the absolute operation deadline for lock waiting.
 * rail reads AXP8191 address 0x36, registers ff/0e/0f/10/15/ff in that order,
 * holding the common PMIC/I2C lock for the entire snapshot. No PMIC data writes.
 * Changes to shared resources require a CHANGE lease. A stable LOCAL lease
 * grants exclusive GPU-local clock/reset, PLL_GPU0 (CCU 0x0e0, used by no
 * other device) and CORE6 control, with TOP5 reached
 * only through the shared power-domain owner's row. All clock-register
 * writers must use the same platform register lock, including unrelated fields.
 */
struct a733_gpu_resource_ops {
    int (*now)(void *, uint64_t *);
    int (*read32)(void *, uintptr_t, uint32_t *);
    int (*update32)(void *, uintptr_t, uint32_t required, uint32_t set, uint64_t deadline);
    int (*rail)(void *, struct a733_gpu_resource_rail *, uint64_t deadline);
};
struct a733_gpu_resource_lease {
    uint64_t token;
    uint32_t mask;
    enum a733_gpu_resource_mode mode;
};
struct a733_gpu_resource_client {
    unsigned id;
    struct a733_gpu_resource_lease lease;
};
struct a733_gpu_rail_guard {
    struct a733_gpu_resource_lease lease;
    unsigned client;
};
struct a733_gpu_resource_manager {
    struct a733_gpu_resource_ops ops;
    void *context;
    atomic_uint busy;
    uint64_t next_token, last_now, deadline, client_index_mask;
    struct a733_gpu_resource_client *clients;
    size_t client_count;
    struct a733_gpu_resource_lease leases[A733_GPU_RESOURCE_CLIENTS];
    struct a733_gpu_resource_lease guards[A733_GPU_RESOURCE_GUARDS];
    enum a733_gpu_resource_error error;
    uint32_t initialized, failed, stage, last_value;
    struct a733_gpu_resource_rail rail;
};
/* The initialized manager owns its embedded storage and its declared client array. */
static inline int a733_gpu_resources_storage_disjoint(const struct a733_gpu_resource_manager *m,
    const void *p,size_t bytes)
{
    return a733_ranges_disjoint(m,sizeof(*m),p,bytes) &&
        (!m->clients || (m->client_count<=SIZE_MAX/sizeof(*m->clients) &&
            a733_ranges_disjoint(m->clients,m->client_count*sizeof(*m->clients),p,bytes)));
}
/* Initialize zeroed storage once, before concurrent access. Context and callback
 * storage must remain stable; ops must not overlap manager. One manager controls
 * these resources globally. Client IDs are trusted privileged registrations.
 */
/* Compatibility constructor for callers with an implicit registration of IDs 0–15. */
int a733_gpu_resources_init(struct a733_gpu_resource_manager *,
                           const struct a733_gpu_resource_ops *, void *);
/* Declare distinct ordinary IDs and supply one zeroed lease record per ID.
 * Keep the array pinned and its IDs immutable for the manager lifetime. */
int a733_gpu_resources_init_clients(struct a733_gpu_resource_manager *,
    const struct a733_gpu_resource_ops *, void *, struct a733_gpu_resource_client *, size_t);
/* The returned address identifies a registered client. Read lease contents
 * only under the manager lock or before concurrent use. */
const struct a733_gpu_resource_lease *a733_gpu_resources_client(
    const struct a733_gpu_resource_manager *, unsigned);
/* Construction-time check, before concurrent use. */
int a733_gpu_resources_empty(const struct a733_gpu_resource_manager *);
/* Reserve requested resources, adding oscillator dependencies. LOCAL requires
 * ALL or A733_GPU_RESOURCE_GPU and is exclusive. Other stable leases may share
 * matching resources. Verify inherited clocks/rail and enable requested
 * PCK/AHB/MBUS gates, including the NPU pair under NPU_FABRIC. A requested parent must already be integer-mode
 * 400 MHz, and a requested rail DCDC4 enabled at the GPU
 * operating point's 960 mV (a733_gpu_opp.h), which the GPU platform sets.
 * Only LOCAL ownership permits enabling GPU bus gates; shared requests may
 * adopt them when already enabled. PCK can be enabled by a shared lease.
 * This function neither retunes PLLs nor programs voltage. On admission, token
 * is written before I/O. Failure retains that lease and disables manager I/O.
 * INVALID/BUSY do not modify outputs. ready is written only on success.
 * Output objects must be disjoint from each other and manager storage.
 * Calls are task-only; BUSY is a nonblocking refusal, suitable for queue retry.
 */
enum a733_gpu_resource_result a733_gpu_resources_acquire(
    struct a733_gpu_resource_manager *, unsigned client, uint32_t mask,
    uint64_t deadline, uint64_t *token, struct a733_gpu_power_resources *ready);
/* Reserve an exclusive change guard only when no other lease intersects the
 * requested mask. No hardware operation is performed. This authorizes no
 * particular voltage/PLL sequence; the caller must implement and qualify it.
 * Release with success=0 after any uncertain external mutation to retain all
 * leases and disable subsequent manager I/O.
 */
enum a733_gpu_resource_result a733_gpu_resources_change(
    struct a733_gpu_resource_manager *, unsigned client, uint32_t mask, uint64_t *token);
enum a733_gpu_resource_result a733_gpu_resources_change_end(
    struct a733_gpu_resource_manager *, unsigned client, uint64_t token, int success);
/* Release a stable lease. LOCAL release verifies external reset asserted,
 * local clocks off, PLL_GPU0 disabled, GPU_TOP status zero and exact static
 * CORE6 policy/status zero before dropping ownership. The shared PCK clock stays held until then.
 * Shared gate enablement persists for the resource manager's OS lifetime,
 * preserving inherited gates, the critical AHB/MBUS gates, and the PCK provider.
 * No release disables a PLL/oscillator/rail, changes a PMIC register, or frees
 * GPU backing. Failed leases require independent recovery, not API retries.
 */
enum a733_gpu_resource_result a733_gpu_resources_release(
    struct a733_gpu_resource_manager *, unsigned client, uint64_t token, uint64_t deadline);
/* Read-only exact lease observation under the manager's nonblocking lock.
 * Requires a healthy manager and the specified live stable lease, including
 * client, token, mask and mode. BUSY leaves ownership unresolved. No clock
 * sample, hardware operation, state mutation or release occurs. */
enum a733_gpu_resource_result a733_gpu_resources_status(
    struct a733_gpu_resource_manager *, unsigned client, const struct a733_gpu_resource_lease *);
/* Metadata-only bridge for the common rail ledger. Allocate one free manager
 * bridge record with RAIL STABLE or CHANGE ownership. The bridge has a
 * separate token namespace and storage from ordinary clients. Existing GPU acquisitions/change
 * guards conflict normally. No clock sample, I2C/MMIO, gate enable, voltage
 * proof or power readiness occurs. The ledger owns the private returned guard.
 * Status/end authenticate client, token, mask and mode plus bridge provenance.
 * Legacy release/change_end cannot release a bridge. end requires independently
 * established quiescence; it only removes metadata. Guard storage and manager
 * must be disjoint. All operations are nonblocking and preserve refusal output.
 */
enum a733_gpu_resource_result a733_gpu_rail_guard_acquire(
    struct a733_gpu_resource_manager *, int change, struct a733_gpu_rail_guard *);
enum a733_gpu_resource_result a733_gpu_rail_guard_status(
    struct a733_gpu_resource_manager *, const struct a733_gpu_rail_guard *);
enum a733_gpu_resource_result a733_gpu_rail_guard_end(
    struct a733_gpu_resource_manager *, const struct a733_gpu_rail_guard *);
#endif
