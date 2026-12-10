#ifndef BT_UNIQUE_H
#define BT_UNIQUE_H
/* The host's duplicate filter for a scan (drivers/bluetooth/bt_unique.c). Core 5.4 Vol 6 Part B 4.4.3.5 calls a report
 * a duplicate when its advertiser's address and address type were already reported while scanning stays enabled. The
 * AIC8800D80's own filter forgets advertisers (docs/designs/bluetooth-bringup.md, stage 3), so a scan that asks for
 * unique reports keeps the advertisers it has delivered in a set that the caller supplies: an open-addressing table of
 * 8-byte entries, as many as the caller's memory holds. A full table records no new advertiser; bt_unique_add then
 * returns -1 and the caller delivers the report unfiltered, so no advertiser is lost. */
#include <stddef.h>
#include <stdint.h>
struct bt_unique {
    uint64_t *slots;
    size_t capacity, count;
};
/* Uses the 8-byte-aligned part of memory; capacity 0 when fewer than 8 bytes remain. */
void bt_unique_init(struct bt_unique *set, void *memory, size_t bytes);
/* 1: the advertiser is new and now recorded; 0: already recorded (a duplicate); -1: new, and the table is full. */
int bt_unique_add(struct bt_unique *set, uint8_t address_type, const uint8_t address[6]);
#endif
