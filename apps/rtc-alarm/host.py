"""Check both subscribers against the same RTC interrupt and owner completion."""
import struct

TICKS = 24_000_000


def calendar(p, offset):
    day, h, m, s, year, month, date = struct.unpack_from('<7I', p, offset)
    return {'seconds': day * 86400 + h * 3600 + m * 60 + s,
            'time': f'{year:04}-{month:02}-{date:02} {h:02}:{m:02}:{s:02}'}


def decode(p):
    if len(p) != 376:
        raise ValueError(f'Expected a 376-byte RTC report, received {len(p)} bytes')
    magic, version, failed, step, fault = struct.unpack_from('<Q4I', p)
    if magic != 0x315f4d4c4152435f or version != 2:
        raise ValueError('Unknown RTC report header')
    source, = struct.unpack_from('<I', p, 72)
    status, seconds = struct.unpack_from('<iI', p, 192)
    day, hms, arm, irq, done, count = struct.unpack_from('<IIQQQI', p, 256)
    target = day * 86400 + (hms >> 16) * 3600 + ((hms >> 8) & 63) * 60 + (hms & 63)
    out = dict(failed=failed, step=step, service_fault=fault, source=source,
               initial=calendar(p, 24), armed=calendar(p, 200), terminal=calendar(p, 228),
               final=calendar(p, 344), status=status, seconds=seconds, target=target,
               arm_ticks=arm, irq_ticks=irq, done_ticks=done, irq_count=count,
               alarm_wait_s=(irq - arm) / TICKS, alarm_latency_ms=(done - irq) / 24000)
    for name, offset in (('main', 296), ('worker', 320)):
        start, wake, seen = struct.unpack_from('<3Q', p, offset)
        out[name] = dict(start=start, wake=wake, irq=seen, wake_after_done_us=(wake - done) / 24)
    return out


def failures(d):
    if d['failed'] or d['service_fault'] or d['step'] != 9:
        return [f"RTC step {d['failed'] or d['step']}, service fault {d['service_fault']}"]
    errors = []
    if d['source'] not in (1, 2):
        errors.append('Unknown RTC source')
    if (d['status'], d['seconds'], d['irq_count']) != (1, 3, 1) or not 2.5 <= d['alarm_wait_s'] <= 6:
        errors.append('Expected one interrupt for the three-second alarm')
    if not d['armed']['seconds'] < d['target'] <= d['terminal']['seconds'] <= d['final']['seconds']:
        errors.append('Calendar did not reach the target')
    for name in ('main', 'worker'):
        w = d[name]
        if not (w['irq'] == d['irq_ticks'] and d['arm_ticks'] <= w['start'] < w['irq']
                <= d['done_ticks'] <= w['wake'] < w['start'] + 8 * TICKS):
            errors.append(f'{name} did not wait across the interrupt and wake before timeout')
    return errors
