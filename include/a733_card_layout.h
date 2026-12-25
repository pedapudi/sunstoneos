#ifndef SUNSTONE_A733_CARD_LAYOUT_H
#define SUNSTONE_A733_CARD_LAYOUT_H
#include <stdint.h>

/* Sector numbers on the boot card. Use the larger of AU_SIZE and
 * UHS_AU_SIZE so changing the bus speed cannot change the boot map.
 * Up to 8 MiB the specified units double from 32 sectors. */
#define A733_CARD_WIDE_UNIT 16384u

static inline uint32_t a733_card_header(uint32_t unit, unsigned target)
{
    if (unit < 32 || unit > A733_CARD_WIDE_UNIT || (unit & (unit - 1))) return 0;
    switch (target) {
    case 0: return unit == A733_CARD_WIDE_UNIT ? 49152 : 8192;
    case 1: return 16384;
    case 2: return 32800;
    default: return 0;
    }
}

/* A monitor update ends at 20 MiB on both layouts. With 8 MiB units the
 * next unit holds A's header and the unit starting at 64 MiB overlaps FAT.
 * Divide the four intervening units equally between the slots. */
static inline int a733_card_payload_valid(uint32_t unit, unsigned target, uint64_t first, uint64_t sectors)
{
    const uint32_t header = a733_card_header(unit, target);
    if (!header || !sectors) return 0;
    uint32_t low = 40960, high = 139264;
    if (target == 2) {
        low = header + 1;
        high = 40960;
    } else if (unit == A733_CARD_WIDE_UNIT) {
        low = 65536 + target * 32768;
        high = low + 32768;
    }
    return first >= low && first < high && sectors <= high - first;
}
#endif
