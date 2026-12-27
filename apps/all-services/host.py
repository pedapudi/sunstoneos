#!/usr/bin/env python3
"""Host side of apps/all-services (README.md): its inputs, its LAN peer and its result.

    host.py config OUT [--inputs npu,hfp,lan] [--seconds N] [--segment-ms N] [--capture-hz N] [--wifi-period-us N]
                       [--read-back]
                                    write the 32-byte configuration input
    host.py prepare-peer OUT [--port N]
                                    write the LAN peer's private 16-byte input: the IPv4 address in SUNSTONE_LAN_PEER
                                    (this host's address on the board's network), the port and a fresh token
    host.py serve-peer INPUT --seconds S --out JSON
                                    echo the board's datagrams of that input's run until S seconds pass, and write
                                    counts and times (no address) as JSON
    host.py decode FILE             print the result as JSON

The layout is apps/all-services/result.h; checks/all-services.py compiles it and compares it with this file. NPU job
latency percentiles come from compose-measure's histogram (256 bins an octave from 256 us, 0.27 % wide; the bin's
middle is reported). The other latencies have one bin an octave: a percentile is reported as its bin's upper edge."""
import argparse
import json
import math
import os
from pathlib import Path
import secrets
import socket
import struct
import time

TAG = 0x3153454349565241
CONFIG_MAGIC = 0x31534c41
CONFIG = struct.Struct('<8I')
INPUTS = {'npu': 1, 'hfp': 2, 'lan': 4}
FLAG_READ_BACK = 1
LAN_PEER = struct.Struct('<4sHH8s')
PEER_PORT = 41732
PAYLOAD_BYTES = 1472  # station.h STATION_PAYLOAD_BYTES
TOKEN_BYTES = 8

WORKERS = ('npu', 'hfp', 'gpu', 'dma', 'capture', 'storage', 'wifi', 'usb')
STATES = ('not available', 'no input', 'running', 'done', 'failed')
ENDS = ('none', 'window', 'stop', 'finish', 'not live')
ROWS, ROW_SECONDS, OCTAVES, SUB, LOW_US, LOG2_BINS = 128, 10, 12, 256, 256, 32
LOG2 = ('gpu_kick_to_done', 'dma_copy', 'capture', 'storage_write', 'wifi_rtt')
HEAD = struct.Struct('<Q4I4I4Q6I5iI64s')
WORKER = struct.Struct('<IIQ')
NPU = struct.Struct('<4IQ4I')
HFP = struct.Struct('<16IQ6I')
GPU = struct.Struct('<Q6IQ')
DMA = struct.Struct('<2Q4I')
CAPTURE = struct.Struct('<2Q6I')
STORAGE = struct.Struct('<6I2i2I')
WIFI = struct.Struct('<4Q6I')
USB = struct.Struct('<2Q12I')
ROW = struct.Struct('<4I3H2B3I3I3I2H2I2H3I2HI2B5h2H')
PARTS = (HEAD, *(WORKER,) * len(WORKERS), NPU, HFP, GPU, DMA, CAPTURE, STORAGE, WIFI, USB)
ROW_OFFSET = sum(p.size for p in PARTS)
# Version 1 ends after the histograms; version 2 adds the pool snapshots (result.h SNAPSHOTS); version 3 the station's
# outages, the failed Bluetooth controller's whole fault detail and the encryption events.
SIZE_V1 = ROW_OFFSET + ROWS * ROW.size + OCTAVES * SUB * 4 + len(LOG2) * LOG2_BINS * 4
SNAPSHOTS = 64
SNAPSHOT = struct.Struct('<2I4Q2I')
POOLS = ('ledger_bytes', 'ledger_meta_bytes', 'heap_bytes', 'c_heap_bytes', 'tasks', 'deadline_owners', 'files')
SIZE_V2 = SIZE_V1 + 8 + SNAPSHOTS * SNAPSHOT.size
SIZE_V3 = SIZE_V2 + 24
IRQ_WAIT_BINS = 14
# Version 4: the Bluetooth interrupt wait (result.h irq_wait).
SIZE = SIZE_V3 + 8 + 8 * IRQ_WAIT_BINS
# The low byte of a worker's failure detail (main.c fail calls); higher bits carry the call's own status.
DETAILS = {1: 'setup', 2: 'controller or registration', 3: 'connect or lease', 4: 'submit, encryption or rate',
           5: 'collect, bond or registration refused', 6: 'connected or fault record', 7: 'audio event or close',
           8: 'disconnected with status', 9: 'unexpected event', 10: 'event release', 11: 'disconnect refused',
           12: 'final check', 13: 'voice event or final write', 14: 'audio config', 15: 'voice send',
           17: 'no activation within setup', 20: 'NPU job', 21: 'NPU close', 22: 'NPU closed as not available',
           0x30: 'end bound'}
# The USB worker's own (main.c usb_open, usb_poll).
WORKER_DETAILS = {'usb': {1: 'input queue refused', 3: 'storage read timed out', 4: 'storage sector read differently',
                          5: 'camera release refused', 6: 'USB host failed'}}


def fields(names, values):
    return dict(zip(names.split(), values))


def npu_percentile(bins, under, total, fraction):
    rank, seen = fraction * total, under
    if rank <= seen:
        return None
    for index, count in enumerate(bins):
        seen += count
        if count and seen >= rank:
            octave, sub = divmod(index, SUB)
            width = LOW_US << octave
            return (width + (sub + 0.5) * width / SUB) / 1000
    return None


def log2_summary(bins):
    total = sum(bins)
    if not total:
        return {'count': 0}

    def edge(fraction):
        seen = 0
        for index, count in enumerate(bins):
            seen += count
            if seen >= fraction * total:
                return (1 << (index + 1)) / 1000
    return {'count': total, 'p50_ms_at_most': edge(0.5), 'p99_ms_at_most': edge(0.99),
            'p999_ms_at_most': edge(0.999), 'bins': {('%dus' % (1 << i)): c for i, c in enumerate(bins) if c}}


def pool_trend(snapshots):
    """The leak check over the steady window, the second half of the run: each pool's count in the window's last third
    against its first third. With a steady load a pool's count moves inside one band, so it is called climbing only when
    every count of the last third is above every count of the first: a leak raises the band's floor. For a count that
    only fluctuates, that ordering of k samples after k others has odds 1 in C(2k, k) (1 in 12,870 at k = 8); a count
    that does not change at all never climbs. A window under 15 snapshots (k under 5, odds 1 in 252) is too short."""
    if not snapshots:
        return {'verdict': 'no snapshots'}
    end = snapshots[-1]['t_s']
    window = [s for s in snapshots if s['t_s'] >= end / 2]
    k = len(window) // 3
    if k < 5:
        return {'verdict': 'window too short', 'window_snapshots': len(window)}
    early, late = window[:k], window[-k:]
    pools = {}
    for name in POOLS:
        first_max, last_min = max(s[name] for s in early), min(s[name] for s in late)
        pools[name] = {'first_max': first_max, 'last_min': last_min,
                       'verdict': 'climbing' if last_min > first_max else 'steady'}
    return {'window_s': [window[0]['t_s'], end], 'per_third': k, 'pools': pools,
            'verdict': 'climbing' if any(p['verdict'] == 'climbing' for p in pools.values()) else 'steady'}


def irq_wait_summary(longest, bins):
    """The longest wait and the count per octave: bin 0 is under 2 us, bin i is [2^i, 2^(i+1)) us, the last is open."""
    edges = ['<2us'] + ['%dus' % (1 << i) for i in range(1, IRQ_WAIT_BINS)]
    return {'count': sum(bins), 'max_us': longest, 'bins': {edge: n for edge, n in zip(edges, bins) if n}}


def decode(payload):
    if len(payload) not in (SIZE, SIZE_V3, SIZE_V2, SIZE_V1):
        raise ValueError('all-services result is %d bytes, not %d' % (len(payload), SIZE))
    at, parts = 0, []
    for part in PARTS:
        parts.append(part.unpack_from(payload, at))
        at += part.size
    head = parts[0]
    (tag, version, status, end_reason, period_frames, main_core, capture_frames, rows, loop_gap, _, begin, end,
     elapsed, thermal_samples, level_max, throttled_samples) = head[:16]
    level_seconds, temp_max, clock = head[16:19], head[19:24], head[25]
    if tag != TAG or (version, len(payload)) not in ((1, SIZE_V1), (2, SIZE_V2), (3, SIZE_V3), (4, SIZE)):
        raise ValueError('all-services tag %#x version %d, %d bytes' % (tag, version, len(payload)))
    workers = {}
    for name, (state, detail, failed_at) in zip(WORKERS, parts[1:1 + len(WORKERS)]):
        entry = {'state': STATES[state] if state < len(STATES) else state}
        if state == 4:
            entry.update(detail=detail, detail_name=WORKER_DETAILS.get(name, {}).get(detail & 0xff) or DETAILS.get(detail & 0xff, 'unknown'),
                         failed_at_s=(failed_at - begin) / 1e6 if failed_at >= begin else None)
        workers[name] = entry
    npu, hfp, gpu, dma, capture, storage, wifi, usb = parts[1 + len(WORKERS):]
    window_s = (end - begin) / 1e6 if end > begin else None
    bins_at = ROW_OFFSET + ROWS * ROW.size
    npu_bins = struct.unpack_from('<%dI' % (OCTAVES * SUB), payload, bins_at)
    log2 = struct.unpack_from('<%dI' % (len(LOG2) * LOG2_BINS), payload, bins_at + OCTAVES * SUB * 4)
    log2 = {name: log2[i * LOG2_BINS:(i + 1) * LOG2_BINS] for i, name in enumerate(LOG2)}
    n = fields('jobs mismatches min_us max_us sum_us under over output_bytes reserved', npu)
    h = fields('encrypted bonded connected disconnected rate voice_on voice_off audio_configs frames lost markers '
               'dropped segments short_segments tone_failed lossy_segments audio_us frame_gap_max_us events_max '
               'activation_audio_max_us tone_min_per_mille outages outage_status', hfp)
    g = fields('jobs failures mismatches parked busy kick_max_us collect_max_us kick_sum_us', gpu)
    d = fields('copies bytes mismatches copy_bytes max_us reserved', dma)
    c = fields('frames nonzero captures failures rate_hz frames_each max_us payload_us', capture)
    if period_frames and c['rate_hz']:
        periods = (c['frames_each'] + period_frames - 1) // period_frames
        c['period_frames'] = period_frames
        c['transfer_us'] = periods * period_frames * 1_000_000 // c['rate_hz']
    s = fields('writes mismatches failures bytes_each write_max_us read_max_us mounted last_error result_writes '
               'reserved', storage)
    w = fields('tx_bytes rx_bytes sent echoed errors bad rtt_max_us period_us payload_bytes ring_bytes', wifi)
    u = fields('storage_bytes camera_bytes reserved0 storage_reads storage_failures storage_mismatches storage_max_us '
               'input_events input_dropped serial_attachments serial_halts camera_frames camera_failures reserved', usb)
    result = {
        'status': status, 'failed': [name for i, name in enumerate(WORKERS) if status >> i & 1],
        'end_reason': ENDS[end_reason] if end_reason < len(ENDS) else end_reason,
        'main_core': main_core, 'capture_frames': capture_frames, 'window_s': window_s, 'elapsed_s': elapsed / 1e6,
        'loop_gap_max_ms': loop_gap / 1e3, 'cpu_clock': clock.split(b'\0', 1)[0].decode('ascii', 'replace'),
        'workers': workers,
        'npu': {'jobs': n['jobs'], 'mismatches': n['mismatches'], 'output_bytes': n['output_bytes'],
                'jobs_per_second': n['jobs'] / window_s if window_s else None,
                'min_ms': n['min_us'] / 1e3, 'mean_ms': n['sum_us'] / n['jobs'] / 1e3 if n['jobs'] else None,
                'max_ms': n['max_us'] / 1e3,
                **{'p%s_ms' % k: npu_percentile(npu_bins, n['under'], n['jobs'], f)
                   for k, f in (('50', .5), ('90', .9), ('99', .99), ('999', .999))},
                'under_256us': n['under'], 'over_1s': n['over']},
        'hfp': {**{k: v for k, v in h.items() if k != 'audio_us'}, 'audio_s': h['audio_us'] / 1e6,
                # One wideband frame every 7.5 ms (HFP 1.9 section 5.7.4, mSBC over eSCO).
                'expected_frames': h['audio_us'] // 7500 if h['rate'] == 16000 else None},
        'gpu': {**g, 'mean_kick_to_done_us': g['kick_sum_us'] / g['jobs'] if g['jobs'] else None,
                'latency': log2_summary(log2['gpu_kick_to_done'])},
        'dma': {**d, 'latency': log2_summary(log2['dma_copy'])},
        'capture': {**c, 'latency': log2_summary(log2['capture'])},
        'storage': {**s, 'write_latency': log2_summary(log2['storage_write'])},
        'wifi': {**w, 'missing_echoes': w['sent'] - w['echoed'], 'rtt': log2_summary(log2['wifi_rtt'])},
        'usb': {k: v for k, v in u.items() if not k.startswith('reserved')},
        'thermal': {'samples': thermal_samples, 'level_max': level_max, 'level_seconds': list(level_seconds),
                    'throttled_samples': throttled_samples,
                    'max_celsius': {k: t / 1000 for k, t in zip(('cpub', 'ddr', 'npu', 'cpul', 'gpu'), temp_max)}},
    }
    table = []
    for index in range(max(0, rows - ROWS), rows):
        r = ROW.unpack_from(payload, ROW_OFFSET + (index % ROWS) * ROW.size)
        if r[0] != index:
            raise ValueError('row slot %d holds row %d, not %d' % (index % ROWS, r[0], index))
        (_, npu_jobs, npu_max, hfp_gap, hfp_frames, hfp_lost, hfp_markers, activations, segments, gpu_jobs,
         gpu_failures, gpu_max, dma_copies, dma_mismatches, dma_max, capture_frames_row, nonzero, capture_max,
         captures, capture_failures, storage_write, storage_read, storage_writes, storage_failures, wifi_tx, wifi_rx,
         wifi_rtt, wifi_errors, wifi_bad, row_gap, row_level, throttled) = r[:32]
        table.append({
            't_s': index * ROW_SECONDS, 'npu_jobs': npu_jobs, 'npu_max_ms': npu_max / 1e3,
            'hfp_frames': hfp_frames, 'hfp_lost': hfp_lost, 'hfp_markers': hfp_markers,
            'hfp_activations': activations, 'hfp_segments': segments, 'hfp_gap_max_ms': hfp_gap / 1e3,
            'gpu_jobs': gpu_jobs, 'gpu_failures': gpu_failures, 'gpu_max_us': gpu_max,
            'dma_copies': dma_copies, 'dma_bytes': dma_copies * d['copy_bytes'], 'dma_mismatches': dma_mismatches,
            'dma_max_us': dma_max, 'captures': captures, 'capture_frames': capture_frames_row,
            'capture_nonzero': nonzero, 'capture_failures': capture_failures, 'capture_max_ms': capture_max / 1e3,
            'storage_writes': storage_writes, 'storage_failures': storage_failures,
            'storage_write_ms': storage_write / 1e3, 'storage_read_ms': storage_read / 1e3,
            'wifi_tx_bytes': wifi_tx, 'wifi_rx_bytes': wifi_rx, 'wifi_errors': wifi_errors, 'wifi_bad': wifi_bad,
            'wifi_rtt_max_ms': wifi_rtt / 1e3, 'loop_gap_max_ms': row_gap / 1e3, 'level_max': row_level,
            'throttled': throttled, 'max_celsius': [t / 10 for t in r[32:37]], 'usb_reads': r[37],
            'usb_frames': r[38]})
    result['rows'] = table
    if version >= 2:
        count, period = struct.unpack_from('<2I', payload, SIZE_V1)
        if count > SNAPSHOTS:
            raise ValueError('all-services holds %d pool snapshots, more than %d' % (count, SNAPSHOTS))
        snapshots = []
        for i in range(count):
            at, tasks, ledger, meta, heap, c_heap, owners, files = SNAPSHOT.unpack_from(
                payload, SIZE_V1 + 8 + i * SNAPSHOT.size)
            snapshots.append({'t_s': at, 'ledger_bytes': ledger, 'ledger_meta_bytes': meta, 'heap_bytes': heap,
                              'c_heap_bytes': c_heap, 'tasks': tasks, 'deadline_owners': owners, 'files': files})
        result['pools'] = {'snapshot_seconds': period, 'snapshots': snapshots, 'trend': pool_trend(snapshots)}
    if version >= 3:
        result['wifi']['outages'], detail, changes, refreshes, in_voice, _ = struct.unpack_from('<6I', payload, SIZE_V2)
        result['hfp'].update(controller_fault_detail='%#010x' % detail, encryption_changes=changes,
                             encryption_refreshes=refreshes, encryption_refreshes_in_voice=in_voice)
    if version >= 4:
        longest, longest_hfp = struct.unpack_from('<2I', payload, SIZE_V3)
        bins = struct.unpack_from('<%dI' % (2 * IRQ_WAIT_BINS), payload, SIZE_V3 + 8)
        # From the UART1 interrupt to the radio owner serving it; HFP voice frames come every 7.5 ms.
        result['bluetooth_irq_wait'] = {
            'all': irq_wait_summary(longest, bins[:IRQ_WAIT_BINS]),
            'hfp': irq_wait_summary(longest_hfp, bins[IRQ_WAIT_BINS:])}
    result['passed'] = status == 0
    return result


def failures(result):
    found = [] if result.get('passed') else ['workers failed: %s' % ', '.join(
        '%s (%s)' % (name, result['workers'][name].get('detail_name')) for name in result.get('failed', ()))]
    trend = result.get('pools', {}).get('trend', {})
    if trend.get('verdict') == 'climbing':
        found.append('pools climbing over the steady window: %s' % ', '.join(
            name for name, pool in trend['pools'].items() if pool['verdict'] == 'climbing'))
    return found


def config(args):
    inputs = 0
    for name in filter(None, args.inputs.split(',')):
        inputs |= INPUTS[name]
    return CONFIG.pack(CONFIG_MAGIC, inputs, args.seconds, args.segment_ms, args.capture_hz, args.wifi_period_us,
                       FLAG_READ_BACK if args.read_back else 0, getattr(args, 'capture_frames', 0))


def serve(sock, token, seconds, record):
    """Echo every datagram that carries the token, unchanged, to its sender, for seconds."""
    until = time.monotonic() + seconds
    last = None
    while (remaining := until - time.monotonic()) > 0:
        sock.settimeout(min(remaining, 1.0))
        try:
            data, board = sock.recvfrom(PAYLOAD_BYTES + 1)
        except TimeoutError:
            continue
        arrived = time.monotonic()
        if data[:TOKEN_BYTES] != token:
            record['ignored'] += 1
            continue
        sent = sock.sendto(data, board)
        record['echoed'] += 1
        record['bytes'] += len(data)
        record['short_sends'] += sent != len(data)
        if last is not None:
            record['gap_max_ms'] = max(record['gap_max_ms'], (arrived - last) * 1e3)
        else:
            record['first_s'] = arrived
        last = arrived
        record['last_s'] = arrived
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    actions = parser.add_subparsers(dest='action', required=True)
    c = actions.add_parser('config')
    c.add_argument('out', type=Path)
    c.add_argument('--inputs', default='', help='comma-separated: npu, hfp, lan, in that input order')
    c.add_argument('--seconds', type=int, default=0, help='the window; 0 runs until the OS stops the application')
    c.add_argument('--segment-ms', type=int, default=6000)
    c.add_argument('--capture-hz', type=int, default=16000)
    c.add_argument('--capture-frames', type=int, default=0, help='frames of each I2S capture; 0 runs no capture')
    c.add_argument('--wifi-period-us', type=int, default=10000)
    c.add_argument('--read-back', action='store_true')
    p = actions.add_parser('prepare-peer')
    p.add_argument('out', type=Path)
    p.add_argument('--port', type=int, default=PEER_PORT)
    s = actions.add_parser('serve-peer')
    s.add_argument('input', type=Path)
    s.add_argument('--seconds', type=float, required=True)
    s.add_argument('--out', type=Path, required=True)
    d = actions.add_parser('decode')
    d.add_argument('file', type=Path)
    args = parser.parse_args()
    if args.action == 'config':
        args.out.write_bytes(config(args))
    elif args.action == 'prepare-peer':
        try:
            address = socket.inet_pton(socket.AF_INET, os.environ.get('SUNSTONE_LAN_PEER', ''))
        except OSError:
            parser.error('SUNSTONE_LAN_PEER must hold this host\'s IPv4 address on the board\'s network.')
        if not 0 < args.port < 65536:
            parser.error('--port must be a UDP port')
        fd = os.open(args.out, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        with os.fdopen(fd, 'wb') as stream:
            stream.write(LAN_PEER.pack(address, args.port, 0, secrets.token_bytes(TOKEN_BYTES)))
    elif args.action == 'serve-peer':
        if not math.isfinite(args.seconds) or args.seconds <= 0:
            parser.error('--seconds must be finite and positive')
        address, port, _, token = LAN_PEER.unpack(args.input.read_bytes())
        record = {'status': 'failed', 'echoed': 0, 'bytes': 0, 'ignored': 0, 'short_sends': 0, 'gap_max_ms': 0.0}
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                sock.bind((socket.inet_ntop(socket.AF_INET, address), port))
                serve(sock, token, args.seconds, record)
                record['status'] = 'served'
        except OSError as error:
            record.update(error='peer socket operation failed', errno=error.errno)
        if 'first_s' in record:
            record['served_s'] = record.pop('last_s') - record.pop('first_s')
        args.out.write_text(json.dumps(record, indent=2) + '\n')
        return record['status'] != 'served'
    else:
        print(json.dumps(decode(args.file.read_bytes()), indent=1))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
