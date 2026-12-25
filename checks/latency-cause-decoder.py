#!/usr/bin/env python3
"""Reject incomplete cause measurements and preserve raw benchmark identities."""
import importlib.util
import json
from pathlib import Path
import struct
import sys

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/latency/host.py', 'kernel/scheduler/latency_cause.h', 'kernel/scheduler/service_cycles.h',
                'apps/latency/cause-ping.h', 'apps/latency/workload.h']
GATE_RUNS = [['{output}']]


def main():
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('latency_cause_host', ROOT / 'apps/latency/host.py')
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    cases = []

    def payload():
        w = [host.CAUSE_MAGIC, 4, host.CAUSE_BYTES, 8, 2, 15, 64, 13]
        for core in range(8):
            mhz = 1794 if core < 6 else 2002
            w.extend([0, 0x414fd050 if core < 6 else 0x414fd0b0, core << 8,
                      0x3041, 4, 0, (1 << 31) | 0x1f, 0, 1000, 1, 1, 0x40, 255, 500,
                      1000, 1000, 1000 + mhz * 10000, 241000])
        w.extend([0] * (8 * 8 * 4))
        for count in (64, 128):
            for core in range(8):
                sg = 100 if core else 0
                w.extend([count, count * 1000, 1000, count * sg, sg, count if core else 0,
                          count, count * 100, 100, 0, 0, 0, count * 100, 100])
        w.extend([1, 1000, 1388, 1000, 30000, 255, 255, 0])
        for core in range(8):
            begin = 1200 + core * 2000
            scan = 19000 + core * 500
            w.extend([begin, begin + 1000, 100 if core else 0, int(bool(core)),
                      scan, scan + 100, 0, 0, 1, 0, (1 << 64) - 1, 0,
                      begin + 700, begin + 800])
        w.extend([1, 1, 0, 384, 384, 0, 0, 64, 8, 10, 15])
        w.extend([64] * 15)
        for case in range(15):
            w.extend(range(20 + case, 84 + case))
        w.extend(host.CAUSE_EVENT_TYPES)
        # PMCEID0 advertises events below 0x20 only, as the board reports it.
        w.extend([(1 << 0x01) | (1 << 0x03) | (1 << 0x17)] * 8)
        w.extend([400, 300, 200, 100, 9000])
        w.extend([10, 8, 6, 4, 500] * 8)
        w.extend([1, 1, 1, 1, 50] * 8)
        w.extend([64, 128, 64 * 20000, 128 * 300000, 64 * 5000, 128 * 90000])
        w.extend([64 * 40, 64 * 30, 64 * 20, 64 * 10, 64 * 5000, 128 * 400, 128 * 300, 128 * 200, 128 * 100, 128 * 200000])
        w.extend([64 * 10, 64 * 8, 64 * 6, 64 * 4, 64 * 1000, 128 * 100, 128 * 80, 128 * 60, 128 * 40, 128 * 60000])
        w.extend([64 * 1500] * 8 + [128 * 20000] * 8)
        w.extend([64 * 100] * 8 + [128 * 1000] * 8)
        w.extend([64 * 3, 64 * 2, 64 * 1, 64 * 1, 64 * 400] * 8 + [128 * 30, 128 * 20, 128 * 10, 128 * 8, 128 * 15000] * 8)
        w.extend([64, 64, 64, 64, 64] * 8 + [128, 128, 128, 128, 128] * 8)
        for core in range(8):
            w.extend([1, 0x41, 0x200a, 0, core, 0x73, 0x48, 0, 0, 0, 0, 0, 0, 0])
        assert len(w) * 8 == host.CAUSE_BYTES
        return bytearray(struct.pack('<' + 'Q' * len(w), *w))

    def put(data, word, value):
        struct.pack_into('<Q', data, word * 8, value)

    def decode(data):
        return host.decode_latency_cause(data, 24000000)

    original = payload()
    result = decode(original)
    assert result['benchmark']['cases']['sgi_isb_dsb_sy']['raw_cycles'] == list(range(33, 97))
    assert result['tick']['targets'][1]['release_residual_cycles'] == 800
    assert result['tick']['top_clock_consistent']
    assert 'wall_cycle_ratio_mhz' in result['cores'][0] and 'effective_mhz' not in result['cores'][0]
    cases.append('separate raw cases, correlated components and active-clock scope')
    busy = result['events']['complete_ticks']['busy']
    assert busy['ticks'] == 128 and busy['mean_events']['l2d_refill'] == 200
    assert busy['targets'][0]['mean_release_events']['l3d_refill'] == 8
    assert result['tick']['outside_events']['l1i_refill'] == 400 - 8 * 11
    cases.append('per-segment refill counts and complete-tick phase means')
    cases.append('events above 0x1f are not expected in PMCEID0')
    dsu = result['dsu']
    assert dsu['complete'] and dsu['cluster_registers_agree']
    assert dsu['cores'][5]['clusterthreadsid'] == '0x5' and dsu['cores'][0]['actlr_el3'] == '0x73'
    assert dsu['cores'][2]['clusterpwrstat'] == '0x48' and dsu['partition'] is None
    dsu_words = len(original) // 8 - 8 * 14
    partial = payload()
    put(partial, dsu_words + 14 * 3, 0)
    put(partial, dsu_words + 14 * 4 + 3, 1)
    partial_dsu = decode(partial)['dsu']
    assert not partial_dsu['complete'] and not partial_dsu['cores'][3]['captured']
    assert not partial_dsu['cluster_registers_agree'] and not partial_dsu['boot_partition_clear']
    cases.append('DSU registers per core; a missing capture or a disagreeing partition register is reported')

    def partitioned():
        data = payload()
        for core in range(8):
            row = dsu_words + 14 * core
            put(data, row + 4, 0)
            put(data, row + 10, int(core < 4))
            put(data, row + 11, int(core < 4))
            if core == 0:
                put(data, row + 12, 0x1e)
                put(data, row + 13, 0x1e)
        return data
    split = decode(partitioned())['dsu']
    assert split['boot_partition_clear']
    assert split['partition'] == {'clusterpartcr': '0x1e', 'readback': '0x1e',
                                  'scheme_ids': [1, 1, 1, 1, 0, 0, 0, 0]}
    cases.append('a partitioned build reports the written partition and each core\'s scheme ID')
    for name, word, value in (('scheme ID readback differs', 14 * 2 + 11, 0),
                              ('partition readback differs', 13, 0x10),
                              ('partition written by a core other than CPU0', 14 * 5 + 12, 0x1e)):
        bad = partitioned()
        put(bad, dsu_words + word, value)
        harness.refused(lambda: decode(bad), 'inconsistent', ValueError)
        cases.append(f'refuse a partitioned record whose {name}')
    bad = payload()
    put(bad, dsu_words + 14 * 6 + 10, 1)
    harness.refused(lambda: decode(bad), 'unpartitioned', ValueError)
    cases.append('refuse a DSU write recorded by an unpartitioned build')

    def refused(name, word, value, reason):
        data = payload()
        put(data, word, value)
        harness.refused(lambda: decode(data), reason, ValueError)
        cases.append(name)

    refused('incomplete snapshot', 7, 15, 'header')
    refused('unfrozen writer', 8 + 10, 0, 'configuration')
    refused('divided cycle counter', 8 + 3, 0x3049, 'configuration')
    refused('broad EL0 PMU access', 8 + 4, 5, 'configuration')
    refused('zero clock interval', 8 + 17, 1000, 'configuration')
    tick = 8 + 18 * 8 + 4 * 64 + 14 * 16
    refused('missing release identity', tick + 5, 127, 'complete correlated')
    refused('overlapping SGI and restore accounting', tick + 8 + 2, 999, 'exceed')
    bench = tick + 8 + 14 * 8
    refused('unacknowledged benchmark SGI', bench + 4, 383, 'incomplete')
    refused('incomplete observer control', bench + 7, 63, 'incomplete')
    refused('missing barrier samples', bench + 11, 63, 'incomplete')
    events = bench + 11 + 15 + 15 * 64
    refused('wrong event type', events, 0x02, 'event types')
    refused('unimplemented event', events + 5 + 3, 1 << 0x03, 'does not implement')
    refused('segment events exceed tick', events + 13 + 2, 1, 'exceed their tick')
    refused('event counters disabled', 8 + 6, 1 << 31, 'configuration')
    harness.refused(lambda: decode(original[:-8]), 'size', ValueError)
    cases.append('truncated cause report')

    ping = bytearray(host.CAUSE_PING_BYTES)
    struct.pack_into('<8Q', ping, 0, host.CAUSE_PING_MAGIC, 1, len(ping), 256, 24000000,
                     1000, 2000, 1)
    struct.pack_into('<8Q', ping, 64, 0, 0, 1, 256, 1100, 1200, 10, 10)
    struct.pack_into('<256I', ping, 128, *([36] * 256))
    for index, target in enumerate((1, 6)):
        base = 1152 + index * 1120
        struct.pack_into('<12Q', ping, base, 0, target, 0, int(target == 6), 1, 256,
                         1250, 1500, 10, 11, 5, 6)
        struct.pack_into('<256I', ping, base + 96, *([512 + index * 256] * 256))
    decoded = host.decode_latency_cause_ping(ping, 24000000, 1794)
    assert decoded['pairs'][0]['estimated_transfer_median_cycles'] == 256
    assert decoded['pairs'][0]['half_difference_of_medians_cycles'] == 238
    cases.append('one-core roundtrip clock and explicit reference estimate')
    for name, offset, value, reason in [
            ('ping timeout status', 56, 4, 'header'),
            ('incomplete pair', 1152 + 40, 255, 'coverage'),
            ('wrong target identity', 1152 + 8, 6, 'identity'),
            ('reversed IRQ coverage', 1152 + 72, 1, 'coverage')]:
        bad = bytearray(ping)
        struct.pack_into('<Q', bad, offset, value)
        harness.refused(lambda: host.decode_latency_cause_ping(bad, 24000000, 1794), reason, ValueError)
        cases.append(name)

    prefix = bytes(113536)
    body = prefix + original + ping
    body += bytes((-len(body)) % 64)
    footer = (host.CAUSE_FOOTER_MAGIC, 1, len(body) + 64, len(prefix), len(original),
              len(prefix) + len(original), len(ping), 0)
    combined = body + struct.pack('<8Q', *footer)
    assert host.peel_latency_cause(combined) == (prefix, original, ping, 0xff)
    cases.append('versioned footer preserves the legacy traced report')
    isolated = bytearray(combined)
    struct.pack_into('<Q', isolated, len(isolated) - 64 + 8, 2)
    struct.pack_into('<Q', isolated, len(isolated) - 64 + 7 * 8, 0xf0)
    assert host.peel_latency_cause(bytes(isolated)) == (prefix, original, ping, 0xf0)
    cases.append('version 2 footer names the streaming cores')
    for name, index, value, version in [('wrong offset', 5, len(prefix), 1), ('reserved footer', 7, 1, 1),
                                        ('wrong result size', 2, 123456, 1), ('no streaming core', 7, 0, 2),
                                        ('streaming mask beyond eight cores', 7, 0x1ff, 2),
                                        ('unknown footer version', 7, 0xf0, 3)]:
        bad = bytearray(combined)
        struct.pack_into('<Q', bad, len(bad) - 64 + 8, version)
        struct.pack_into('<Q', bad, len(bad) - 64 + index * 8, value)
        harness.refused(lambda: host.peel_latency_cause(bad), 'footer', ValueError)
        cases.append(name)
    # The service cycle section follows the cause footer with its own footer.
    assert host.peel_service_cycles(combined) == (combined, b'')
    header = [host.SERVICE_MAGIC, 1, host.SERVICE_BYTES, 8, 2, 2, 2, host.SERVICE_BINS, 14, 1] + [0] * 6
    cells = b''
    for phase in range(2):
        for core in range(8):
            for kind in range(2):
                for state in range(2):
                    bins = [0] * host.SERVICE_BINS
                    # 3 spans of 600-631 cycles (bin 33: 576-639) and one of 70 (bin 8: 64-71).
                    bins[33], bins[8] = 3, 1
                    cells += struct.pack('<5Q', 4, 3 * 610 + 70, 631, kind, kind * 9000)
                    cells += struct.pack(f'<{host.SERVICE_BINS}I', *bins) + bytes(4)
    service = struct.pack('<16Q', *header) + cells
    assert len(service) == host.SERVICE_BYTES
    assert [host.service_bin_bounds(i) for i in (0, 7, 8, 33, 103, 104)] == \
        [(0, 7), (56, 63), (64, 71), (576, 639), (245760, 262143), (262144, None)]
    # As in the image, the cause footer records the size of the whole result, service section included
    # (board entry 1794644716545175948-2ce0b5a1 was refused by a decoder that compared it with the peeled payload).
    whole = len(combined) + len(service) + 64
    cause_whole = bytearray(combined)
    struct.pack_into('<Q', cause_whole, len(cause_whole) - 64 + 16, whole)
    cause_whole = bytes(cause_whole)
    with_service = cause_whole + service + struct.pack('<8Q', host.SERVICE_FOOTER_MAGIC, 1,
        whole, len(cause_whole), len(service), 0, 0, 0)
    assert host.peel_service_cycles(with_service) == (cause_whole, service)
    assert host.peel_latency_cause(cause_whole, whole) == (prefix, original, ping, 0xff)
    harness.refused(lambda: host.peel_latency_cause(cause_whole), 'footer', ValueError)
    decoded = host.decode_service_cycles(service)
    drain = decoded['phases']['busy'][5]['drain']['empty_return_on']
    assert (drain['count'], drain['p50_upper_cycles'], drain['max_cycles'], drain['interrupted']) == (4, 639, 631, 1)
    cases.append('service cycle section follows the cause footer and decodes its cells')
    for name, index, value in [('service footer version', 1, 2), ('service report size', 4, 128),
                               ('service footer reserved word', 7, 1)]:
        bad = bytearray(with_service)
        struct.pack_into('<Q', bad, len(bad) - 64 + index * 8, value)
        harness.refused(lambda: host.peel_service_cycles(bytes(bad)), 'service cycle footer', ValueError)
        cases.append(name)
    for name, at, value in [('service report incomplete', 9 * 8, 0), ('service bins disagree with count', 128, 5)]:
        bad = bytearray(service)
        struct.pack_into('<Q', bad, at, value)
        harness.refused(lambda: host.decode_service_cycles(bytes(bad)), 'service cycle', ValueError)
        cases.append(name)
    # The wake segment section comes last, with its own footer (kernel/scheduler/latency_cause.h).
    def wake_values(cycles):
        return [cycles, 1, 2, 3, 4, cycles // 2]

    def wake_sample(ready, index, core):
        # CPU0 releases its own task inside the interrupt that starts its chain; other cores' chains start after the release.
        w = [ready, ready - 24 if core == 0 else ready + 24, ready + 240, index]
        for k in range(8 + 5):
            w += wake_values(100 * (k + 1))
        return w
    wake_v1 = host.WAKE_BYTES_BY_VERSION[1]
    wake = [host.WAKE_MAGIC, 1, wake_v1, 8, 9, 5, 20, 1] + [0] * 8
    for core in range(8):
        wake += [5, 1, 0, 1, (1 << 16) | (1 << 8) | 8, 0, 0, 0]
        for setting in range(2):
            wake += [2, 2 * 24, 2 * 240]
            for k in range(8 + 5):
                wake += [2 * v for v in wake_values(100 * (k + 1))]
        wake += wake_sample(1000, 0, core) + wake_sample(2000, 3, core) + wake_sample(3000, 7 | 1 << 32, core)
    for n in range(4):
        count = (40, 41, 1, 1)[n]
        wake += [count, count * 50000, count * 10000, n == 1] + [count * 3] * 5 + [count] * 5
        wake += [count * 2000] * 8 + [count] * 40
    assert len(wake) * 8 == wake_v1
    wake = struct.pack(f'<{len(wake)}Q', *wake)
    # Bands absent: the wake section follows the service footer, which records the whole result's size.
    whole_wake = len(with_service) + len(wake) + 64
    service_whole = bytearray(with_service)
    struct.pack_into('<Q', service_whole, len(service_whole) - 64 + 16, whole_wake)
    struct.pack_into('<Q', service_whole, len(cause_whole) - 64 + 16, whole_wake)
    service_whole = bytes(service_whole)
    with_wake = service_whole + wake + struct.pack('<8Q', host.WAKE_FOOTER_MAGIC, 1,
        whole_wake, len(service_whole), len(wake), 0, 0, 0)
    assert host.peel_wake_segments(with_wake) == (service_whole, wake)
    assert host.peel_service_cycles(service_whole, whole_wake)[1] == service
    harness.refused(lambda: host.peel_service_cycles(service_whole), 'service cycle footer', ValueError)
    decoded = host.decode_wake_segments(wake, 24000000)
    core = decoded['cores'][4]
    assert core['on']['count'] == 2 and core['on']['mean_wake_us'] == 10.0
    assert core['on']['mean_segments']['exit_start_to_work_start']['cycles'] == 300
    assert core['on']['mean_parts']['drain']['l3d_refill'] == 4
    assert decoded['cores'][0]['first']['before_entry_us'] == 0.0 and core['first']['before_entry_us'] == 1.0
    assert core['first']['index'] == 0 and core['first']['chain_cycles'] == sum(100 * (k + 1) for k in range(8))
    assert core['maximum']['on']['index'] == 7 and core['maximum']['on']['wake_us'] == 10.0
    assert core['maximum']['on']['interrupted'] and not core['maximum']['off']['interrupted']
    assert core['interrupted'] == 1 and core['first_state']['linked'] and core['first_state']['current_chain_stage'] == 8
    ticks = decoded['ticks']
    assert ticks['on']['crossed'] == 1 and ticks['first']['mean_cycles'] == 50000
    assert ticks['on']['mean_release'][5]['cycles'] == 2000 and ticks['on']['mean_release'][5]['l3d_refill'] == 1
    cases.append('wake segment section follows the service footer and decodes chains, parts and filed ticks')
    for name, index, value in [('wake footer version', 1, 2), ('wake report size', 4, 128),
                               ('wake footer reserved word', 7, 1)]:
        bad = bytearray(with_wake)
        struct.pack_into('<Q', bad, len(bad) - 64 + index * 8, value)
        harness.refused(lambda: host.peel_wake_segments(bytes(bad)), 'wake segment footer', ValueError)
        cases.append(name)
    first_sample = 16 + 8 + 2 * (3 + 13 * 6)
    for name, word, value in [('wake report incomplete', 7, 0), ('wake points differ', 4, 8),
                              ('wake sample out of order', first_sample + 1, 10 ** 9),
                              ('wake cells exceed linked count', 16, 1)]:
        bad = bytearray(wake)
        struct.pack_into('<Q', bad, word * 8, value)
        harness.refused(lambda: host.decode_wake_segments(bytes(bad), 24000000), 'wake segment', ValueError)
        cases.append(name)
    # Version 2 (local timers): the report names the release and scan masks and counts each core's timer arms.
    local = list(struct.unpack(f'<{wake_v1 // 8}Q', wake))
    local[1], local[8], local[9] = 2, 0x11, 0x01
    local[16 + 5 * 416 + 5:16 + 5 * 416 + 8] = [130, 130 * 40, 75]
    local = struct.pack(f'<{len(local)}Q', *local)
    decoded = host.decode_wake_segments(local, 24000000)
    assert (decoded['version'], decoded['release_mask'], decoded['scan_mask']) == (2, 0x11, 0x01)
    arms = decoded['cores'][5]['timer_arms']
    assert arms['count'] == 130 and arms['mean_cycles'] == 40 and arms['max_cycles'] == 75
    assert decoded['cores'][4]['timer_arms']['count'] == 0 and host.wake_masks(local) == (0x11, 0x01)
    # A tick that scans CPU0 alone leaves CPUs 1-7 to their own timers, so their timer samples are expected
    # even when the image's header names CPU0 only (the stage-4 board image, entry 1794692009857062646-48facc67).
    assert host.timer_core_mask(1, local) == 0xff and host.timer_core_mask(1, wake) == 1 == host.timer_core_mask(1, b'')
    assert host.wake_masks(wake) == (0xff, 0xff)
    for name, word, value in [('version 1 wake report with arms', 16 + 5 * 416 + 5, 1),
                              ('wake arm maximum above its total', 16 + 5 * 416 + 7, 10 ** 6)]:
        bad = bytearray(wake if name.startswith('version 1') else local)
        struct.pack_into('<Q', bad, word * 8, value)
        harness.refused(lambda: host.decode_wake_segments(bytes(bad), 24000000), 'wake segment', ValueError)
        cases.append(name)
    cases.append('a version 2 wake report names its release and scan masks and decodes timer arms')
    # Version 3: each sample carries its deadline, each cell its release ticks and per-span ranks, and each setting
    # keeps its three longest wakes from the deadline. CPU0's deadline precedes its chain; a released core's, its release.
    def v3_sample(deadline, release, entry, index):
        w = [deadline, release, entry, deadline + 240, index]
        for k in range(8 + 5):
            w += wake_values(100 * (k + 1))
        return w

    def v3_cell(count):
        w = [count, count * 24, count * 240, count * 120]
        for k in range(8 + 5):
            w += [count * v for v in wake_values(100 * (k + 1))]
        ranks = [[100 * (k + 1) + 10 * (2 - i) if i < count else 0 for i in range(3)] for k in range(13)]
        return w + [v for row in ranks for v in row] + [100 * (k + 1) - 5 if count else 0 for k in range(13)]
    v3 = [host.WAKE_MAGIC, 3, host.WAKE_BYTES, 8, 9, 5, 0, 1, 0x21, 0x01] + [0] * 6
    for core in range(8):
        v3 += [5, 1, 0, 1, (1 << 16) | (1 << 8) | 8, 0, 0, 0] + v3_cell(0) + v3_cell(2)

        def at(base, core=core):
            # CPU0: deadline, entry, release; CPU5 (released): deadline, release, entry; others time themselves.
            return ((base, base + 24, base + 12) if core == 0 else (base, base + 120, base + 132) if core == 5 else
                    (base, base, base + 24))
        v3 += v3_sample(*at(1000), 0) + [0] * host.WAKE_SAMPLE_WORDS * 3
        v3 += v3_sample(*at(3000), 7) + v3_sample(*at(2000), 3) + [0] * host.WAKE_SAMPLE_WORDS
    for n in range(4):
        count = (40, 41, 1, 1)[n]
        v3 += [count, count * 50000, count * 10000, n == 1] + [count * 3] * 5 + [count] * 5
        v3 += [count * 2000] * 8 + [count] * 40
    assert len(v3) * 8 == host.WAKE_BYTES == host.WAKE_BYTES_BY_VERSION[3]
    v3 = struct.pack(f'<{len(v3)}Q', *v3)
    decoded = host.decode_wake_segments(v3, 24000000)
    assert (decoded['version'], decoded['release_mask'], decoded['scan_mask']) == (3, 0x21, 0x01)
    released, cpu0 = decoded['cores'][5], decoded['cores'][0]
    assert released['on']['mean_wake_us'] == 10.0 and released['on']['mean_release_to_running_us'] == 5.0
    assert released['on']['mean_before_entry_us'] == 1.0 and released['off']['ranks']['drain']['top_cycles'] == []
    assert released['on']['ranks']['work_done_to_mask_restored']['top_cycles'] == [520, 510]
    assert released['on']['ranks']['slice']['least_cycles'] == 1295
    assert [w['index'] for w in released['worst']['on']] == [7, 3] and released['maximum']['on']['index'] == 7
    assert released['worst']['on'][0]['release_to_running_us'] == 5.0 and released['worst']['on'][0]['wake_us'] == 10.0
    assert cpu0['first']['before_entry_us'] == 0.5 and cpu0['first']['release_to_running_us'] == 9.0
    assert host.wake_masks(v3) == (0x21, 0x01) and host.timer_core_mask(1, v3) == 0xff
    assert host.peel_wake_segments(service_whole + v3 + struct.pack('<8Q', host.WAKE_FOOTER_MAGIC, 1,
        len(service_whole) + len(v3) + 64, len(service_whole), len(v3), 0, 0, 0))[1] == v3
    cases.append('a version 3 wake report decodes deadlines, release ticks, span ranks and the three longest wakes')
    # Version 4 has version 3's layout and counts in first_state (bits 32-63) the wakes torn in every copy; bit 10 marks
    # a torn first wake, which keeps no sample.
    v4 = bytearray(v3)
    struct.pack_into('<Q', v4, 8, 4)
    state = lambda core: (16 + core * host.WAKE_CORE_WORDS + 4) * 8
    first = lambda core: (16 + core * host.WAKE_CORE_WORDS + 8 + 2 * host.WAKE_CELL_WORDS) * 8
    struct.pack_into('<Q', v4, state(2), (1 << 16) | (1 << 8) | 8 | 3 << 32)
    struct.pack_into('<Q', v4, state(3), (1 << 16) | (1 << 10) | 8 | 1 << 32)
    v4[first(3):first(3) + host.WAKE_SAMPLE_WORDS * 8] = bytes(host.WAKE_SAMPLE_WORDS * 8)
    decoded = host.decode_wake_segments(bytes(v4), 24000000)
    assert decoded['version'] == 4 and [c['torn'] for c in decoded['cores']] == [0, 0, 3, 1, 0, 0, 0, 0]
    assert decoded['cores'][3]['first'] is None and decoded['cores'][3]['first_state']['torn']
    assert not decoded['cores'][2]['first_state']['torn'] and decoded['cores'][2]['first'] is not None
    cases.append('a version 4 wake report counts the wakes torn in every copy per core and marks a torn first wake')
    for name, at, value, version in [('torn wakes in a version 3 report', state(2), 1 << 32, 3),
                                     ('a torn first wake that keeps its sample', state(2), (1 << 10) | 1 << 32, 4),
                                     ('a torn first wake without a torn count', state(3), (1 << 16) | (1 << 10) | 8, 4)]:
        bad = bytearray(v4)
        struct.pack_into('<Q', bad, 8, version)
        struct.pack_into('<Q', bad, at, value)
        harness.refused(lambda: host.decode_wake_segments(bytes(bad), 24000000), 'wake segment', ValueError)
        cases.append(name)
    core5 = 16 + 5 * host.WAKE_CORE_WORDS
    cell_on = core5 + 8 + host.WAKE_CELL_WORDS
    ranks_on = cell_on + 4 + 13 * 6
    first5 = core5 + 8 + 2 * host.WAKE_CELL_WORDS
    worst_on = first5 + 4 * host.WAKE_SAMPLE_WORDS
    for name, word, value in [('version 3 wake report size', 2, wake_v1),
                              ('wake span ranks out of order', ranks_on, 1),
                              ('wake span rank beyond the cell count', ranks_on + 2, 7),
                              ('wake span least above its largest', ranks_on + 13 * 3, 10 ** 6),
                              ('wake deadline after the release', first5, 1125),
                              ('worst wakes out of order', worst_on + host.WAKE_SAMPLE_WORDS + 3, 10 ** 6),
                              ('worst wakes beyond the cell count', worst_on + 2 * host.WAKE_SAMPLE_WORDS + 3, 4000)]:
        bad = list(struct.unpack(f'<{len(v3) // 8}Q', v3))
        bad[word] = value
        harness.refused(lambda: host.decode_wake_segments(struct.pack(f'<{len(bad)}Q', *bad), 24000000),
                        'wake segment', ValueError)
        cases.append(name)
    # With local timers CPU0's tick releases CPUs 0 and 4 and reads CPU0's deadlines only; the retained tick holds
    # components for those cores alone.
    tick_word = 8 + 18 * 8 + 4 * 64 + 14 * 16
    words = list(struct.unpack(f'<{host.CAUSE_BYTES // 8}Q', original))
    words[tick_word + 5], words[tick_word + 6] = 0x11, 0x01
    for target in range(8):
        row = tick_word + 8 + 14 * target
        if not 0x11 >> target & 1:
            words[row:row + 4] = [0] * 4
            words[row + 12:row + 14] = [0, 0]
        if target:
            words[row + 4:row + 8] = [0] * 4
    local_cause = struct.pack(f'<{len(words)}Q', *words)
    tick = host.decode_latency_cause(local_cause, 24000000, 4, 0x11, 0x01)['tick']
    assert tick['release_mask'] == 0x11 and tick['targets'][4]['release_cycles'] == 1000
    assert tick['targets'][5]['release_cycles'] == 0 and tick['targets'][4]['deadline_scan_cycles'] == 0
    harness.refused(lambda: host.decode_latency_cause(local_cause, 24000000, 4), 'complete correlated', ValueError)
    stray = bytearray(local_cause)
    struct.pack_into('<Q', stray, (tick_word + 8 + 14 * 5) * 8, 1300)
    harness.refused(lambda: host.decode_latency_cause(bytes(stray), 24000000, 4, 0x11, 0x01), 'outside its masks',
                    ValueError)
    cases.append("a local timer tick decodes with its masks and refuses all-eight masks or a component outside them")
    # The wake build grants EL0 event counter reads, so its cause rows carry PMUSERENR 12, and only it may.
    harness.refused(lambda: host.decode_latency_cause(original, 24000000, 12), 'cause core', ValueError)
    granted = bytearray(original)
    for core in range(8):
        struct.pack_into('<Q', granted, (8 + core * 18 + 4) * 8, 12)
    assert host.decode_latency_cause(bytes(granted), 24000000, 12)['cores'][0]['userenr'] == 12
    harness.refused(lambda: decode(granted), 'cause core', ValueError)
    cases.append('PMUSERENR 12 is accepted only from the wake segment build')

    words = [host.WORKLOAD_MAGIC, 0xf0] + [0] * 22
    words[8:14] = [10_000_500, 9_000_000, 200, 13_072_500, 12_024_000, 216]
    def quiet():
        return host.decode_quiet_cpu0(words, 10_000_000, 24_000_000)
    assert quiet()['wfi_percent'] is None
    words[22:] = [3_000_000, 2_940_000]
    assert host.peel_workload_report(prefix + host.WORKLOAD_REPORT.pack(*words)) == (prefix, tuple(words))
    assert (quiet()['timer_irqs_per_second'], quiet()['wfi_percent']) == (125.0, 98.0)
    words[23] = words[22] + 1
    harness.refused(quiet, 'WFI interval', ValueError)
    cases.append('quiet CPU0 timer rate and optional wait time')

    (out / 'cause-synthetic.bin').write_bytes(original)
    (out / 'ping-synthetic.bin').write_bytes(ping)
    (out / 'result.json').write_text(json.dumps({'passed': True, 'cases': cases,
        'scope': 'binary decoding and measurement completeness; no physical timing evidence'}, indent=2) + '\n')
    print(f'PASS latency cause decoder: {len(cases)} cases')


if __name__ == '__main__':
    main()
