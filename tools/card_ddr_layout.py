"""Sector layout and policy defaults shared by the DRAM training record and its boot0 helper."""

SECTOR = 512
RECORD_HEADER_BYTES = 128
RECORD_LIMIT = 0x6000
HELPER_FIRST = 64
HELPER_LIMIT = 0x8000
RECORD_SECTORS = 1 + (RECORD_LIMIT - RECORD_HEADER_BYTES + SECTOR - 1) // SECTOR
PAIRED_SECTORS = HELPER_FIRST + (HELPER_LIMIT + SECTOR - 1) // SECTOR

COUNTER_HZ = 24_000_000
# Four-second shared PIO deadline (96,000,000 ticks at 24 MHz): a worst-case
# read that falls back to full 4-P-state training (5.1 s median, plus ~1.4 s
# ROM/boot0/TOC1 overhead = 10.5 s) stays 5.5 s below the gate's 16 s WDT0,
# while allowing 17.7 ms/sector across the 226-sector format cap (21x the
# 0.821 ms single-sector mbr_read recorded on the board).
DEFAULT_IO_BUDGET_TICKS = 96_000_000
MAX_IO_BUDGET_TICKS = 144_000_000

# Temperature admission band around the capture temperature (in mC).
# Basis: not yet measured (no cold-soak or hot-soak LPDDR5 captures exist).
# +/-15 C covers room-temperature variation and warm restarts after load while
# excluding cold/hot soak extremes until multi-temperature captures set a
# measured bound.
DEFAULT_TEMP_BAND_MC = 15_000
MAX_TEMP_BAND_MC = 50_000
TEMP_MIN_MC = -40_000
TEMP_MAX_MC = 110_000
TEMP_UNKNOWN_MC = -2147483648
TEMP_BAND_BASIS = 'not yet measured'

# 20 + 20 + 4 + 4 MiB layout inside [40960, 139264) (twelve 4 MiB SD AUs):
# keeps MBR and the FAT32 partition at sector 139,264 untouched, separates
# paired training records A and B into their own 4 MiB AUs, and fits the
# largest current OS image (mimus, 10.01 MiB flattened) with ~2x headroom.
CARD_ALLOCATION_DEFAULT = {
    'slot_a': '40960:40960',
    'slot_b': '81920:40960',
    'training_record_a': '122880:8192',
    'training_record_b': '131072:8192',
}
