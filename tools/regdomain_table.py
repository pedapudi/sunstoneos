#!/usr/bin/env python3
"""The per-country table of channels that may initiate radiation (apps/os/regdomain-table.h), from the wireless
regulatory database.

Why: a station that listens only (NO_IR on every channel, docs/radio-wifi.md) waits out each channel's passive dwell, which
is most of a full scan. Once a locale whose territory is listed is set (apps/os/os-locale.h) the board may send probe requests on a channel that
territory's rules let a device initiate on. The territory selects the radio rules, so it must be where the board is. The rules are the database's, not ours: this tool reads the binary form of wireless-regdb
(regulatory.db, the format net/wireless/reg.c reads: header "RGDB" version 20, countries of two letters and a 16-bit
pointer in words, collections of rule pointers, rules of flags, maximum EIRP in mBm and the band in kHz) and writes only
what the board needs.

A channel of the scan catalogue (tools/radio_scan_prepare.py channels) may initiate in a country when the whole 20 MHz
channel lies in rules that are all of:
  - not NO_IR (the rule does not forbid initiating),
  - not DFS (radar detection is required; the radio stays passive there however the country allows it),
  - not NO_OUTDOOR (the board does not know it is indoors), and not NO_OFDM (the station sends OFDM),
  - of a width limit of 20 MHz or more, and an EIRP limit at or above the catalogue's power for the channel. The
    catalogue's power is a conducted figure; the EIRP also holds the antenna's gain, so the
    comparison assumes an antenna of 0 dBi. That is an assumption, not a measurement: the board's antenna gain is not known
    here, and no margin is added. A higher gain radiates above the figure compared.
Anything else stays NO_IR. A territory the table lacks, or a locale without one, leaves the board listening only.

    tools/regdomain_table.py --db ~/.cache/sunstoneos/sources/wireless-regdb-2026.05.30/regulatory.db --release 2026.05.30 \
        --output apps/os/regdomain-table.h
    tools/regdomain_table.py --db ... --check apps/os/regdomain-table.h     # exit 1 when the table is out of date
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import radio_scan_prepare as scan

FLAG_NO_OFDM, FLAG_NO_OUTDOOR, FLAG_DFS, FLAG_NO_IR, FLAG_AUTO_BW = 1, 2, 4, 8, 16
MAGIC, VERSION = b'RGDB', 20
CHANNEL_KHZ = 20000

NOTICE = """/* Copyright (c) 2008 Luis R. Rodriguez <mcgrof@gmail.com>
 * Copyright (c) 2008 Johannes Berg <johannes@sipsolutions.net>
 * Copyright (c) 2008 Michael Green <Michael.Green@Atheros.com>
 *
 * Permission to use, copy, modify, and/or distribute this software for any purpose with or without fee is hereby
 * granted, provided that the above copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN
 * AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE. */
"""


def parse(data):
    """{country: [(start_khz, end_khz, max_bw_khz, max_eirp_dbm, flags)]} of the binary database."""
    if data[:4] != MAGIC or struct.unpack('>I', data[4:8])[0] != VERSION:
        raise ValueError('not a version %d wireless regulatory database' % VERSION)
    countries, at = {}, 8
    while True:
        pointer = struct.unpack('>H', data[at + 2:at + 4])[0]
        if not pointer:
            break
        code = data[at:at + 2].decode('ascii')
        if code in countries:
            raise ValueError('country %s twice' % code)
        base, count = pointer << 2, data[(pointer << 2) + 1]
        rules = []
        for k in range(count):
            rule = struct.unpack('>H', data[base + 4 + 2 * k:base + 6 + 2 * k])[0] << 2
            length, flags, eirp, start, end, width = struct.unpack('>BBHIII', data[rule:rule + 16])
            if length < 16 or start >= end:
                raise ValueError('rule of %s malformed' % code)
            rules.append((start, end, width, eirp / 100, flags))
        countries[code] = rules
        at += 4
    return countries


def initiating(rules, frequency, power):
    """Whether the 20 MHz channel at frequency (MHz), sent at power (dBm), lies wholly in rules that allow it to initiate."""
    low, high = frequency * 1000 - CHANNEL_KHZ // 2, frequency * 1000 + CHANNEL_KHZ // 2
    spans = sorted((s, e) for s, e, w, p, f in rules
                   if not f & (FLAG_NO_IR | FLAG_DFS | FLAG_NO_OUTDOOR | FLAG_NO_OFDM) and w >= CHANNEL_KHZ and p >= power)
    covered = low
    for start, end in spans:
        if start <= covered < end:
            covered = end
    return covered >= high


def table(countries):
    catalogue = scan.channels()
    rows = []
    for code in sorted(countries):
        mask = 0
        for bit, (frequency, band, flags, power) in enumerate(catalogue):
            if flags & 4:   # CHAN_RADAR: never, whatever the country's rule says
                continue
            if initiating(countries[code], frequency, power):
                mask |= 1 << bit
        rows.append((code, mask))
    return catalogue, rows


def render(db_bytes, release, catalogue, rows):
    out = ['/* Generated by tools/regdomain_table.py; do not edit. The channels of each country that may initiate radiation.',
           ' * The board selects a row by the territory of its locale (apps/os/os-locale.h), so the territory must be where the board is,',
           ' * not only a language preference: it chooses the radio rules.',
           ' *',
           ' * Source: wireless-regdb %s, its binary regulatory.db, SHA-256 %s,' % (release, hashlib.sha256(db_bytes).hexdigest()),
           ' * pinned in sources.lock.json; ISC licence.',
           ' * Rule: a channel of the scan catalogue is listed for a country when its whole 20 MHz lies in rules that are not',
           ' * NO_IR, DFS, NO_OUTDOOR or NO_OFDM, allow 20 MHz or more, and allow at least the catalogue\'s power as EIRP.',
           ' * Assumption: the catalogue\'s power is conducted and the limit is EIRP, so the comparison assumes an antenna of',
           ' * 0 dBi. That gain is not known here and no margin is added; a higher gain radiates above the figure compared.',
           ' * Bit i of a mask is os_regdomain_frequency[i]. */',
           NOTICE.rstrip(), '',
           'static const uint16_t os_regdomain_frequency[] = {']
    out += ['    ' + ', '.join(str(c[0]) for c in catalogue[i:i + 12]) + ',' for i in range(0, len(catalogue), 12)]
    out += ['};', '', 'static const struct { char code[2]; uint64_t mask; } os_regdomain_table[] = {']
    out += ["    {{'%s', '%s'}, 0x%09xull}," % (code[0], code[1], mask) for code, mask in rows]
    out.append('};')
    return '\n'.join(out) + '\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--db', required=True, type=Path)
    parser.add_argument('--release', required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--check', type=Path)
    args = parser.parse_args()
    data = args.db.read_bytes()
    catalogue, rows = table(parse(data))
    text = render(data, args.release, catalogue, rows)
    if args.check:
        if args.check.read_text() != text:
            print('%s is out of date' % args.check)
            return 1
        print('%s matches %s' % (args.check, args.db))
    if args.output:
        args.output.write_text(text)
    return 0


if __name__ == '__main__':
    sys.exit(main())
