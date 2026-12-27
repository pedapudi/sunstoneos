#ifndef SUNSTONE_A733_CARD_TRIAL_H
#define SUNSTONE_A733_CARD_TRIAL_H
#include "a733_storage_digest.h"

/* Stage 2 loads this sector. Confirmation changes only flags and the digest. */
#define SLOT_MAGIC UINT64_C(0x41533733534c4f54)
#define SLOT_VERSION 1u
#define SLOT_FLAG_AUTONOMOUS 1u
#define SLOT_FLAG_PENDING 2u
#define SLOT_EXTENTS 6u

struct slot_extent {
    uint64_t first_sector, bytes, load;
    uint32_t kind, reserved;
    uint8_t sha256[32];
};
struct slot_header {
    uint64_t magic;
    uint32_t version, slot;
    uint64_t generation, inverse_generation;
    uint32_t count, flags;
    uint64_t entry, reserved0[2];
    struct slot_extent extent[SLOT_EXTENTS];
    /* The image's a733_smp_build_id, which tools/boot-slots.py reads from the image's ELF. The image's EL3 admission
     * requires the contract to name it, so stage 2 copies it into the contract. */
    uint8_t build_id[32];
    uint8_t sha256[32]; /* SHA-256 of bytes 0..479. */
};
_Static_assert(sizeof(struct slot_extent) == 64, "slot extent ABI");
_Static_assert(offsetof(struct slot_header, extent) == 64, "slot header ABI");
_Static_assert(offsetof(struct slot_header, build_id) == 448, "slot header ABI");
_Static_assert(offsetof(struct slot_header, sha256) == 480, "slot header ABI");
_Static_assert(sizeof(struct slot_header) == 512, "slot header ABI");

/* Byte offset in the stage-2 report. A zero attempt means ordinary boot.
 * The CID and allocation unit are also available to the requesting OS. */
#define A733_STAGE2_TRIAL_OFFSET 400u
struct a733_card_trial {
    uint64_t attempt, unit;
    uint32_t cid[4];
    uint8_t candidate[32], fallback[32]; /* SHA-256 of header bytes 0..479. */
};

/* The clean reboot path has four RTC words free. GP3 and GP7 carry the
 * attempt, GP5 and GP6 this checksum, low word first in both pairs.
 * Bind the one-shot request to the card and image across reset. */
static inline uint64_t a733_card_trial_key(const uint32_t cid[4], unsigned slot,
                                            uint64_t generation, uint64_t attempt)
{
    const struct { uint32_t cid[4]; uint64_t slot, generation, attempt; } request =
        {{cid[0], cid[1], cid[2], cid[3]}, slot, generation, attempt};
    uint8_t digest[32];
    uint64_t key;
    storage_digest_bytes(&request, sizeof(request), digest);
    __builtin_memcpy(&key, digest, sizeof(key));
    return key;
}
#endif
