#!/usr/bin/env python3
"""Decode the result of the accel-overlap application (result.h: struct accel_overlap_result, or struct
accel_overlap_sweep_result from the streaming sweep build) and compare it with the ranges the run's hypothesis predicted
(docs/designs/concurrent-accel.md). This module never opens a board."""
import struct

MAGIC = 0x4c564f41
VERSION = 1
BYTES = 1200
SWEEP_VERSION = 2
SWEEP_BYTES = 1488
SUSTAINED_VERSION = 12
REGISTER_VERSION = 13
PI_VERSION = 14
SUSTAINED_PHASE = 3  # both accelerators with all five workers
SUSTAINED_SECONDS = 60
PROGRESS = struct.Struct('<8I')
V7_BYTES = SWEEP_BYTES + SUSTAINED_SECONDS * PROGRESS.size
V9_BYTES = V7_BYTES + 96
V10_BYTES = V9_BYTES + 144
V11_BYTES = V9_BYTES + 256
SUSTAINED_BYTES = V9_BYTES + 288
CONTROL_RELEASES = SUSTAINED_SECONDS * 1000
PI_SAMPLE = struct.Struct('<Hh')
PI_BYTES = SUSTAINED_BYTES + CONTROL_RELEASES * PI_SAMPLE.size
HISTOGRAM_TICKS = 16384 * 2  # two ticks per bucket in main.c
THERMAL_VERSION = 8
THERMAL_BYTES = 1496
THERMAL_MARK = struct.Struct('<3Q6I2i2I')
THERMAL_NAMES = ('heat', 'replay')
LARGE_VERSION = 3
# The four-elements-per-lane GPU run (ACCEL_OVERLAP_WIDTH): the larger-job layout with only phase 0, the GPU alone.
WIDTH_VERSION = 4
LARGE_BYTES = 2944
# The NSI counter periods (ACCEL_OVERLAP_COUNTERS): the larger-job layout with eight phases, followed by the counter
# record (result.h: struct accel_overlap_counter_result). Each phase counts five 100 ms periods on both ports.
COUNTERS_VERSION = 6
COUNTERS_BYTES = 2944 + 88 + 8 * 808
COUNTER_NAMES = ('idle', 'gpu-per-lane', 'gpu-once', 'npu-w176', 'npu-w128', 'npu-w144s320', 'npu-w256', 'core-2')
COUNTER_DEVICES = (0, 1, 1, 2, 2, 2, 2, 4)
COUNTER_MODES = (0, 0, 0, 0, 0, 0, 0, 0x01)
COUNTER_PHASE_MODES = (0, 1, 0, 0, 1, 2, 3, 0)   # the GPU mode or the NPU graph index (main.c, counter_modes)
NPU_WIDTHS = {'npu-w176': 176, 'npu-w128': 128, 'npu-w144s320': 144, 'npu-w256': 256}
PERIODS = 5
PERIOD_TICKS = 2400000   # 60,000,000 cycles of the 600 MHz NSI clock: 100 ms
COUNTER_WORDS = ('rq_rd', 'rq_wr', 'dt_rd', 'dt_wr', 'la_rd', 'la_wr')
COUNTER_PORTS = (6, 18)
DATA_UNIT = 16           # bytes per data count of an initiator port (sun60iw2p1.dtsi ia_pmu_data_unit)
LARGE_PHASES = 9
LARGE_NAMES = ('gpu-alone', 'npu-alone', 'none', 'core-2', 'core-7', 'cores-2-4', 'cores-2-5-7', 'core-2-x3', 'core-7-x3')
LARGE_DEVICES = (1, 2, 3, 7, 7, 7, 7, 7, 7)
LARGE_MODES = (0, 0, 0, 0x01, 0x10, 0x07, 0x1f, 0x101, 0x110)
# Stage-1b losses in percent (docs/evidence/latency.jsonl, entry 1794709286170370328-b5d81897): small jobs, both devices.
STAGE_1B_LOSS = {'core-2': {'gpu': 25.4, 'npu': 11.42}, 'core-7': {'gpu': 32.54, 'npu': 29.26},
                 'cores-2-4': {'gpu': 51.12, 'npu': 48.07}, 'cores-2-5-7': {'gpu': 51.09, 'npu': 53.01}}
PHASES = 5
TICKS_PER_US = 24
NAMES = ('gpu-alone', 'npu-alone', 'gpu-npu', 'gpu-npu-stream', 'pll-cycles')
DEVICES = (1, 2, 3, 7, 15)
BUDGET_US = {'gpu': 1000.0, 'npu': 1000.0}
# The sweep's streaming sets (bit w: the worker on core 2, 3, 4, 5, 7 for w = 0..4).
SWEEP_NAMES = ('none', 'core-2', 'cores-2-4', 'cores-2-5-7', 'core-7')
SWEEP_MASKS = (0x00, 0x01, 0x07, 0x1f, 0x10)
# The ceiling for the arbitration rule: the most DRAM traffic one stream has moved, one A76 copy reading and writing 11.7 GB/s
# (docs/evidence/latency.jsonl, the bandwidth records the stage-1b hypothesis cites).
CEILING_GB_PER_SECOND = 11.7


def us(ticks):
    return None if ticks == 0xffffffff else round(ticks / TICKS_PER_US, 3)


def distribution(raw, at):
    return distribution_us(*struct.unpack_from('<8I', raw, at))


def distribution_us(count, missing, overflow, low, p50, p99, p999, high):
    return {'count': count, 'missing': missing, 'overflow': overflow, 'min_us': us(low) if count + overflow else None,
            'p50_us': us(p50), 'p99_us': us(p99), 'p999_us': us(p999), 'max_us': us(high)}


def device(raw, at, *, raw_ticks=False):
    serial, pipelined, depth, mismatches, ticks = struct.unpack_from('<4IQ', raw, at + 64)
    return {'wake': distribution(raw, at), 'trip': distribution(raw, at + 32), 'serial_jobs': serial,
            **({'pipelined_ticks': ticks} if raw_ticks else {}),
            'pipelined_jobs': pipelined, 'depth': depth, 'mismatches': mismatches,
            'jobs_per_second': round(pipelined * TICKS_PER_US * 1e6 / ticks, 1) if ticks else None}


def clock(clock0, clock1):
    return {'cpu_l_mhz': clock0 & 0xffff, 'cpu_b_mhz': clock0 >> 16 & 0xffff, 'cpu_l_mv': clock1 & 0xffff,
            'cpu_b_mv': clock1 >> 16 & 0xffff, 'dsu_mhz': clock1 >> 32 & 0xffff}


def decode(raw):
    if len(raw) == LARGE_BYTES:
        return decode_large(raw)
    if len(raw) == COUNTERS_BYTES:
        return decode_counters(raw)
    versions = {BYTES: VERSION, SWEEP_BYTES: SWEEP_VERSION, V7_BYTES: 7, V9_BYTES: 9,
                V10_BYTES: 10, V11_BYTES: 11, SUSTAINED_BYTES: SUSTAINED_VERSION,
                THERMAL_BYTES: THERMAL_VERSION, PI_BYTES: PI_VERSION}
    if len(raw) not in versions:
        raise ValueError(f'Unexpected result length of {len(raw)} bytes.')
    magic, version, size, phases, clock0, clock1 = struct.unpack_from('<4I2Q', raw, 0)
    thermal = version == THERMAL_VERSION
    registers = version in (REGISTER_VERSION, PI_VERSION)
    if version == REGISTER_VERSION:
        versions[SUSTAINED_BYTES] = REGISTER_VERSION
    sustained = registers or version in (7, 9, 10, 11, SUSTAINED_VERSION)
    sweep = sustained or version == SWEEP_VERSION
    names, devices_by_phase = NAMES, DEVICES
    if thermal:
        names, devices_by_phase = THERMAL_NAMES, (7, 3)
    elif sweep:
        names, devices_by_phase = SWEEP_NAMES, tuple(7 if mask else 3 for mask in SWEEP_MASKS)
    if (magic, version, size, phases) != (MAGIC, versions[len(raw)], len(raw), len(names)):
        raise ValueError('The result header differs (a failure record, or another image).')
    initial_top, final_top, workers, worker_bytes = struct.unpack_from('<4I', raw, 32)
    (reference, diff, last, unlocked, writes, in_flight, completions, first_site, first_word, cycles, cycle_mismatches,
     close_ticks, open_ticks) = struct.unpack_from('<4I3Q4I2Q', raw, 48)
    pll = {'reference': '0x%08x' % reference, 'diff': '0x%08x' % diff, 'last': '0x%08x' % last, 'unlocked': unlocked,
           'writes': writes, 'writes_in_flight': in_flight, 'completion_reads': completions, 'first_site': first_site,
           'first_word': '0x%08x' % first_word, 'cycles': cycles, 'cycle_mismatches': cycle_mismatches,
           'close_ms_max': round(close_ticks / TICKS_PER_US / 1000, 3), 'open_ms_max': round(open_ticks / TICKS_PER_US / 1000, 3)}
    result = {'clock': clock(clock0, clock1),
              'initial_top': initial_top, 'final_top': final_top, 'stream_workers': workers,
              'stream_bytes_per_worker': worker_bytes, 'pll': pll, 'phases': []}
    for i, name in enumerate(names):
        at = 120 + 216 * i
        devices, throttled = struct.unpack_from('<2I', raw, at)
        overlap, ticks, sweeps, stream_ticks = struct.unpack_from('<4Q', raw, at + 184)
        expected = devices_by_phase[i]
        if devices != expected:
            raise ValueError('Phase %d ran devices 0x%x, not 0x%x.' % (i, devices, expected))
        phase = {'name': name, 'devices': devices, 'throttled': throttled,
                 'gpu': device(raw, at + 8, raw_ticks=sustained or thermal),
                 'npu': device(raw, at + 96, raw_ticks=sustained or thermal),
                 'overlap': overlap, 'ms': round(ticks / TICKS_PER_US / 1000, 3),
                 'stream_sweeps': sweeps,
                 'stream_gb_per_second': round(sweeps * worker_bytes * 2 * TICKS_PER_US * 1e6 / stream_ticks / 1e9, 2)
                 if stream_ticks else None}
        if sustained or thermal:
            phase['ticks'], phase['stream_ticks'] = ticks, stream_ticks
        result['phases'].append(phase)
    if thermal:
        result['thermal'] = decode_thermal(raw, result)
        return result
    if sweep:
        return decode_sweep(raw, result, registers)
    result['checks'] = checks(result)
    result['in_range'] = all(c['ok'] for c in result['checks'])
    return result


def decode_sweep(raw, result, registers):
    (result['chase_lines'],) = struct.unpack_from('<Q', raw, 1200)
    for i, phase in enumerate(result['phases']):
        at = 1208 + 56 * i
        mask, per_sample = struct.unpack_from('<2I', raw, at)
        loads, ticks = struct.unpack_from('<2Q', raw, at + 40)
        expected = SWEEP_MASKS[i]
        if registers and i == SUSTAINED_PHASE:
            phase['name'] = 'cores-2-5'
            expected = 0x0f
        if mask != expected:
            raise ValueError('Phase %d streamed with set 0x%x, not 0x%x.' % (i, mask, expected))
        chase = distribution(raw, at + 8)
        ns = lambda k: None if chase[k] is None or not per_sample else round(chase[k] * 1000 / per_sample, 1)
        phase['stream_mask'] = mask
        phase['chase'] = {'samples': chase['count'], 'overflow': chase['overflow'], 'loads_per_sample': per_sample,
                          'loads': loads, 'p50_ns': ns('p50_us'), 'p99_ns': ns('p99_us'), 'max_ns': ns('max_us'),
                          'mean_ns': round(ticks * 1000 / TICKS_PER_US / loads, 1) if loads else None}
        if not mask:
            phase['stream_gb_per_second'] = 0.0
    if len(raw) >= V7_BYTES:
        result['progress'] = sustained_progress(raw, result)
    if len(raw) >= V9_BYTES:
        result['control'] = decode_control(raw)
        if len(raw) >= SUSTAINED_BYTES:
            result['control']['competitor'] = 'registers' if registers else 'stream'
    result['sweep'] = sweep_ratios(result['phases'])
    result['checks'] = sweep_checks(result, predictions=not registers)
    if not registers:  # Stage 1b compares against five streams.
        result['in_range'] = all(c['ok'] for c in result['checks'])
        result['decision'] = sweep_decision(result)
    return result


def sustained_progress(raw, result):
    """Check the observed work independently of the stage-1b performance predictions."""
    second = TICKS_PER_US * 1_000_000
    phase = result['phases'][SUSTAINED_PHASE]
    samples = list(PROGRESS.iter_unpack(raw[SWEEP_BYTES:V7_BYTES]))
    errors = []
    if result['stream_workers'] != 5 or result['stream_bytes_per_worker'] != 4 << 20:
        errors.append('unexpected streaming configuration')
    # A sample follows the first GPU completion at or after each boundary.
    # The last sample includes the drain. Neither may skip into the next second.
    for k, sample in enumerate(samples, 1):
        if not k * second <= sample[0] < (k + 1) * second:
            errors.append(f'sample {k} outside its second')
            break
    ticks, gpu, npu, *completed = samples[-1]
    registers = phase['stream_mask'] == 0x0f
    sweeps = completed[:4] if registers else completed
    if (gpu, npu, sum(sweeps)) != (phase['gpu']['pipelined_jobs'], phase['npu']['pipelined_jobs'], phase['stream_sweeps']):
        errors.append('final counts differ from phase totals')
    # Both engines completed work by the first sample and drained after
    # the common end time. Their individual start times follow the epoch.
    for key in ('gpu', 'npu'):
        if not SUSTAINED_SECONDS * second - samples[0][0] <= phase[key]['pipelined_ticks'] <= ticks:
            errors.append(f'inconsistent {key} duration')
    if not ticks <= phase['stream_ticks'] <= phase['ticks']:
        errors.append('inconsistent stream or phase duration')
    minimum = {}
    for i, name in enumerate(('ticks', 'gpu_jobs', 'npu_jobs', 'cpu2_sweeps', 'cpu3_sweeps', 'cpu4_sweeps',
                              'cpu5_sweeps', 'cpu7_register_batches' if registers else 'cpu7_sweeps')):
        values = [0] + [sample[i] for sample in samples]
        delta, k = min((b - a, k) for k, (a, b) in enumerate(zip(values, values[1:]), 1))
        minimum[name] = delta
        if delta <= 0:
            errors.append(f'{name} did not advance at sample {k}')
    return {'ok': not errors, 'errors': errors, 'intervals': len(samples), 'ticks': ticks,
            'minimum_per_interval': minimum}


def decode_control(raw):
    """Check the 1 kHz ADC measurements separately from the deadlines they measure."""
    skipped, late, over, low, high, wake_tail, response_tail, core = struct.unpack_from('<8I', raw, V7_BYTES)
    samples = CONTROL_RELEASES - skipped
    errors = []
    allowed_cores = (4, 7) if len(raw) == V9_BYTES else (7,)
    if core not in allowed_cores or not low <= high <= 4095:
        errors.append('invalid control core or ADC range')
    if samples <= 0 or max(late, over) > samples:
        errors.append('invalid control release counts')

    def timing(name, offset, tail, exceeded, threshold):
        fields = struct.unpack_from('<8I', raw, offset)
        count, missing, overflow, first, median, p99, p999, last = fields
        if missing or count + overflow != samples:
            errors.append(f'incomplete {name} samples')
        # Percentiles are upper edges of two-tick buckets, capped at the maximum.
        # A rank beyond the histogram has no finite percentile.
        ranks = (median, p99, p999, tail)
        if any((value == 0xffffffff) != (samples - samples // divisor > count)
               for value, divisor in zip(ranks, (2, 100, 1000, 10000))):
            errors.append(f'inconsistent {name} overflow')
        values = [first, *(v for v in ranks if v != 0xffffffff), last]
        if values != sorted(values) or bool(overflow) != (last >= HISTOGRAM_TICKS):
            errors.append(f'invalid {name} distribution')
        if (last >= threshold) != bool(exceeded) or (first >= threshold) != (exceeded == samples) or overflow > exceeded:
            errors.append(f'inconsistent {name} threshold count')
        return dict(distribution_us(*fields), p9999_us=us(tail)), (first, *ranks, last)

    wake, starts = timing('wake', V7_BYTES + 32, wake_tail, over, 10 * TICKS_PER_US + 1)
    response, ends = timing('response', V7_BYTES + 64, response_tail, late, 1000 * TICKS_PER_US)
    if any(end < start for start, end in zip(starts, ends)):
        errors.append('control response precedes wake')
    trace = {}
    if len(raw) >= V10_BYTES:
        trace['segments'] = wake_segments(raw[:SUSTAINED_BYTES], samples, starts, errors)
    if len(raw) == PI_BYTES:
        trace['pi'] = replay_pi(raw[SUSTAINED_BYTES:], samples, low, high, errors)
    return dict(**trace, scheduled=CONTROL_RELEASES, samples=samples, skipped=skipped, late=late, wake_over_10us=over,
                min_code=low, max_code=high, core=core, wake=wake, response=response,
                deadlines_met=not (errors or skipped or late), ok=not errors, errors=errors)


def replay_pi(raw, samples, low, high, errors):
    """Recompute every command from the recorded ADC codes in release order."""
    origin = None
    integral = count = 0
    minimum, maximum = 4096, -1
    lo, hi = 2048, -2049
    for slot, (encoded, command) in enumerate(PI_SAMPLE.iter_unpack(raw)):
        if not encoded and not command:
            continue
        code = encoded - 1
        if not 0 <= code <= 4095:
            errors.append(f'invalid PI sample at release {slot + 1}')
            break
        if origin is None:
            origin = code
        target = origin + (64 if slot % 500 < 250 else -64)
        error = target - code
        integral = max(-131072, min(131072, integral + error))
        expected = max(-2048, min(2047, 2 * error + int(integral / 128)))
        if command != expected:
            errors.append(f'PI command at release {slot + 1} is {command}, expected {expected}')
            break
        count += 1
        minimum, maximum = min(minimum, code), max(maximum, code)
        lo, hi = min(lo, command), max(hi, command)
    if (count, minimum, maximum) != (samples, low, high):
        errors.append('PI replay count or ADC range differs from control summary')
    return dict(matched=count, min_command=lo if count else None, max_command=hi if count else None)


def wake_segments(raw, samples, starts, errors):
    """Preserve the intervals of each slow wake together."""
    if len(raw) == V10_BYTES:
        names = ('dispatch', 'reschedule', 'cleanup')
        header, slot = struct.Struct('<8I'), struct.Struct('<4I')
    elif len(raw) == V11_BYTES:
        names = ('dispatch', 'service', 'save', 'select', 'restore', 'cleanup')
        header, slot = struct.Struct('<15I'), struct.Struct('<7I')
    else:
        names = ('to_vector', 'prologue', 'service', 'save', 'select', 'restore', 'cleanup')
        header, slot = struct.Struct('<16I'), struct.Struct('<8I')
    n = len(names)
    paired, *fields = header.unpack_from(raw, V9_BYTES)
    totals, maxima, reserved = fields[:n], fields[n:2*n], fields[2*n:]
    first, last = starts[0], starts[-1]
    if (any(reserved) or not 0 < paired <= samples or not first * paired <= sum(totals) <= last * paired
            or any(m > last or not m <= t <= m * paired for m, t in zip(maxima, totals))):
        errors.append('invalid wake segment counts or totals')
    tail = []
    seen = set()
    previous = last
    for i, (release, wake, *bounds) in enumerate(slot.iter_unpack(raw[V9_BYTES + header.size:])):
        if i >= samples:
            if release or wake or any(bounds):
                errors.append('unexpected wake tail sample')
            continue
        if not 1 <= release <= CONTROL_RELEASES or release in seen or not first <= wake <= previous or (not i and wake != last):
            errors.append('invalid wake tail slot or order')
        seen.add(release)
        if i == samples // 10000 and min(last, wake | 1) != starts[-2]:
            errors.append('inconsistent wake tail percentile')
        previous = wake
        row = dict(release=release, wake_us=us(wake))
        if bounds != [0xffffffff] * (n - 1):
            parts = [end - start for start, end in zip([0] + bounds, bounds + [wake])]
            if any(not 0 <= v <= m for v, m in zip(parts, maxima)):
                errors.append('invalid wake tail intervals')
            row['segments_us'] = {k: us(v) for k, v in zip(names, parts)}
        tail.append(row)
    matched = sum('segments_us' in row for row in tail)
    if matched > paired or len(tail) - matched > samples - paired:
        errors.append('inconsistent wake tail pairing')
    return dict(paired=paired, unpaired=samples - paired, tail=tail,
                mean_us={k: us(t / paired) if paired else None for k, t in zip(names, totals)},
                max_us={k: us(m) for k, m in zip(names, maxima)})


def decode_thermal(raw, result):
    """Check CPU cooling and queue progress from the four recorded observations."""
    errors = []
    heat, replay = result['phases']
    if any(raw[120 + 2 * 216:BYTES]):
        errors.append('unused thermal phase slots contain data')
    marks = {}
    at = BYTES
    for name in ('before_heat', 'gpu_refused', 'cpu_step', 'cpu_recovered'):
        us, c0, c1, seq, level, seen, passive, stale, cause, big, little, jobs, reserved = THERMAL_MARK.unpack_from(raw, at)
        at += THERMAL_MARK.size
        marks[name] = dict(us=us, clock=clock(c0, c1), transitions=c0 >> 40, sequence=seq, level=level, seen=seen,
                           passive=passive, stale=stale, cause=cause, cpu_b_mc=big, cpu_l_mc=little, npu_jobs=jobs)
        if seen != 31 or stale or reserved or not seq:
            errors.append(f'{name} has incomplete, stale or malformed sensor data')
        if name in ('gpu_refused', 'cpu_step'):
            if level != 1 or cause != 1 or passive not in (1, 8, 9):
                errors.append(f'{name} lacks a CPU-only passive trip')
        elif level or cause or passive:
            errors.append(f'{name} lacks a normal thermal reading')
        # Each CPU clears its own bit below 42 C and can warm again up to
        # the 44 C trip while the other CPU cools.
        for bit, temperature in ((1, big), (8, little)):
            if (passive & bit and temperature < 42000) or (not passive & bit and temperature >= 44000):
                errors.append(f'{name} CPU temperature contradicts the passive mask')
    refused_us, trip, accepted, pending, *sweeps = struct.unpack_from('<Q8I', raw, at)
    before, refused, step, recovered = marks.values()
    if trip != 44000 or max(before['cpu_b_mc'], before['cpu_l_mc']) >= 42000:
        errors.append('incorrect CPU trip or warm baseline')
    if not 0 < before['us'] < refused_us <= refused['us'] < step['us'] < recovered['us']:
        errors.append('thermal observations out of order')
    if not before['sequence'] < refused['sequence'] <= step['sequence'] < recovered['sequence']:
        errors.append('sensor sequence did not advance across thermal level changes')
    top = dict(cpu_l_mhz=1794, cpu_b_mhz=2002, dsu_mhz=1274, cpu_l_mv=1000, cpu_b_mv=1050)
    middle = dict(cpu_l_mhz=1196, cpu_b_mhz=1404, dsu_mhz=910, cpu_l_mv=800, cpu_b_mv=800)
    if before['clock'] != top or step['clock'] != middle or recovered['clock'] != top:
        errors.append('CPU clocks, DSU or programmed voltages missed the top, step or recovery point')
    if not before['transitions'] < step['transitions'] < recovered['transitions']:
        errors.append('missing CPU frequency transitions')
    if before['npu_jobs']:
        errors.append('NPU count is nonzero before heating')
    if step['npu_jobs'] - refused['npu_jobs'] <= 8:
        errors.append('NPU did not complete more than one queue depth after GPU refusal')
    if not step['npu_jobs'] <= recovered['npu_jobs'] == heat['npu']['pipelined_jobs']:
        errors.append('NPU drain differs from heat completions')
    # After the initial fill, every refill follows one collection from depth four.
    if accepted < 4 or accepted != heat['gpu']['pipelined_jobs'] or pending != 3:
        errors.append('GPU acceptance or pending count inconsistent with heat drain')
    if result['initial_top'] != 1 or result['final_top'] != 1:
        errors.append('CPU endpoints missed the top point')
    if result['pll']['unlocked'] or result['pll']['first_site'] or result['pll']['diff'] != '0x00000000':
        errors.append('PLL_NPU watch reported a change or loss of lock')
    if result['stream_workers'] != 5 or not all(sweeps) or sum(sweeps) != heat['stream_sweeps'] or replay['stream_sweeps']:
        errors.append('CPU stream counts disagree with heat or replay')
    for phase, throttled in ((heat, 1), (replay, 0)):
        if phase['throttled'] != throttled or not 0 < phase['overlap'] <= phase['npu']['pipelined_jobs']:
            errors.append(f"{phase['name']} has incorrect throttle or overlap evidence")
        for key in ('gpu', 'npu'):
            d = phase[key]
            if not d['pipelined_jobs'] or not d['pipelined_ticks'] or d['mismatches']:
                errors.append(f"{phase['name']} has missing or incorrect {key} work")
    return dict(marks=marks, refused_us=refused_us, trip_mc=trip, gpu_accepted=accepted, gpu_pending=pending,
                sweeps=sweeps, ok=not errors, errors=errors)


def failures(result):
    """Report trial errors independently of historical rate predictions."""
    return [error for key in ('thermal', 'progress', 'control') if key in result for error in result[key]['errors']]


def sweep_ratios(p):
    """Each phase against the phase without streaming: the job-time ratio of each device (the rate without streaming over the
    rate in the phase), its loss in percent, and the chase median's ratio."""
    out = []
    base = p[0]
    for ph in p:
        row = {'name': ph['name'], 'stream_gb_per_second': ph['stream_gb_per_second']}
        for d in ('gpu', 'npu'):
            b, r = base[d]['jobs_per_second'], ph[d]['jobs_per_second']
            row[d + '_job_time_ratio'] = round(b / r, 3) if b and r else None
            row[d + '_loss_percent'] = round(100 * (1 - r / b), 2) if b and r is not None else None
        b, c = base['chase']['p50_ns'], ph['chase']['p50_ns']
        row['chase_ratio'] = round(c / b, 3) if b and c else None
        for d in ('gpu', 'npu'):
            j = row[d + '_job_time_ratio']
            # How far the device's slowdown is from the loaded DRAM latency's: 0 when it tracks the chase exactly.
            row[d + '_over_chase'] = round(j / row['chase_ratio'] - 1, 3) if j and row['chase_ratio'] else None
        out.append(row)
    return out


def sweep_predictions(p, s, check):
    """Rate and latency predictions for the five-stream sweep only."""
    for i, low, high in ((1, 3, 5), (2, 5, 7), (3, 6.0, 7.0), (4, 7, 10)):
        check('stream gb/s %s' % p[i]['name'], p[i]['stream_gb_per_second'], low, high)
    for i, low, high in ((1, 10, 30), (2, 35, 55), (3, 48, 60), (4, 40, 65)):
        check('npu loss percent %s' % p[i]['name'], s[i]['npu_loss_percent'], low, high)
        g, n = s[i]['gpu_loss_percent'], s[i]['npu_loss_percent']
        check('gpu loss minus npu loss points %s' % p[i]['name'], None if g is None or n is None else round(g - n, 2), -15, 15)
    # The chase median rises with the streaming bandwidth: in bandwidth order, each streaming phase's median is above the
    # previous one's, the first above the phase without streaming.
    order = sorted(range(1, PHASES), key=lambda i: p[i]['stream_gb_per_second'] or 0)
    medians = [p[0]['chase']['p50_ns']] + [p[i]['chase']['p50_ns'] for i in order]
    check('chase median rises with bandwidth', None if None in medians else
          int(all(a < b for a, b in zip(medians, medians[1:]))), 1, 1)
    for i in range(1, PHASES):
        check('npu job time over chase ratio %s' % p[i]['name'], s[i]['npu_over_chase'], -0.25, 0.25)


def sweep_checks(r, predictions):
    out = []

    def check(name, value, low=None, high=None):
        ok = value is not None and (low is None or value >= low) and (high is None or value <= high)
        out.append({'name': name, 'value': value, 'low': low, 'high': high, 'ok': ok})

    p, s = r['phases'], r['sweep']
    if predictions:
        sweep_predictions(p, s, check)
    for i in range(PHASES):
        check('chase samples %s' % p[i]['name'], p[i]['chase']['samples'], 1000)
        check('chase overflow %s' % p[i]['name'], p[i]['chase']['overflow'], 0, 0)
        check('npu completions with a gpu job in flight %s' % p[i]['name'], p[i]['overlap'], 1000)
        for d in ('gpu', 'npu'):
            check('%s pipelined jobs %s' % (d, p[i]['name']), p[i][d]['pipelined_jobs'], 1000)
    check('chase cycle lines', r['chase_lines'], 262144, 262144)
    if 'progress' in r:
        check('short phase longest ms', max(ph['ms'] for i, ph in enumerate(p) if i != SUSTAINED_PHASE), None, 3000)
    else:
        check('phase longest ms', max(ph['ms'] for ph in p), None, 3000)
    check('mismatches', sum(ph[d]['mismatches'] for ph in p for d in ('gpu', 'npu')), 0, 0)
    check('pll_npu unlocked reads', r['pll']['unlocked'], 0, 0)
    check('pll_npu first differing site', r['pll']['first_site'], 0, 0)
    check('throttled phases', sum(1 for ph in p if ph['throttled']), 0, 0)
    check('top point at start and end', r['initial_top'] + r['final_top'], 2, 2)
    return out


def sweep_decision(r):
    """The stage-1b decision rule. Saturation: the cores 2-4 and stage-1 streaming totals are within 15% of the larger, and
    every streaming phase's job time ratio (both devices) is within 25% of its chase ratio. Arbitration: a device's job time
    ratio is more than 1.5 times its chase ratio in a phase, or core 2 alone costs a device more than 30% while it streams
    less than half the ceiling."""
    p, s = r['phases'], r['sweep']
    a, b = p[2]['stream_gb_per_second'], p[3]['stream_gb_per_second']
    totals_close = bool(a and b and abs(a - b) <= 0.15 * max(a, b))
    tracks = all(s[i][d + '_over_chase'] is not None and abs(s[i][d + '_over_chase']) <= 0.25
                 for i in range(1, PHASES) for d in ('gpu', 'npu'))
    exceeds = [(p[i]['name'], d) for i in range(1, PHASES) for d in ('gpu', 'npu')
               if s[i][d + '_over_chase'] is not None and s[i][d + '_over_chase'] > 0.5]
    core2 = [d for d in ('gpu', 'npu') if (s[1][d + '_loss_percent'] or 0) > 30 and
             (p[1]['stream_gb_per_second'] or 0) < CEILING_GB_PER_SECOND / 2]
    verdict = 'arbitration' if exceeds or core2 else 'saturation' if totals_close and tracks else 'neither'
    return {'verdict': verdict, 'totals_within_15_percent': totals_close, 'all_track_chase_within_25_percent': tracks,
            'over_chase_by_more_than_50_percent': exceeds, 'core_2_costs_over_30_percent': core2,
            'ceiling_gb_per_second': CEILING_GB_PER_SECOND}


def decode_large(raw, counters=False):
    """The larger-job sweep (struct accel_overlap_large_result), or the first part of the counter calibration."""
    magic, version, size, phases, clock0, clock1 = struct.unpack_from('<4I2Q', raw, 0)
    if counters:
        if (magic, version, size, phases) != (MAGIC, COUNTERS_VERSION, COUNTERS_BYTES, len(COUNTER_NAMES)):
            raise ValueError('The result header differs (a failure record, or another image).')
    elif (magic, size, phases) != (MAGIC, LARGE_BYTES, LARGE_PHASES) or version not in (LARGE_VERSION, WIDTH_VERSION):
        raise ValueError('The result header differs (a failure record, or another image).')
    width = version == WIDTH_VERSION
    names, devices_expected, modes_expected = ((COUNTER_NAMES, COUNTER_DEVICES, COUNTER_MODES) if counters else
                                               (LARGE_NAMES, LARGE_DEVICES, LARGE_MODES))
    initial_top, final_top, workers, worker_bytes = struct.unpack_from('<4I', raw, 32)
    (reference, diff, last, unlocked, writes, in_flight, completions, first_site, first_word, cycles, cycle_mismatches,
     close_ticks, open_ticks) = struct.unpack_from('<4I3Q4I2Q', raw, 48)
    (chase_lines,) = struct.unpack_from('<Q', raw, 120)
    gpu_elements, npu_bytes = struct.unpack_from('<2I', raw, 128)
    r = {'clock': {'cpu_l_mhz': clock0 & 0xffff, 'cpu_b_mhz': clock0 >> 16 & 0xffff, 'cpu_l_mv': clock1 & 0xffff,
                   'cpu_b_mv': clock1 >> 16 & 0xffff, 'dsu_mhz': clock1 >> 32 & 0xffff},
         'initial_top': initial_top, 'final_top': final_top, 'stream_workers': workers,
         'stream_bytes_per_worker': worker_bytes, 'chase_lines': chase_lines, 'gpu_elements': gpu_elements,
         'npu_tensor_bytes': npu_bytes,
         'pll': {'reference': '0x%08x' % reference, 'last': '0x%08x' % last, 'unlocked': unlocked, 'writes': writes,
                 'first_site': first_site, 'first_word': '0x%08x' % first_word}, 'phases': []}
    for i in range(1 if width else len(names)):
        at = 136 + 312 * i
        if counters and not any(raw[at:at + 312]):
            break   # a counter call failed in an earlier phase, so this one did not run
        devices, throttled = struct.unpack_from('<2I', raw, at)
        overlap, ticks, sweeps, stream_ticks = struct.unpack_from('<4Q', raw, at + 184)
        mask, per_sample = struct.unpack_from('<2I', raw, at + 216)
        loads, chase_ticks = struct.unpack_from('<2Q', raw, at + 256)
        mode, slot_jobs = struct.unpack_from('<2I', raw, at + 272)
        plain_sum, plain_max, synced_sum, synced_max = struct.unpack_from('<4Q', raw, at + 280)
        if devices != devices_expected[i] or mode != modes_expected[i] or mask != (mode & 0xff):
            raise ValueError('Phase %d ran devices 0x%x with streaming 0x%x, not 0x%x with 0x%x.' %
                             (i, devices, mode, devices_expected[i], modes_expected[i]))
        chase = distribution(raw, at + 224)
        ns = lambda k: None if chase[k] is None or not per_sample else round(chase[k] * 1000 / per_sample, 1)
        phase = {'name': names[i], 'devices': devices, 'stream_mode': mode, 'throttled': throttled,
                 'gpu': device(raw, at + 8), 'npu': device(raw, at + 96), 'overlap': overlap,
                 'ms': round(ticks / TICKS_PER_US / 1000, 3), 'stream_sweeps': sweeps,
                 'stream_gb_per_second': round(sweeps * worker_bytes * 2 * TICKS_PER_US * 1e6 / stream_ticks / 1e9, 2)
                 if stream_ticks else 0.0,
                 'chase': {'samples': chase['count'], 'overflow': chase['overflow'], 'p50_ns': ns('p50_us'),
                           'p99_ns': ns('p99_us'), 'mean_ns': round(chase_ticks * 1000 / TICKS_PER_US / loads, 1) if loads else None},
                 'slot_jobs': slot_jobs}
        if slot_jobs:
            phase['gpu_slot_job_us'] = round(plain_sum / slot_jobs / TICKS_PER_US, 1)
            phase['gpu_slot_job_synced_us'] = round(synced_sum / slot_jobs / TICKS_PER_US, 1)
            phase['gpu_output_maintenance_us'] = round((synced_sum - plain_sum) / slot_jobs / TICKS_PER_US, 1)
            phase['gpu_output_maintenance_max_us'] = round((synced_max - plain_max) / TICKS_PER_US, 1)
        r['phases'].append(phase)
    if counters:
        if any(raw[136 + 312 * len(names):LARGE_BYTES]):
            raise ValueError('The counter run wrote larger-job phases after its fourth.')
        return r
    if width:
        if any(raw[136 + 312:]):
            raise ValueError('The width run wrote phases after the GPU-alone phase.')
        r['checks'] = width_checks(r)
        r['in_range'] = all(c['ok'] for c in r['checks'])
        return r
    r['losses'] = large_losses(r['phases'])
    r['checks'] = large_checks(r)
    r['in_range'] = all(c['ok'] for c in r['checks'])
    r['decision'] = large_decision(r)
    return r


def decode_period_phase(raw, base):
    """One phase's record (struct accel_overlap_period_phase): per bank the latched count of each period, the bracket
    that shows each sample lies on the right side of its period end, and the jobs that belong to each period."""
    status, clear0, clear1, mode = struct.unpack_from('<4I', raw, base)
    begin = struct.unpack_from('<4I', raw, base + 16)
    gpu_at_begin, npu_at_begin, samples, _ = struct.unpack_from('<4I', raw, base + 32)
    start, first_begin, end = struct.unpack_from('<3Q', raw, base + 48)
    value = struct.unpack_from('<12I', raw, base + 72)
    held = struct.unpack_from('<12I', raw, base + 120)
    sample = lambda at: dict(zip(('ticks', 'gpu_jobs', 'npu_jobs', 'status'), struct.unpack_from('<4I', raw, at)),
                             value=struct.unpack_from('<12I', raw, at + 16))
    pre = [sample(base + 168 + 64 * k) for k in range(PERIODS)]
    post = [sample(base + 168 + 64 * (PERIODS + k)) for k in range(PERIODS)]
    q = {'status': status, 'clear_readback': ['0x%08x' % clear0, '0x%08x' % clear1], 'mode': mode, 'samples': samples,
         'begin_us': [[round(begin[2 * b + i] / TICKS_PER_US, 1) for i in (0, 1)] for b in (0, 1)],
         'ms': round((end - start) / TICKS_PER_US / 1000, 3) if end > start else None,
         'warm_ms': round((first_begin - start) / TICKS_PER_US / 1000, 3) if first_begin > start else None}
    if samples != 2 * PERIODS:
        return q
    # Every enable lies inside its BEGIN call: period k ends between begin[0][0] + k periods and begin[1][1] + k periods.
    early, late = begin[0], begin[3]
    q['bracket'] = {'pre_before_end': all(pre[k]['ticks'] < early + (k + 1) * PERIOD_TICKS for k in range(PERIODS)),
                    'post_after_end': all(post[k]['ticks'] > late + (k + 1) * PERIOD_TICKS for k in range(PERIODS)),
                    'pre_ms_before_end': round(min(early + (k + 1) * PERIOD_TICKS - pre[k]['ticks']
                                                   for k in range(PERIODS)) / TICKS_PER_US / 1000, 3),
                    'post_ms_after_end': round(min(post[k]['ticks'] - late - (k + 1) * PERIOD_TICKS
                                                   for k in range(PERIODS)) / TICKS_PER_US / 1000, 3)}
    # Jobs at each period end, interpolated between its pre and post samples; the jobs of period k are the difference.
    end_at = lambda k: (early + late) / 2 + k * PERIOD_TICKS
    def jobs(device):
        at = [gpu_at_begin if device == 'gpu_jobs' else npu_at_begin]
        for k in range(PERIODS):
            a, b = pre[k], post[k]
            span = b['ticks'] - a['ticks']
            f = (end_at(k + 1) - a['ticks']) / span if span > 0 else 0
            at.append(a[device] + f * (b[device] - a[device]))
        return [round(y - x, 2) for x, y in zip(at, at[1:])]
    q['jobs_per_period'] = {'gpu': jobs('gpu_jobs'), 'npu': jobs('npu_jobs')}
    for b, port in enumerate(COUNTER_PORTS):
        words = lambda v: dict(zip(COUNTER_WORDS, v[6 * b:6 * b + 6]))
        periods = [words(post[k]['value']) for k in range(PERIODS)]
        # A latched count holds from one period end to the next: each pre sample shows the period before, the first zero.
        stale = sum(1 for k in range(PERIODS) if words(pre[k]['value']) != (periods[k - 1] if k else dict.fromkeys(COUNTER_WORDS, 0)))
        q['port_%d' % port] = {'periods': periods, 'pre_samples_not_previous_period': stale,
                               'value': words(value), 'held': words(held)}
    return q


def per_job(q, port, device):
    """A phase's counts per job on one port, over its five periods, with the mean latency per request."""
    periods, jobs = q['port_%d' % port]['periods'], sum(q['jobs_per_period'][device])
    if not jobs:
        return None
    total = {w: sum(p[w] for p in periods) for w in COUNTER_WORDS}
    out = {w: round(total[w] / jobs, 1) for w in COUNTER_WORDS[:4]}
    out['jobs_per_second'] = round(jobs / (PERIODS * PERIOD_TICKS / TICKS_PER_US / 1e6), 1)
    out['read_requests_per_second'] = round(total['rq_rd'] / (PERIODS * PERIOD_TICKS / TICKS_PER_US / 1e6))
    out['la_rd_per_request'] = round(total['la_rd'] / total['rq_rd'], 1) if total['rq_rd'] else None
    out['la_wr_per_request'] = round(total['la_wr'] / total['rq_wr'], 1) if total['rq_wr'] else None
    per_period = [round(p['dt_rd'] / j, 1) if j else None for p, j in zip(periods, q['jobs_per_period'][device])]
    out['dt_rd_per_job_by_period'] = per_period
    return out


def decode_counters(raw):
    """The NSI counter periods (struct accel_overlap_counter_result). A record whose counter call failed decodes too: the
    phases after the failure did not run, and the counter record still names the status and the failing address."""
    r = decode_large(raw, counters=True)
    at = LARGE_BYTES
    open_status, close_status, fail_address, fail_value = struct.unpack_from('<4I', raw, at)
    reset = struct.unpack_from('<18I', raw, at + 16)
    r['counters'] = {'open_status': open_status, 'close_status': close_status, 'fail_address': '0x%08x' % fail_address,
                     'fail_value': '0x%08x' % fail_value, 'phases_run': len(r['phases']),
                     'reset': {'port_%d' % port: ['0x%08x' % w for w in reset[9 * b:9 * b + 9]]
                               for b, port in enumerate(COUNTER_PORTS)}}
    for i, phase in enumerate(r['phases']):
        q = decode_period_phase(raw, at + 88 + 808 * i)
        if q['mode'] != COUNTER_PHASE_MODES[i]:
            raise ValueError('Phase %d ran mode %d, not %d.' % (i, q['mode'], COUNTER_PHASE_MODES[i]))
        phase['counters'] = q
        if q.get('jobs_per_period'):
            if phase['name'].startswith('gpu'):
                q['per_job'] = per_job(q, 6, 'gpu')
            elif phase['name'].startswith('npu'):
                q['per_job'] = per_job(q, 18, 'npu')
    r['models'] = models(r)
    r['checks'] = counter_checks(r)
    r['in_range'] = all(c['ok'] for c in r['checks'])
    return r


# Predictions (docs/designs/concurrent-accel.md, "Stride 320"), per job in 16-byte units. The controls repeat run
# 1794731628675614053-3bc9fbc0 (image from 3c1d021c7): its GPU counts in both modes and its NPU counts and rates at 176,
# 128 and 256 values per row.
GPU_PER_LANE = {'rq_rd': 102767, 'dt_rd': 201687, 'rq_wr': 32800, 'dt_wr': 131107}
GPU_ONCE = {'rq_rd': 37219, 'dt_rd': 136118, 'rq_wr': 32797, 'dt_wr': 131096}
NPU_CONTROLS = {'npu-w176': {'rq_wr': 2688, 'dt_wr': 32765, 'jobs_per_second': 10189},
                'npu-w128': {'rq_wr': 2048, 'dt_wr': 20480, 'jobs_per_second': 14654},
                'npu-w256': {'rq_wr': 4097, 'dt_wr': 40968, 'jobs_per_second': 8189}}
# The job time of the relu, fitted to the four widths of that run (176, 128, 192 and 256; residuals within 2.5%):
# 14.3 us plus 2.63 ns per write unit.
NPU_JOB_US, NPU_US_PER_UNIT = 14.3, 0.00263
ROWS = 1024
# The relu at 144 values per row with its output rows at a 320-byte stride (tools/npu-row-stride.py): each row starts on a
# 64-byte boundary. The outcomes, in write units per job (per 8 rows times 128):
#   alignment-1.25: rows that start on 64-byte boundaries cost 1.25 units per 16 bytes, as the aligned widths do (180);
#   alignment-beats: 16-byte beats plus 2 per request, with 3 requests of at most 128 bytes per row (192 units, 24
#     requests); both alignment forms give 160, 240 and 320 at 128, 192 and 256 values per row;
#   tile: the excess follows the tile segments and stays at the compiled 144 graph's 208 units, with its rate (run
#     1794739767299812242-b733706f: 26,623 units and 12,189 jobs/s per job).
NPU_FORMS = {'alignment-1.25': {'rq_wr': None, 'dt_wr': ROWS // 8 * 180},
             'alignment-beats': {'rq_wr': ROWS // 8 * 24, 'dt_wr': ROWS // 8 * 192},
             'tile': {'rq_wr': None, 'dt_wr': 26623, 'jobs_per_second': 12189}}
STRIDE_PHASE = 'npu-w144s320'


def npu_jobs_per_second(units):
    return 1e6 / (NPU_JOB_US + NPU_US_PER_UNIT * units)


def near(value, wanted, fraction):
    return value is not None and wanted is not None and abs(value - wanted) <= fraction * wanted


def models(r):
    """The decision of the run, in order: a control that misses voids it; then the stride graph's write units pick one
    outcome within 1%; then the write requests confirm the alignment-beats form within 1%."""
    p = {ph['name']: ph for ph in r['phases']}
    out = {}
    once, lane = (p.get(n, {}).get('counters', {}).get('per_job') for n in ('gpu-once', 'gpu-per-lane'))
    if once and lane:
        out['gpu'] = {'jobs_per_second_ratio': round(once['jobs_per_second'] / lane['jobs_per_second'], 3)}
    jobs = {name: p.get(name, {}).get('counters', {}).get('per_job') for name in NPU_WIDTHS}
    controls = [name for name, wanted in NPU_CONTROLS.items()
                if not (jobs[name] and near(jobs[name]['rq_wr'], wanted['rq_wr'], 0.01)
                        and near(jobs[name]['dt_wr'], wanted['dt_wr'], 0.01)
                        and near(jobs[name]['jobs_per_second'], wanted['jobs_per_second'], 0.05))]
    for counts, wanted in ((lane, GPU_PER_LANE), (once, GPU_ONCE)):
        if not counts or not all(near(counts[w], v, 0.02) for w, v in wanted.items()):
            controls.append('gpu-per-lane' if wanted is GPU_PER_LANE else 'gpu-once')
    j = jobs[STRIDE_PHASE] or {}
    form = 'void' if controls else 'none'
    if not controls and j:
        units = [f for f, v in NPU_FORMS.items() if near(j['dt_wr'], v['dt_wr'], 0.01)]
        if units and (NPU_FORMS[units[0]]['rq_wr'] is None or near(j['rq_wr'], NPU_FORMS[units[0]]['rq_wr'], 0.01)):
            form = units[0]
    out['npu'] = {'form': form, 'controls_missed': controls,
                  'stride': {w: j.get(w) for w in ('rq_wr', 'dt_wr', 'rq_rd', 'dt_rd', 'jobs_per_second')},
                  'forms': {f: dict(v, jobs_per_second=v.get('jobs_per_second') or round(npu_jobs_per_second(v['dt_wr'])))
                            for f, v in NPU_FORMS.items()},
                  'reads_reported_against': {'rq_rd': 2844, 'dt_rd': 30003}}
    return out


def counter_checks(r):
    """The ranges of the stride-320 hypothesis (docs/designs/concurrent-accel.md, "Stride 320")."""
    out = []

    def check(name, value, low=None, high=None):
        ok = value is not None and (low is None or value >= low) and (high is None or value <= high)
        out.append({'name': name, 'value': value, 'low': low, 'high': high, 'ok': ok})

    k, p = r['counters'], r['phases']
    check('counter open status', k['open_status'], 0, 0)
    check('phases run', k['phases_run'], len(COUNTER_NAMES), len(COUNTER_NAMES))
    check('counter close status', k['close_status'], 0, 0)
    check('counter phase status', sum(1 for ph in p if ph['counters']['status']), 0, 0)
    check('reset enable bits set', sum(int(k['reset']['port_%d' % port][0], 16) & 1 for port in COUNTER_PORTS), 0, 0)
    if len(p) < len(COUNTER_NAMES):
        return out
    c = {ph['name']: ph['counters'] for ph in p}
    check('samples per phase', min(q['samples'] for q in c.values()), 2 * PERIODS, 2 * PERIODS)
    if any(q['samples'] != 2 * PERIODS for q in c.values()):
        return out
    check('pre samples before their period end', sum(1 for q in c.values() if not q['bracket']['pre_before_end']), 0, 0)
    check('post samples after their period end', sum(1 for q in c.values() if not q['bracket']['post_after_end']), 0, 0)
    # Latching: every pre sample shows the previous period's count (the first shows zero), in the phases with traffic on
    # the port. In idle phases a period may repeat the one before, which the rule cannot tell apart.
    for name, port in (('gpu-per-lane', 6), ('gpu-once', 6), ('npu-w176', 18), ('npu-w256', 18)):
        check('%s port %d pre samples that are not the previous period' % (name, port),
              c[name]['port_%d' % port]['pre_samples_not_previous_period'], 0, 0)
    # Controls: idle and the core-2 stream move under 10,000 units per period on either port (0.05% of a GPU period).
    for name in ('idle', 'core-2'):
        for port in COUNTER_PORTS:
            check('%s port %d data units, largest period' % (name, port),
                  max(q['dt_rd'] + q['dt_wr'] for q in c[name]['port_%d' % port]['periods']), 0, 9999)
    # Controls: both GPU modes repeat the last run's counts within 2%, and the NPU at 176, 128 and 256 repeats its write
    # requests and units within 1% and its rate within 5%. A miss voids the decision.
    for phase, wanted in (('gpu-per-lane', GPU_PER_LANE), ('gpu-once', GPU_ONCE)):
        j = c[phase]['per_job'] or {}
        for w, v in wanted.items():
            check('%s %s per job' % (phase, w), j.get(w), round(v * 0.98), round(v * 1.02))
    for name, wanted in NPU_CONTROLS.items():
        j = c[name]['per_job'] or {}
        for w, v in wanted.items():
            f = 0.05 if w == 'jobs_per_second' else 0.01
            check('%s %s per job' % (name, w), j.get(w), round(v * (1 - f)), round(v * (1 + f)))
    # The decision: one outcome for the stride graph, and that outcome's rate within 5%.
    n = r['models']['npu']
    check('npu stride outcome decided', n['form'] in NPU_FORMS or None)
    if n['form'] in NPU_FORMS:
        rate = n['forms'][n['form']]['jobs_per_second']
        check('%s jobs/s' % STRIDE_PHASE, (c[STRIDE_PHASE]['per_job'] or {}).get('jobs_per_second'), round(rate * 0.95), round(rate * 1.05))
    check('gpu checked slot jobs', p[1]['slot_jobs'] + p[2]['slot_jobs'], 8, 8)
    check('core-2 stream sweeps', p[7]['stream_sweeps'], 1)
    check('mismatches', sum(ph[d]['mismatches'] for ph in p for d in ('gpu', 'npu')), 0, 0)
    check('chase overflow', sum(ph['chase']['overflow'] for ph in p), 0, 0)
    check('pll_npu unlocked reads', r['pll']['unlocked'], 0, 0)
    check('pll_npu first differing site', r['pll']['first_site'], 0, 0)
    check('throttled phases', sum(1 for ph in p if ph['throttled']), 0, 0)
    check('top point at start and end', r['initial_top'] + r['final_top'], 2, 2)
    return out


def width_checks(r):
    """The ranges of the GPU-width hypothesis (docs/designs/concurrent-accel.md, "The GPU add waits on memory")."""
    out = []

    def check(name, value, low=None, high=None):
        ok = value is not None and (low is None or value >= low) and (high is None or value <= high)
        out.append({'name': name, 'value': value, 'low': low, 'high': high, 'ok': ok})

    p = r['phases'][0]
    check('gpu alone jobs/s', p['gpu']['jobs_per_second'], 550, 850)
    check('gpu serial slot job us', p.get('gpu_slot_job_us'), 1200, 1800)
    check('gpu checked slot jobs', p['slot_jobs'], 4, 4)
    check('gpu pipelined jobs', p['gpu']['pipelined_jobs'], 200)
    check('mismatches', p['gpu']['mismatches'], 0, 0)
    check('chase overflow', p['chase']['overflow'], 0, 0)
    check('gpu elements per job', r['gpu_elements'], 262144, 262144)
    check('pll_npu unlocked reads', r['pll']['unlocked'], 0, 0)
    check('pll_npu first differing site', r['pll']['first_site'], 0, 0)
    check('throttled', p['throttled'], 0, 0)
    check('top point at start and end', r['initial_top'] + r['final_top'], 2, 2)
    return out


def large_losses(p):
    """Each phase with both devices against phase 2 (both, no streaming), and phase 2 against each device alone."""
    out = {}
    for ph in p[2:]:
        row = {}
        for d in ('gpu', 'npu'):
            b, v = p[2][d]['jobs_per_second'], ph[d]['jobs_per_second']
            row[d] = round(100 * (1 - v / b), 2) if b and v is not None else None
        out[ph['name']] = row
    out['together-over-alone-percent'] = {
        d: round(100 * p[2][d]['jobs_per_second'] / p[k][d]['jobs_per_second'], 1)
        if p[2][d]['jobs_per_second'] and p[k][d]['jobs_per_second'] else None for d, k in (('gpu', 0), ('npu', 1))}
    return out


def large_checks(r):
    """The ranges of the stage-1c hypothesis (docs/designs/concurrent-accel.md, "Stage 1c")."""
    out = []

    def check(name, value, low=None, high=None):
        ok = value is not None and (low is None or value >= low) and (high is None or value <= high)
        out.append({'name': name, 'value': value, 'low': low, 'high': high, 'ok': ok})

    p, loss = r['phases'], r['losses']
    check('gpu alone jobs/s', p[0]['gpu']['jobs_per_second'], 300, 2000)
    check('npu alone jobs/s', p[1]['npu']['jobs_per_second'], 4000, 11000)
    for d in ('gpu', 'npu'):
        check('%s together over alone percent' % d, loss['together-over-alone-percent'][d], 80, 100)
    for name, gpu, npu in (('core-2', (10, 40), (0, 26)), ('core-7', (18, 48), (14, 44)),
                           ('cores-2-4', (36, 66), (33, 63)), ('cores-2-5-7', (36, 66), (38, 68))):
        check('gpu loss percent %s' % name, loss[name]['gpu'], *gpu)
        check('npu loss percent %s' % name, loss[name]['npu'], *npu)
    for x3, single in (('core-2-x3', 'core-2'), ('core-7-x3', 'core-7')):
        for d in ('gpu', 'npu'):
            a, b = loss[x3][d], loss[single][d]
            check('%s loss %s minus %s points' % (d, x3, single), None if a is None or b is None else round(a - b, 2), -10, 10)
    for i, ph in enumerate(p):
        for d, bit in (('gpu', 1), ('npu', 2)):
            if ph['devices'] & bit:
                check('%s pipelined jobs %s' % (d, ph['name']), ph[d]['pipelined_jobs'], 200)
        if ph['devices'] & 3 == 3:
            check('npu completions with a gpu job in flight %s' % ph['name'], ph['overlap'], 200)
        if ph['devices'] & 1:
            check('gpu checked slot jobs %s' % ph['name'], ph['slot_jobs'], 4, 4)
        check('chase samples %s' % ph['name'], ph['chase']['samples'], 1000)
        check('chase overflow %s' % ph['name'], ph['chase']['overflow'], 0, 0)
    check('chase cycle lines', r['chase_lines'], 262144, 262144)
    check('gpu elements per job', r['gpu_elements'], 262144, 262144)
    check('npu tensor bytes', r['npu_tensor_bytes'], 360448, 360448)
    check('phase longest ms', max(ph['ms'] for ph in p), None, 3000)
    check('mismatches', sum(ph[d]['mismatches'] for ph in p for d in ('gpu', 'npu')), 0, 0)
    check('pll_npu unlocked reads', r['pll']['unlocked'], 0, 0)
    check('pll_npu first differing site', r['pll']['first_site'], 0, 0)
    check('throttled phases', sum(1 for ph in p if ph['throttled']), 0, 0)
    check('top point at start and end', r['initial_top'] + r['final_top'], 2, 2)
    return out


def large_decision(r):
    """The stage-1c decision rules: validity, job structure at the stage-1 set, and stream count (one direction)."""
    loss, out = r['losses'], {}
    for d in ('gpu', 'npu'):
        together = loss['together-over-alone-percent'][d]
        now, before = loss['cores-2-5-7'][d], STAGE_1B_LOSS['cores-2-5-7'][d]
        if now is None:
            verdict = 'unknown'
        elif now <= before / 2:
            verdict = 'lever'
        elif abs(now - before) <= 15:
            verdict = 'not a lever'
        elif now > before:
            verdict = 'worse'  # larger jobs lose more than the small ones: not a lever
        else:
            verdict = 'partial'
        out[d] = {'confounded': together is None or together < 80, 'stage_1c_loss': now, 'stage_1b_loss': before,
                  'job_structure': verdict}
    rows = {}
    for x3, single in (('core-2-x3', 'core-2'), ('core-7-x3', 'core-7')):
        rows[x3] = {d: ('requesting cores, not row interleaving'
                        if loss[x3][d] is not None and loss[single][d] is not None and abs(loss[x3][d] - loss[single][d]) <= 10
                        else 'not separated') for d in ('gpu', 'npu')}
    out['stream_count'] = rows
    return out


def checks(r):
    """The hypothesis ranges of the stage-1 run (docs/designs/concurrent-accel.md, "Stage 1: predictions")."""
    out = []

    def check(name, value, low=None, high=None):
        ok = value is not None and (low is None or value >= low) and (high is None or value <= high)
        out.append({'name': name, 'value': value, 'low': low, 'high': high, 'ok': ok})

    p = r['phases']
    wake = lambda i, d, k: p[i][d]['wake'][k]
    check('gpu wake alone p50 us', wake(0, 'gpu', 'p50_us'), 2.5, 4)
    check('gpu wake alone p99 us', wake(0, 'gpu', 'p99_us'), 8, 15)
    check('gpu wake alone max us', wake(0, 'gpu', 'max_us'), None, 150)
    check('npu wake alone p50 us', wake(1, 'npu', 'p50_us'), 1.5, 4)
    check('npu wake alone p99 us', wake(1, 'npu', 'p99_us'), 4, 12)
    check('npu wake alone max us', wake(1, 'npu', 'max_us'), 10, 80)
    for d, alone in (('gpu', 0), ('npu', 1)):
        base50, base_max = wake(alone, d, 'p50_us'), wake(alone, d, 'max_us')
        delta = lambda i, k, base: None if wake(i, d, k) is None or base is None else round(wake(i, d, k) - base, 3)
        check('%s wake both p50 minus alone us' % d, delta(2, 'p50_us', base50), -1, 1)
        check('%s wake both max minus alone us' % d, delta(2, 'max_us', base_max), None, 30)
        check('%s wake streaming p50 minus alone us' % d, delta(3, 'p50_us', base50), 0.5, 3)
        check('%s wake streaming max us' % d, wake(3, d, 'max_us'), 40, 250)
        for i in (2, 3):
            check('%s wake %s max within budget us' % (d, p[i]['name']), wake(i, d, 'max_us'), None, BUDGET_US[d])
            check('%s wake %s overflow' % (d, p[i]['name']), p[i][d]['wake']['overflow'], 0, 0)
    for d, alone, low, high in (('gpu', 0, 0, 15), ('npu', 1, 5, 30)):
        base, both = p[alone][d]['jobs_per_second'], p[3][d]['jobs_per_second']
        loss = None if not base or both is None else round(100 * (1 - both / base), 2)
        check('%s throughput streaming loss percent' % d, loss, low, high)
    # Wake samples: a GPU job (tens of microseconds) outlasts the step from submission to the blocking wait, so nearly every
    # serial GPU job blocks; a relu job (about 5.5 us) can finish before the producer blocks, so fewer NPU jobs give a sample.
    for i in range(4):
        for d, share in (('gpu', 0.95), ('npu', 0.5)):
            if p[i]['devices'] & (1 if d == 'gpu' else 2):
                check('%s wake samples %s' % (d, p[i]['name']), p[i][d]['wake']['count'],
                      int(share * p[i][d]['serial_jobs']), p[i][d]['serial_jobs'])
    check('phase longest ms', max(ph['ms'] for ph in p), None, 3000)
    check('npu completions with a gpu job in flight', p[2]['overlap'] + p[3]['overlap'], 1000)
    check('mismatches', sum(ph[d]['mismatches'] for ph in p for d in ('gpu', 'npu')) + r['pll']['cycle_mismatches'], 0, 0)
    check('pll cycles', r['pll']['cycles'], 3, 3)
    check('pll_npu unlocked reads', r['pll']['unlocked'], 0, 0)
    check('pll_npu first differing site', r['pll']['first_site'], 0, 0)
    # 14 writes for each close and reopen (4 off, 10 on: drivers/gpu/a733_gpu_power.c), and the 10 of the first power-on when
    # the ring opened before it.
    check('pll_gpu0 writes seen', r['pll']['writes'], 42, 52)
    check('pll_gpu0 writes with an npu job in flight', r['pll']['writes_in_flight'], 21)
    check('pll_npu reads at completion', r['pll']['completion_reads'], 1)
    check('throttled phases', sum(1 for ph in p if ph['throttled']), 0, 0)
    check('top point at start and end', r['initial_top'] + r['final_top'], 2, 2)
    return out


if __name__ == '__main__':
    import json
    import sys
    print(json.dumps(decode(open(sys.argv[1], 'rb').read()), indent=2))
