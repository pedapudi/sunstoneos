"""Build a modeled read-only SD backup probe report for host plan checks."""
import importlib.util
from pathlib import Path
import struct

spec = importlib.util.spec_from_file_location(
    'sd_status_probe', Path(__file__).resolve().parents[1] / 'apps/sd-backup-probe/input.py')
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)


def backup_status(card, au_code, au_sectors, *, uhs_code=0, uhs_sectors=None):
    o = probe.OFFSET
    report = bytearray(o['sector'])
    struct.pack_into('<2Q', report, 0, probe.REPORT_MAGIC, 2)
    struct.pack_into('<4Q', report, o['cid'], *card['cid'])
    struct.pack_into('<Q', report, o['sectors'], card['sectors'])
    struct.pack_into('<Q', report, o['clock_off'], 1)
    struct.pack_into('<3Q', report, o['status_result'], 1, au_sectors,
                     uhs_sectors if uhs_sectors is not None else au_sectors)
    report[o['sd_status'] + 10] = au_code << 4
    report[o['sd_status'] + 14] = uhs_code
    return bytes(report)
