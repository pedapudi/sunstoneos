#!/usr/bin/env python3
"""Host side of pin-rt: decode the result record of apps/pin-rt/main.c and judge it against docs/designs/header-gpio-pwm.md.

All times are system-counter ticks (24 MHz). The PWM cases are measured two ways through the pad's own input paths: the GPIO data
register read back to back (the pad watch) and the channel's capture input.
"""
import struct

HEADER = struct.Struct('<QIIII')
STATS = struct.Struct('<8I40I')
PWM_HEAD = struct.Struct('<14I')
PWM_INFO = struct.Struct('<10I')
PWM_CAP = struct.Struct('<4I')
PWM_TAIL = struct.Struct('<6I')
EDGE = struct.Struct('<QII')
KEPT = 16
PWM_CASES = 8
GPIO = struct.Struct('<19I')
EDGE_RUN_HEAD = struct.Struct('<8I')
MAGIC = 0x31545249505F5F31
TICKS_PER_US = 24
PWM_HEAD_FIELDS = ('period_ns', 'duty_ns', 'flags', 'open_status', 'close_status', 'info_status', 'capture_status', 'watch_status',
                   'pad_before', 'pad_after', 'taken', 'rising', 'falling', 'reserved')
INFO_FIELDS = ('channel', 'prescale', 'period_ticks', 'active_ticks', 'period_ns', 'duty_ns', 'per', 'pcr', 'ppr', 'pcgr')
CAP_FIELDS = ('low_lock', 'status', 'cer', 'cier')
TAIL_FIELDS = ('period_min', 'period_mean', 'period_max', 'high_min', 'high_mean', 'high_max')
STATS_FIELDS = ('samples', 'overflow', 'p50', 'p90', 'p99', 'p999', 'max', 'min')
EDGES_AT = (PWM_HEAD.size + PWM_INFO.size + PWM_CAP.size + PWM_TAIL.size + 7) // 8 * 8   # the edges hold 64-bit counters
PWM_SIZE = EDGES_AT + KEPT * EDGE.size
GPIO_SIZE = (GPIO.size + 7) // 8 * 8 + 8 * EDGE.size
EDGE_SIZE = EDGE_RUN_HEAD.size + 2 * STATS.size
GINFO = struct.Struct('<17I')
GINFO_FIELDS = ('phase', 'fault', 'fault_detail', 'acquire', 'write', 'irq', 'release', 'interrupts', 'strays', 'events',
               'lost', 'mux', 'pull', 'dat', 'eint_cfg', 'eint_ctl', 'eint_sta')
DIAG_SIZE = 7 * GINFO.size + 8 * 3 * 4
CURVE_POINTS = 9
TOGGLES = 1000
CURVE = struct.Struct('<I')
SAMPLE = struct.Struct('<4I')
LOAD_AT = ((HEADER.size + 7) // 8 * 8 + PWM_CASES * PWM_SIZE + GPIO_SIZE + 2 * EDGE_SIZE + DIAG_SIZE + 7) // 8 * 8   # 64-bit counts
SIZE = (LOAD_AT + 64 + CURVE_POINTS * (CURVE.size + STATS.size) + TOGGLES * SAMPLE.size + 7) // 8 * 8


def _stats(payload, offset):
    v = STATS.unpack_from(payload, offset)
    out = dict(zip(STATS_FIELDS, v[:8]))
    out['hist'] = list(v[8:])
    return out


def _edges(payload, offset, n):
    return [dict(zip(('ticks', 'level', 'reserved'), EDGE.unpack_from(payload, offset + i * EDGE.size))) for i in range(n)]


def decode(payload):
    if len(payload) != SIZE:
        raise ValueError(f'pin-rt result is {len(payload)} bytes, not {SIZE}.')
    magic, version, pwm_cases, edge_runs, failed = HEADER.unpack_from(payload)
    if magic != MAGIC or version != 1:
        raise ValueError('pin-rt result has an unknown header.')
    offset = (HEADER.size + 7) // 8 * 8
    pwm = []
    for i in range(PWM_CASES):
        o = offset
        c = dict(zip(PWM_HEAD_FIELDS, PWM_HEAD.unpack_from(payload, o)))
        o += PWM_HEAD.size
        c['info'] = dict(zip(INFO_FIELDS, PWM_INFO.unpack_from(payload, o)))
        o += PWM_INFO.size
        c['capture'] = dict(zip(CAP_FIELDS, PWM_CAP.unpack_from(payload, o)))
        o += PWM_CAP.size
        c.update(zip(TAIL_FIELDS, PWM_TAIL.unpack_from(payload, o)))
        c['edges'] = _edges(payload, offset + EDGES_AT, KEPT)
        if i < pwm_cases:
            pwm.append(c)
        offset += PWM_SIZE
    v = GPIO.unpack_from(payload, offset)
    gpio = {'open_out': v[0], 'write_levels': list(v[1:5]), 'read_levels': list(v[5:9]), 'out_status': v[9], 'close_out': v[10],
            'open_in': v[11], 'pull_up_level': v[12], 'pull_down_level': v[13], 'in_status': v[14], 'close_in': v[15],
            'watch_taken': v[16], 'watch_status': v[17]}
    gpio['settle'] = _edges(payload, offset + (GPIO.size + 7) // 8 * 8, 8)
    offset += GPIO_SIZE
    edge = []
    for i in range(2):
        r = dict(zip(('load', 'open_status', 'close_status', 'toggles', 'events', 'wrong_level', 'lost', 'status'),
                     EDGE_RUN_HEAD.unpack_from(payload, offset)))
        r['trigger'] = _stats(payload, offset + EDGE_RUN_HEAD.size)
        r['wake'] = _stats(payload, offset + EDGE_RUN_HEAD.size + STATS.size)
        if i < edge_runs:
            edge.append(r)
        offset += EDGE_SIZE
    diag = {}
    for name in ('out_after', 'in_up', 'in_down', 'edge_open', 'edge_early', 'edge_end', 'pwm_open'):
        diag[name] = dict(zip(GINFO_FIELDS, GINFO.unpack_from(payload, offset)))
        offset += GINFO.size
    diag['toggle_levels'] = [list(struct.unpack_from('<3I', payload, offset + 12 * i)) for i in range(8)]
    offset += 8 * 12
    offset = (offset + 7) // 8 * 8
    load_passes = list(struct.unpack_from('<8Q', payload, offset))
    offset += 64
    curve = []
    for i in range(CURVE_POINTS):
        curve.append({'sleep_us': CURVE.unpack_from(payload, offset)[0], 'lateness': _stats(payload, offset + CURVE.size)})
        offset += CURVE.size + STATS.size
    samples = [dict(zip(('wake', 'slept', 'gap', 'tick_changed'), SAMPLE.unpack_from(payload, offset + i * SAMPLE.size)))
               for i in range(TOGGLES)]
    decoded = {'curve': curve, 'idle_samples': samples, 'diag': diag, 'pwm': pwm, 'gpio': gpio, 'edge': edge, 'load_passes': load_passes, 'failed': failed}
    decoded['summary'] = '\n'.join(summary(decoded))
    return decoded


def _us(t):
    return t / TICKS_PER_US


def _stat(s):
    return (f"{s['samples']} samples, p50 {_us(s['p50']):.2f} p90 {_us(s['p90']):.2f} p99 {_us(s['p99']):.2f} "
            f"p99.9 {_us(s['p999']):.2f} max {_us(s['max']):.2f} us (min {_us(s['min']):.2f})")


def summary(decoded):
    lines = []
    for c in decoded['pwm']:
        i = c['info']
        cap = c['capture']
        lines.append(f"pwm {c['period_ns']} ns / {c['duty_ns']} ns: programmed {i['period_ns']} / {i['duty_ns']} ns "
                     f"(prescale {i['prescale']}, {i['period_ticks']} ticks, {i['active_ticks']} active); pad before open {c['pad_before']}, "
                     f"after close {c['pad_after']}")
        lines.append(f"  pad watch: {c['taken']} samples, {c['rising']} rising, {c['falling']} falling; period "
                     f"{c['period_min'] * 1000 / TICKS_PER_US:.0f} / {c['period_mean'] * 1000 / TICKS_PER_US:.0f} / "
                     f"{c['period_max'] * 1000 / TICKS_PER_US:.0f} ns (min/mean/max), high {c['high_min'] * 1000 / TICKS_PER_US:.0f} / "
                     f"{c['high_mean'] * 1000 / TICKS_PER_US:.0f} / {c['high_max'] * 1000 / TICKS_PER_US:.0f} ns")
        lines.append(f"  capture: low {cap['low_lock']} ticks of {i['prescale']}/24 us, status {cap['status']:#x}, "
                     f"CER {cap['cer']:#x} CIER {cap['cier']:#x}; PER {i['per']:#x} PCR {i['pcr']:#x} PPR {i['ppr']:#x} PCGR {i['pcgr']:#x}")
    g = decoded['gpio']
    lines.append(f"gpio output: wrote {g['write_levels']} read {g['read_levels']}; input pull-up {g['pull_up_level']}, pull-down "
                 f"{g['pull_down_level']}; pad edges after the pull switch {g['watch_taken']}")
    for r in decoded['edge']:
        lines.append(f"edge [load {r['load']}]: {r['events']} events for {r['toggles']} pull toggles, {r['wrong_level']} wrong level, {r['lost']} lost")
        lines.append(f"  pull write to handler stamp: {_stat(r['trigger'])}")
        lines.append(f"  handler stamp to application wake: {_stat(r['wake'])}")
    for name, d in decoded['diag'].items():
        if name == 'toggle_levels':
            lines.append(f"pad right after the pull write, 100 us later: {d}")
        else:
            lines.append(f"diag {name}: " + ' '.join(f"{k}={v:#x}" if k in ('mux', 'pull', 'dat', 'eint_cfg', 'eint_ctl', 'eint_sta') else f"{k}={v}" for k, v in d.items()))
    slow = [(i, x) for i, x in enumerate(decoded['idle_samples']) if x['wake'] > 20 * TICKS_PER_US]
    lines.append(f"idle run: {len(slow)} of {len(decoded['idle_samples'])} wakes over 20 us; each: index, wake us, slept us, gap us, tick changed")
    for i, x in slow:
        lines.append(f"  {i}: {_us(x['wake']):.1f} {_us(x['slept']):.1f} {_us(x['gap']):.1f} {x['tick_changed']}")
    for c in decoded['curve']:
        lines.append(f"idle {c['sleep_us']} us: timed wait lateness {_stat(c['lateness'])}")
    lines.append(f"load passes by core 0 to 7: {decoded['load_passes']}")
    return lines


def failures(decoded):
    out = []
    if decoded['failed'] or len(decoded['pwm']) != PWM_CASES or len(decoded['edge']) != 2:
        out.append(f"failed flag {decoded['failed']}, {len(decoded['pwm'])} pwm cases, {len(decoded['edge'])} edge runs")
    for c in decoded['pwm']:
        tag = f"pwm {c['period_ns']}/{c['duty_ns']}"
        if c['open_status'] != 1 or c['close_status'] != 1 or c['info_status'] != 1:
            out.append(f"{tag}: open {c['open_status']} info {c['info_status']} close {c['close_status']}")
            continue
        i = c['info']
        if abs(i['period_ns'] - c['period_ns']) > c['period_ns'] // 100 + 42 or abs(i['duty_ns'] - c['duty_ns']) > c['period_ns'] // 100 + 42:
            out.append(f"{tag}: programmed {i['period_ns']}/{i['duty_ns']} ns")
        cap = c['capture']
        if c['capture_status'] != 1 or cap['status']:
            out.append(f"{tag}: the capture input did not complete: call {c['capture_status']} status {cap['status']:#x}")
        else:
            # The capture counter runs at the channel's clock; its latch reads 3 ticks above the programmed low time in every run.
            low = i['period_ticks'] - i['active_ticks']
            slack = 8 + (i['period_ticks'] // 200)
            if abs(cap['low_lock'] - low) > slack:
                out.append(f"{tag}: capture low {cap['low_lock']} ticks, programmed {low}")
        if c['taken'] > 1:
            period = c['period_mean'] * 1000 / TICKS_PER_US
            high = c['high_mean'] * 1000 / TICKS_PER_US
            if abs(period - i['period_ns']) > i['period_ns'] * 0.02 + 1500:
                out.append(f"{tag}: pad watch period {period:.0f} ns, programmed {i['period_ns']} ns")
            if abs(high - i['duty_ns']) > i['period_ns'] * 0.02 + 1500:
                out.append(f"{tag}: pad watch high time {high:.0f} ns, programmed {i['duty_ns']} ns")
    g = decoded['gpio']
    if g['open_out'] != 1 or g['out_status'] or g['write_levels'] != g['read_levels'] or g['close_out'] != 1:
        out.append(f"gpio output: open {g['open_out']} status {g['out_status']:#x} wrote {g['write_levels']} read {g['read_levels']}")
    if g['open_in'] != 1 or g['in_status'] or g['pull_up_level'] != 1 or g['pull_down_level'] != 0 or g['close_in'] != 1:
        out.append(f"gpio input: open {g['open_in']} status {g['in_status']:#x} pull-up level {g['pull_up_level']} "
                   f"pull-down level {g['pull_down_level']}")
    for r in decoded['edge']:
        tag = f"edge load {r['load']}"
        if r['open_status'] != 1 or r['close_status'] != 1 or r['status']:
            out.append(f"{tag}: open {r['open_status']} close {r['close_status']} status {r['status']:#x}")
        if r['events'] != r['toggles'] or r['wrong_level'] or r['lost']:
            out.append(f"{tag}: {r['events']} events for {r['toggles']} toggles, {r['wrong_level']} wrong, {r['lost']} lost")
    return out


if __name__ == '__main__':
    import sys
    data = decode(open(sys.argv[1], 'rb').read())
    print(data['summary'])
    problems = failures(data)
    print('\n'.join(problems) if problems else 'PASS: the run matches the prediction')
    sys.exit(1 if problems else 0)
