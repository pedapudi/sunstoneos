#!/usr/bin/env python3
"""Pack ESP flash regions into one package for the esp-flash application.

A package holds any set of (offset, image) regions: a bootloader, a partition table, an application, data partitions or a
single merged binary. Each region is written byte for byte; nothing in an image is rewritten. The package also names the
chip it is for, optionally the MAC of the one device it may be written to, and an optional console check that the
application runs after the reset into the new firmware.

  package.py OUT --region 0x0=bootloader.bin --region 0x8000=partition-table.bin --region 0x10000=app.bin --chip esp32s3
  package.py OUT --identify --chip esp32s3          # writes nothing: connect, identify the chip, reset it
  package.py OUT --flash-args BUILD/flash_args --region 0xd0000=model.bin --chip esp32s3 \\
      --console-ms 8000 --send VER --expect "OK VER"

--flash-args reads the (offset, file) pairs of an ESP-IDF build (BUILD/flash_args); the flash mode, frequency and size
options in it are ignored, because ESP-IDF already writes those values into the image headers it builds and the flasher
writes the files unchanged.

Layout (little-endian; apps/esp-flash/espflash_package.c parses it and README.md documents it):
  header   64 bytes  magic "ESPF", version, region count, total bytes, chip name, MAC, flags, console block, console_ms,
                     interrupt_after
  regions  48 bytes each: offset, size, stored bytes, data offset, encoding, block, inflate_max, MD5
  data     each region's stored bytes, 4-byte aligned
  console  text lines: "> CMD" is sent with a trailing newline, "~ MS" waits, "! reset" resets the chip into its
           firmware again, "? TEXT" must appear in the output

size is the number of bytes written to flash: the image padded with 0xFF to a multiple of 4 bytes (the loader's word
size; esptool pads the same way), and the MD5 is that of those size bytes. A region is stored raw (encoding 0) or as one
zlib stream (encoding 1), which the flasher stub inflates on the chip. For a zlib region, block is the stored bytes sent
per data command (the stub's 16 KiB write block, esptool's FLASH_WRITE_SIZE); a raw region has block 0 and the device
uses the block size of the loader that runs. inflate_max is the most flash bytes any one stored block
expands to; the application derives each block's timeout from it as esptool does from each block's inflated size
(esptool cmds.py _get_flash_defl_block_timeout).

--interrupt-after BYTES is fault injection for qualification: the application stops writing once it has read BYTES
stored bytes, resets the chip into its partly written flash and reports the write stage as failed. A later run of a
normal package must then complete; that shows a write cut off part-way leaves the chip recoverable.

--unchecked skips the layout checks below so that host tests can build packages the device must refuse; the device
repeats every check itself.
"""
import argparse
import hashlib
from pathlib import Path
import shlex
import struct
import sys
import zlib

MAGIC = b'ESPF'
VERSION = 1
HEADER = struct.Struct('<4sHHI16s6sHIIII12x')
REGION = struct.Struct('<IIIIHHII16s4x')
assert HEADER.size == 64 and REGION.size == 48
RAW, ZLIB = 0, 1
FLAG_MAC = 1
FLAG_STAY = 2   # leave the chip in its loader: no reset into the firmware, no console check
SECTOR = 4096          # flash erase granularity: an erase reaches the end of the sector it starts in
STUB_BLOCK = 0x4000    # esptool FLASH_WRITE_SIZE for the stub, which inflates zlib regions


def pad4(data):
    return data + b'\xff' * (-len(data) % 4)


def zlib_region(data, block):
    """One zlib stream at level 9 (esptool's choice), cut into blocks; inflate_max is the largest output one block
    yields when the blocks are inflated in order."""
    stored = zlib.compress(data, 9)
    inflater = zlib.decompressobj()
    inflate_max = 0
    for start in range(0, len(stored), block):
        inflate_max = max(inflate_max, len(inflater.decompress(stored[start:start + block])))
    if inflater.unused_data or not inflater.eof:
        raise SystemExit('package.py: zlib stream did not end at the last block')
    return stored, inflate_max


def parse_region(text):
    offset, _, path = text.partition('=')
    if not path:
        raise argparse.ArgumentTypeError(f'{text}: expected OFFSET=FILE')
    return int(offset, 0), Path(path)


def flash_args(path):
    words = shlex.split(Path(path).read_text())
    pairs, i = [], 0
    while i < len(words):
        if words[i].startswith('--'):
            i += 2
            continue
        pairs.append((int(words[i], 0), Path(path).parent / words[i + 1]))
        i += 2
    return pairs


def check(regions):
    """The layout rules the device also enforces (espflash.c validate): sector-aligned offsets, and no region's erase
    span (rounded up to whole sectors) reaching into the next region."""
    ordered = sorted(regions, key=lambda r: r[0])
    for offset, size, name in ordered:
        if offset % SECTOR:
            raise SystemExit(f'package.py: {name} at {offset:#x} is not sector aligned ({SECTOR:#x})')
        if not size:
            raise SystemExit(f'package.py: {name} is empty')
    for (a, size, name), (b, _, other) in zip(ordered, ordered[1:]):
        if a + -(-size // SECTOR) * SECTOR > b:
            raise SystemExit(f'package.py: {name} at {a:#x} ({size} bytes) overlaps {other} at {b:#x}')


def build(pairs, chip='', mac=None, compress=True, console=b'', console_ms=0, unchecked=False, interrupt_after=0,
          stay=False):
    images = []
    for offset, path in pairs:
        data = pad4(Path(path).read_bytes())
        images.append((offset, data, str(path)))
    if not unchecked:
        check([(o, len(d), n) for o, d, n in images])
    entries, blobs = [], []
    cursor = HEADER.size + REGION.size * len(images)
    for offset, data, _ in images:
        if compress:
            stored, inflate_max = zlib_region(data, STUB_BLOCK)
            encoding, block = ZLIB, STUB_BLOCK
        else:
            stored, inflate_max, encoding, block = data, 0, RAW, 0
        cursor += -cursor % 4
        entries.append(REGION.pack(offset, len(data), len(stored), cursor, encoding, 0, block, inflate_max,
                                   hashlib.md5(data).digest()))
        blobs.append((cursor, stored))
        cursor += len(stored)
    console_offset = cursor if console else 0
    total = cursor + len(console)
    out = bytearray(total)
    out[:HEADER.size] = HEADER.pack(MAGIC, VERSION, len(images), total, chip.encode().ljust(16, b'\0')[:16],
                                    bytes(mac or bytes(6)), (FLAG_MAC if mac else 0) | (FLAG_STAY if stay else 0), console_offset, len(console),
                                    console_ms, interrupt_after)
    for i, entry in enumerate(entries):
        out[HEADER.size + i * REGION.size:HEADER.size + (i + 1) * REGION.size] = entry
    for where, stored in blobs:
        out[where:where + len(stored)] = stored
    out[cursor:] = console
    return bytes(out)


def describe(package):
    magic, version, count, total, chip, mac, flags, _, console_bytes, console_ms, interrupt_after = HEADER.unpack_from(package)
    rows = []
    for i in range(count):
        offset, size, stored, _, encoding, _, block, inflate_max, md5 = REGION.unpack_from(
            package, HEADER.size + i * REGION.size)
        rows.append(dict(offset=offset, size=size, stored=stored, encoding=encoding, block=block,
                         inflate_max=inflate_max, md5=md5.hex()))
    return dict(chip=chip.rstrip(b'\0').decode(), mac=mac.hex() if flags & FLAG_MAC else None, stay=bool(flags & FLAG_STAY), total=total,
                console_bytes=console_bytes, console_ms=console_ms, interrupt_after=interrupt_after, regions=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('output', type=Path)
    parser.add_argument('--region', action='append', type=parse_region, default=[], metavar='OFFSET=FILE')
    parser.add_argument('--flash-args', action='append', default=[], metavar='FILE',
                        help='the (offset, file) pairs of an ESP-IDF build directory')
    parser.add_argument('--chip', default='', help='chip the package is for, for example esp32s3 (empty: any)')
    parser.add_argument('--mac', help='write only to the device with this MAC (12 hex digits)')
    parser.add_argument('--raw', action='store_true', help='store regions uncompressed')
    parser.add_argument('--console-ms', type=int, default=0, help='capture the console this long after the reset')
    parser.add_argument('--send', action='append', default=[],
                        help='console command sent after the reset; "~MS" waits MS milliseconds instead, "!reset" '
                             'resets the chip into its firmware again')
    parser.add_argument('--expect', action='append', default=[], help='text the captured console output must hold')
    parser.add_argument('--identify', action='store_true', help='a package without regions: identify the chip only')
    parser.add_argument('--interrupt-after', type=int, default=0, metavar='BYTES',
                        help='fault injection: stop after BYTES stored bytes and reset the chip (qualification only)')
    parser.add_argument('--stay-in-loader', action='store_true',
                        help='leave the chip in its loader after writing: no reset into the firmware, no console check')
    parser.add_argument('--unchecked', action='store_true', help='skip the layout checks (host tests only)')
    args = parser.parse_args()
    pairs = [p for f in args.flash_args for p in flash_args(f)] + args.region
    if not pairs and not args.identify:
        raise SystemExit('package.py: no regions (--identify packs none: connect, identify the chip, reset)')
    mac = bytes.fromhex(args.mac) if args.mac else None
    if mac is not None and len(mac) != 6:
        raise SystemExit('package.py: --mac takes 12 hex digits')
    console = ''.join([f'{c[0]} {c[1:]}\n' if c[:1] in ('~', '!') else f'> {c}\n' for c in args.send] +
                      [f'? {e}\n' for e in args.expect]).encode()
    package = build(pairs, args.chip, mac, not args.raw, console, args.console_ms, args.unchecked, args.interrupt_after,
                    args.stay_in_loader)
    args.output.write_bytes(package)
    for row in describe(package)['regions']:
        print(f"{row['offset']:#09x} size {row['size']} stored {row['stored']} md5 {row['md5']}", file=sys.stderr)


if __name__ == '__main__':
    main()
