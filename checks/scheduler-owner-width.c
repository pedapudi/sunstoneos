/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../kernel/scheduler/owner.h"
#include <assert.h>

enum { SLOTS = 4096, SHIFT = 12, WORDS = SLOTS / 64 };
_Atomic unsigned ss_owner_slots = SLOTS;
unsigned ss_owner_slot_shift = SHIFT;
static struct ss_owner owner;
static struct ss_owner_wide_outbox outbox[SS_OWNER_SOURCES];
static _Atomic uint64_t spill[SS_OWNER_PRIORITIES][WORDS];
static uint64_t detached[SS_OWNER_PRIORITIES][WORDS];
static unsigned visits;

static void inspect(void *unused, unsigned slot, unsigned priority)
{
    (void)unused;
    if (!visits) assert(slot == SLOTS-1 && priority == SS_OWNER_PRIORITIES-1);
    else assert(slot == SLOTS-2 && priority == SS_OWNER_PRIORITIES-2);
    ++visits;
}

int main(void)
{
    assert(SLOTS > SS_OWNER_SHORT_SLOTS);
    ss_owner_init(&owner, 0, NULL);
    owner.wide_outbox = outbox;
    for (unsigned p = 0; p < SS_OWNER_PRIORITIES; ++p) {
        owner.spill[p] = spill[p];
        owner.detached[p] = detached[p];
    }
    ss_owner_publish(&owner, 1, SLOTS-2, SS_OWNER_PRIORITIES-2);
    ss_owner_publish(&owner, 2, SLOTS-1, SS_OWNER_PRIORITIES-1);
    assert(ss_owner_slot_pending(&owner, SLOTS-1));
    assert(ss_owner_pending_top(&owner) == SS_OWNER_PRIORITIES-1);
    assert(ss_owner_drain(&owner, inspect, NULL) == 2 && visits == 2);
    assert(!ss_owner_has_pending(&owner));
    for (unsigned n = 0; n < SS_OWNER_RING; ++n)
        ss_owner_publish(&owner, 1, SLOTS-2, SS_OWNER_PRIORITIES-2);
    ss_owner_publish(&owner, 1, SLOTS-1, SS_OWNER_PRIORITIES-1);
    visits = 0;
    assert(ss_owner_pending_top(&owner) == SS_OWNER_PRIORITIES-1);
    assert(ss_owner_drain(&owner, inspect, NULL) == 2 && visits == 2);
    return 0;
}
