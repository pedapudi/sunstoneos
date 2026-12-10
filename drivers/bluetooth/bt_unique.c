/* The host's duplicate filter for a scan (include/bt_unique.h). An entry is the advertiser's address type and address
 * packed into 56 bits plus one, so that 0 marks a free slot. Lookup is linear probing from a multiplicative hash; the
 * table fills to its last slot, since every lookup ends at a match, a free slot, or after capacity probes. */
#include "bt_unique.h"

void bt_unique_init(struct bt_unique *set, void *memory, size_t bytes)
{
    const uintptr_t start = ((uintptr_t)memory + 7u) & ~(uintptr_t)7u;
    const size_t skip = memory ? (size_t)(start - (uintptr_t)memory) : bytes;
    set->slots = (uint64_t *)start;
    set->capacity = bytes > skip ? (bytes - skip) / 8u : 0;
    set->count = 0;
    for (size_t i = 0; i < set->capacity; ++i) set->slots[i] = 0;
}

int bt_unique_add(struct bt_unique *set, uint8_t address_type, const uint8_t address[6])
{
    uint64_t key = address_type;
    for (unsigned i = 0; i < 6; ++i) key = key << 8 | address[5 - i];
    ++key;
    if (!set->capacity) return -1;
    /* Fibonacci hashing scaled to the capacity: the high 64 bits of the product pick a slot below capacity. */
    size_t at = (size_t)(((unsigned __int128)(key * 0x9e3779b97f4a7c15u) * set->capacity) >> 64);
    for (size_t probes = 0; probes < set->capacity; ++probes) {
        if (set->slots[at] == key) return 0;
        if (!set->slots[at]) {
            set->slots[at] = key;
            ++set->count;
            return 1;
        }
        if (++at == set->capacity) at = 0;
    }
    return -1;
}
