#ifndef SUNSTONE_PVR_FW_HEAP_H
#define SUNSTONE_PVR_FW_HEAP_H
#include "pvr_mips.h"
#include "umem.h"

enum pvr_fw_object_kind { PVR_FW_OBJECT_CONTEXT, PVR_FW_OBJECT_FREELIST, PVR_FW_OBJECT_DATA, PVR_FW_OBJECT_COMPUTE };

/* The worker owns this record separately from the firmware-visible bytes.
 * Keep it at a stable address until flushed() releases the backing and clears
 * the record. owner identifies the host context that handles firmware events. */
struct pvr_fw_object {
    struct pvr_fw_object *next;
    struct umem_buf buffer;
    void *cpu, *owner;
    size_t bytes;
    uint32_t address, id;
    enum pvr_fw_object_kind kind;
    unsigned retiring;
};

struct pvr_fw_heap {
    struct umem *ledger;
    const struct pvr_mips_buffer *table;
    struct pvr_fw_object *objects;
    uint32_t last_id;
    unsigned first_dirty, end_dirty, publishing, failed;
};

/* Single GPU-service worker, after OPEN has installed the boot mappings.
 * table is its private WB MIPS page table, already qualified at firmware
 * preparation. Only the host writes it. Start from a zeroed heap at boot. */
int pvr_fw_heap_init(struct pvr_fw_heap *, struct umem *, const struct pvr_mips_buffer *table);

/* Allocate a kernel-owned, zeroed NC buffer, rounded to MIPS pages; register
 * the mapping with the ledger. Its firmware address is usable after publish,
 * the service's full MMU flush, and flushed. A refused allocation leaves no
 * mapping and holds no memory. The supplied host record must start zeroed. */
int pvr_fw_heap_alloc(struct pvr_fw_heap *, struct pvr_fw_object *, enum pvr_fw_object_kind,
                      void *owner, size_t bytes);
struct pvr_fw_object *pvr_fw_heap_find(struct pvr_fw_heap *, enum pvr_fw_object_kind, uint32_t id);

/* After the firmware has acknowledged every required CLEANUP (or before
 * the object was ever submitted), mark it for unmapping. publish clears the
 * entries and cleans modified table lines. While a flush is in flight all
 * table edits are refused. After the flush following that publication
 * completes, flushed drops the ledger mappings and frees retired objects.
 * A failed publication, flush, or release retains the remaining backing. */
int pvr_fw_heap_unmap(struct pvr_fw_heap *, struct pvr_fw_object *);
int pvr_fw_heap_publish(struct pvr_fw_heap *);
int pvr_fw_heap_flushed(struct pvr_fw_heap *);

/* After a verified firmware STOP and platform OFF, all translations and
 * references can be discarded. Rebuild the boot table before starting the
 * firmware again. The next allocation continues the ID sequence. */
int pvr_fw_heap_reset_stopped(struct pvr_fw_heap *);

#endif
