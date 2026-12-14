"""The MBUS word and rate that a fabric record names.

Every EL3 entry restores MBUS from the boot ROM's 400 MHz (0x84000000,
PERI0_400M) to boot0's 600 MHz (0x81000000, PERI0_600M undivided)
(include/a733_el3_mbus.h, docs/designs/mbus-restore.md). A driver that
compares the live bus fabric with a record it was given refuses a record that
names the ROM's word and rate, so the producers of such records pass their
fabric record through fabric(): the ROM's word and rate become boot0's; any other
record is returned unchanged, because the restore leaves any other register
value alone and software-only fixtures model their own fabric.
"""

WORD, HZ = 0x81000000, 600000000
ROM_WORD, ROM_HZ = 0x84000000, 400000000


def fabric(words, rates):
    """The AHB, NSI and MBUS words and rates as the restored image finds them."""
    words, rates = list(words), list(rates)
    if len(words) != 3 or len(rates) != 3:
        raise ValueError('A fabric record has three words and three rates.')
    if (words[2], rates[2]) == (ROM_WORD, ROM_HZ):
        words[2], rates[2] = WORD, HZ
    return words, rates
