#!/usr/bin/env python3
"""Host side of serial-loopback: decode the result record, state the measured interrupt times and list what departs from the prediction.

The record is the 32-byte header and one 1440-byte config_record for each (port, baud) that apps/serial-loopback/main.c runs
(UART2 and S_UART0, each at 115200 and 1500000 baud, in the controller's internal loop). decode() returns the fields and the
measured values; failures() names every departure from the prediction in docs/designs/serial-class.md.

All times are system-counter ticks (24 MHz). One 10-bit frame is 160 * divisor ticks, 2080 at 115200 baud (divisor 13, 115384
baud), except at divisor 1 (1.5 Mbaud), where the controller takes 177 (docs/designs/serial-class.md, Rate). The measured values the later drivers size their deadlines from are reported, not only
judged: timeout_ticks (the receive-timeout interrupt after the last byte arrived, predicted four character times),
thre_first_ticks (the TX-empty interrupt after it was armed on an empty FIFO) and thre_span_ticks (the TX-empty interrupt after
the last byte was accepted, for 8 and for 40 bytes, whose difference is 32 frames).
"""
import struct

HEADER = struct.Struct('<QIIIIQ')
STATE = struct.Struct('<10I')
TX = struct.Struct('<iI4Q')
EVENT = struct.Struct('<QHHHHBB2x4x')
CASE = struct.Struct('<10I')
CASE_TAIL = struct.Struct('<2I')
KEPT = 6
CASE_SIZE = CASE.size + TX.size + CASE_TAIL.size + KEPT * EVENT.size
CONFIG_HEAD = struct.Struct('<16I4I16I')
CONFIG_TAIL = struct.Struct('<2Q')
CONFIG_SIZE = CONFIG_HEAD.size + 3 * STATE.size + CONFIG_TAIL.size + 5 * CASE_SIZE
MAGIC = 0x31504f4f4c524553
CONFIGS = ((2, 115200), (2, 1500000), (7, 115200), (7, 1500000))
# FIFO depth of each part (manual 18.10, include/a733_uart_bus.h): the prediction does not take it from the run.
FIFO_BYTES = {2: 256, 3: 256, 4: 256, 5: 256, 6: 256, 7: 64, 8: 64}
PORT_NAMES = {2: 'uart2', 3: 'uart3', 4: 'uart4', 5: 'uart5', 6: 'uart6', 7: 's_uart0', 8: 's_uart1'}
HEAD_FIELDS = ('port', 'baud_request', 'open_status', 'close_status', 'fifo_bytes', 'baud_actual', 'divisor', 'plan_fcr',
               'plan_lcr', 'plan_mcr', 'fault', 'fault_detail', 'interrupts', 'spurious', 'strays', 'line_errors',
               'rx_dropped', 'events_dropped', 'reserved0', 'reserved1')
STATE_FIELDS = ('tx_level', 'rx_level', 'lsr', 'usr', 'lcr', 'mcr', 'ier', 'halt', 'line_errors', 'reserved')
CASE_FIELDS = ('bytes', 'events', 'received', 'mismatches', 'c2', 'c4', 'c6', 'c12', 'other', 'status')
TX_FIELDS = ('status', 'accepted', 'armed_ticks', 'first_ticks', 'accepted_ticks', 'empty_ticks')
EVENT_FIELDS = ('ticks', 'rx_level', 'tx_level', 'rx_moved', 'tx_moved', 'cause', 'errors')
CASES = ('depth', 'trigger', 'timeout', 'thre8', 'thre40')
TICKS_PER_US = 24
# Tolerances of the prediction: the interrupt entry latency of the system is a few microseconds (about 100 ticks).
THRE_SPAN_TOLERANCE = {115200: 300, 1500000: 240}   # ticks, on the 32-frame difference between 8 and 40 bytes
FIRST_INTERRUPT_TICKS = 20 * TICKS_PER_US           # TX-empty interrupt enabled on an empty FIFO: within the entry latency


def _state(payload, offset):
    return dict(zip(STATE_FIELDS, STATE.unpack_from(payload, offset)))


def _case(payload, offset):
    values = dict(zip(CASE_FIELDS, CASE.unpack_from(payload, offset)))
    offset += CASE.size
    values['tx'] = dict(zip(TX_FIELDS, TX.unpack_from(payload, offset)))
    offset += TX.size
    values['kept'], _ = CASE_TAIL.unpack_from(payload, offset)
    offset += CASE_TAIL.size
    values['events_kept'] = [dict(zip(EVENT_FIELDS, EVENT.unpack_from(payload, offset + i * EVENT.size)))
                             for i in range(min(values['kept'], KEPT))]
    return values


def decode(payload):
    expected = HEADER.size + len(CONFIGS) * CONFIG_SIZE
    if len(payload) != expected:
        raise ValueError(f'serial-loopback result is {len(payload)} bytes, not {expected}.')
    magic, version, count, expected_count, failed, reserved = HEADER.unpack_from(payload)
    if magic != MAGIC or version != 1 or reserved:
        raise ValueError('serial-loopback result has an unknown header.')
    records = []
    for index in range(min(count, len(CONFIGS))):
        offset = HEADER.size + index * CONFIG_SIZE
        head = CONFIG_HEAD.unpack_from(payload, offset)
        values = dict(zip(HEAD_FIELDS, head[:16] + head[16:20]))
        values['cause'] = list(head[20:36])
        offset += CONFIG_HEAD.size
        for name in ('idle', 'held', 'after'):
            values[name] = _state(payload, offset)
            offset += STATE.size
        values['open_ticks'], values['close_ticks'] = CONFIG_TAIL.unpack_from(payload, offset)
        offset += CONFIG_TAIL.size
        for name in CASES:
            values[name] = _case(payload, offset)
            offset += CASE_SIZE
        values['port_name'] = PORT_NAMES.get(values['port'])
        frame = 177 if values['divisor'] == 1 else 160 * values['divisor']
        values['frame_ticks'] = frame
        values['measured'] = _measured(values, frame)
        records.append(values)
    decoded = {'records': records, 'count': count, 'expected': expected_count, 'failed': failed}
    decoded['summary'] = '\n'.join(summary(decoded))
    return decoded


def _measured(r, frame):
    """The values later drivers size deadlines from, as the run measured them (None where the run did not get them)."""
    out = {}
    timeout_events = [e for e in r['timeout']['events_kept'] if e['cause'] == 12]
    tx = r['timeout']['tx']
    if timeout_events and tx['empty_ticks']:
        # The last byte has left the shifter one frame after the TX-empty interrupt, which reports the FIFO empty as that
        # byte moves into the shifter; the receiver's timeout runs from the arrival of that byte.
        out['timeout_ticks'] = timeout_events[0]['ticks'] - (tx['empty_ticks'] + frame)
        out['timeout_frames'] = out['timeout_ticks'] / frame
    for name in ('thre8', 'thre40'):
        tx = r[name]['tx']
        if tx['empty_ticks'] and tx['accepted_ticks']:
            out[name + '_span_ticks'] = tx['empty_ticks'] - tx['accepted_ticks']
        if tx['first_ticks'] and tx['armed_ticks']:
            out[name + '_first_ticks'] = tx['first_ticks'] - tx['armed_ticks']
    if 'thre8_span_ticks' in out and 'thre40_span_ticks' in out:
        out['thre_difference_ticks'] = out['thre40_span_ticks'] - out['thre8_span_ticks']
    first = [e for e in r['trigger']['events_kept'] if e['cause'] == 4]
    if first:
        out['trigger_rx_level'] = first[0]['rx_level']
    return out


def failures(decoded):
    """Departures from the prediction, as strings; empty when the run matches."""
    out = []
    if decoded['count'] != decoded['expected'] or decoded['failed']:
        out.append(f"ran {decoded['count']} of {decoded['expected']} configurations, failed flag {decoded['failed']}")
    for r in decoded['records']:
        tag = f"{r['port_name']}@{r['baud_request']}"
        if r['open_status'] != 1 or r['close_status'] != 1 or r['fault']:
            out.append(f"{tag}: open {r['open_status']} close {r['close_status']} fault {r['fault']}/{r['fault_detail']:#x}")
            continue
        fifo, frame = FIFO_BYTES[r['port']], r['frame_ticks']
        if r['fifo_bytes'] != fifo:
            out.append(f"{tag}: TX FIFO depth reported {r['fifo_bytes']}, expected {fifo}")
        want_actual = 24000000 // (16 * r['divisor'])
        if r['baud_actual'] != want_actual or r['divisor'] != (13 if r['baud_request'] == 115200 else 1):
            out.append(f"{tag}: divisor {r['divisor']} gives {r['baud_actual']} baud")
        if r['plan_fcr'] != 0x81 or r['plan_lcr'] != 3 or r['plan_mcr'] != 0:
            out.append(f"{tag}: plan fcr {r['plan_fcr']:#x} lcr {r['plan_lcr']:#x} mcr {r['plan_mcr']:#x}")
        i = r['idle']
        if (i['lcr'] & 0xff, i['mcr'] & 0xff, i['tx_level'], i['rx_level']) != (3, 0x10, 0, 0) or (i['lsr'] & 0x61) != 0x60 or \
                (i['usr'] & 0xf) != 6 or i['ier'] != 5:
            out.append(f"{tag}: idle readback lcr {i['lcr']:#x} mcr {i['mcr']:#x} lsr {i['lsr']:#x} usr {i['usr']:#x} "
                       f"ier {i['ier']:#x} tx {i['tx_level']} rx {i['rx_level']}")
        d = r['depth']
        if d['status'] or d['tx']['status'] != 1 or d['tx']['accepted'] != fifo + 16:
            out.append(f"{tag}: depth case status {d['status']:#x} write {d['tx']['status']} accepted {d['tx']['accepted']}")
        if r['held']['tx_level'] != fifo or r['held']['halt'] & 1 != 1 or r['held']['rx_level']:
            out.append(f"{tag}: TX FIFO depth {r['held']['tx_level']} (expected {fifo}), halt {r['held']['halt']:#x}, "
                       f"rx {r['held']['rx_level']}")
        a = r['after']
        # After an overrun the level register counts the byte that did not fit as well; the FIFO gives back only its depth.
        # Data ready, overrun, TX FIFO empty; the last byte may still be in the shifter, so the transmitter-empty bit is not asked for.
        if a['rx_level'] != fifo + 1 or (a['lsr'] & 0x23) != 0x23:
            out.append(f"{tag}: after release rx {a['rx_level']} (expected {fifo + 1}), lsr {a['lsr']:#x} (overrun expected)")
        if d['received'] != fifo or d['mismatches']:
            out.append(f"{tag}: receive FIFO gave back {d['received']} of {fifo} bytes, {d['mismatches']} wrong")
        if r['line_errors'] != 2:
            out.append(f"{tag}: line errors {r['line_errors']:#x}, expected only the overrun (0x2)")
        if d['c4'] != 1 or d['c12'] or d['c6']:
            out.append(f"{tag}: depth case receive interrupts: {d['c4']} data, {d['c12']} timeout, {d['c6']} line status")
        t = r['trigger']
        trigger_level = [e['rx_level'] for e in t['events_kept'] if e['cause'] == 4]
        if t['status'] or t['received'] != fifo // 2 or t['mismatches'] or t['c4'] != 1 or t['c12'] or t['c6'] or \
                not trigger_level or not fifo // 2 <= trigger_level[0] <= fifo // 2 + 2:
            out.append(f"{tag}: trigger case status {t['status']:#x} received {t['received']} data interrupts {t['c4']} "
                       f"timeout {t['c12']} level {trigger_level}")
        o = r['timeout']
        m = r['measured']
        if o['status'] or o['received'] != fifo // 2 - 1 or o['mismatches'] or o['c4'] or o['c12'] != 1 or o['c6']:
            out.append(f"{tag}: timeout case status {o['status']:#x} received {o['received']} data interrupts {o['c4']} "
                       f"timeout {o['c12']}")
        elif not 3 * frame <= m.get('timeout_ticks', -1) <= 5 * frame + 24 * 50:
            out.append(f"{tag}: receive timeout came {m.get('timeout_ticks')} ticks after the last byte, "
                       f"{m.get('timeout_frames', 0):.2f} frames (predicted 4)")
        for name, n in (('thre8', 8), ('thre40', 40)):
            c = r[name]
            if c['status'] or c['received'] != n or c['mismatches'] or c['tx']['status'] != 1 or c['tx']['accepted'] != n:
                out.append(f"{tag}: {name} status {c['status']:#x} received {c['received']} write {c['tx']['status']} "
                           f"accepted {c['tx']['accepted']}")
            first = m.get(name + '_first_ticks')
            if first is None or first > FIRST_INTERRUPT_TICKS:
                out.append(f"{tag}: {name} first TX-empty interrupt {first} ticks after arming (limit {FIRST_INTERRUPT_TICKS})")
        if 'thre_difference_ticks' in m:
            want = 32 * frame
            if abs(m['thre_difference_ticks'] - want) > THRE_SPAN_TOLERANCE[r['baud_request']]:
                out.append(f"{tag}: TX-empty times for 8 and 40 bytes differ by {m['thre_difference_ticks']} ticks, "
                           f"expected {want} +/- {THRE_SPAN_TOLERANCE[r['baud_request']]}")
        else:
            out.append(f"{tag}: TX-empty times are missing")
        if r['spurious'] or r['strays'] or r['cause'][7] or r['cause'][0] or r['cause'][6]:
            out.append(f"{tag}: spurious {r['spurious']} strays {r['strays']} busy {r['cause'][7]} modem {r['cause'][0]} "
                       f"line status {r['cause'][6]}")
        if r['rx_dropped'] or r['events_dropped']:
            out.append(f"{tag}: ring dropped {r['rx_dropped']} bytes, trace dropped {r['events_dropped']} events")
    return out


def summary(decoded):
    """The measured values, one line per configuration."""
    lines = []
    for r in decoded['records']:
        m = r['measured']
        lines.append(
            f"{r['port_name']}@{r['baud_request']}: fifo {r['fifo_bytes']} frame {r['frame_ticks']} ticks; "
            f"receive timeout {m.get('timeout_ticks')} ticks ({m.get('timeout_frames', 0):.2f} frames, "
            f"{(m.get('timeout_ticks') or 0) / TICKS_PER_US:.1f} us); TX-empty after arming "
            f"{m.get('thre8_first_ticks')}/{m.get('thre40_first_ticks')} ticks; TX-empty after last byte "
            f"{m.get('thre8_span_ticks')} (8) {m.get('thre40_span_ticks')} (40), difference "
            f"{m.get('thre_difference_ticks')} (expected {32 * r['frame_ticks']}); trigger at level {m.get('trigger_rx_level')}")
    return lines


if __name__ == '__main__':
    import sys
    data = decode(open(sys.argv[1], 'rb').read())
    print('\n'.join(summary(data)))
    problems = failures(data)
    print('\n'.join(problems) if problems else 'PASS: the run matches the prediction')
    sys.exit(1 if problems else 0)
