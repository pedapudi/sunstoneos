"""Decode GPU empty-job measurements in architectural-counter ticks."""
import struct


# v4 dispatch row (192 bytes) kept for decoding existing evidence records.
DISPATCH_ROW_V4 = struct.Struct('<12Q4Q2I4Q6I')
# v5 dispatch row (256 bytes): full 8-stage attribution (submit, stage, kick,
# KCCB consume, CCCB consume, PRE, POST, timeline UPDATE, IRQ C-entry, wake).
DISPATCH_ROW_V5 = struct.Struct('<20Q4Q2I4Q6I')
DISPATCH_ROW = DISPATCH_ROW_V4
DISPATCH_HEADER = struct.Struct('<8I')
DISPATCH_CASES = ('ordinary_warm', 'timed_warm', 'timed_idle', 'timed_switch')
DISPATCH_SAMPLES = 32

# SHIFT fields in pvr_rogue_cr_defs.h for CR_CLK_STATUS.
CDM_RUNNING = 1 << 23
USC_RUNNING = 1 << 10


def distribution(values):
    values = sorted(values)
    if not values:
        return None
    n = len(values)
    return {key: round(values[index], 3)
            for key, index in (('p50', (n - 1) // 2), ('p99', (99 * n + 99) // 100 - 1), ('maximum', n - 1))}


def dispatch_case(data, measured, frequency, version):
    ns = lambda ticks: ticks * 1_000_000_000 // frequency
    row_fmt = DISPATCH_ROW_V5 if version == 5 else DISPATCH_ROW_V4
    observations = {}
    intervals = dict(rtt=[], reissue_gap=[], submit_wall=[], stage_to_kick=[],
                     kick_to_kccb_lower=[], kick_to_kccb_upper=[], kccb_observation_width=[],
                     kick_to_cccb_lower=[], kick_to_cccb_upper=[], cccb_observation_width=[],
                     kick_to_pre=[], pre_minus_kccb_read=[], pre_to_post=[],
                     post_to_timeline=[], timeline_observation_width=[],
                     timeline_to_irq=[], submit_return_to_irq=[], irq_to_wake=[], irq_to_wait=[],
                     clock_alignment_drift=[], kick_bracket=[])
    complete = 0
    first_earlier = 0
    after_ok = 0
    for row in row_fmt.iter_unpack(data):
        if version == 5:
            (prior, submit, submit_return, irq_counter, wake_counter, completion,
             stage_before, kick_before, kick_after, kccb_last, kccb_first,
             cccb_last, cccb_first, timeline_last, timeline_first,
             pre, post, corr_os, corr_cr, corr_scale,
             before_start, before_end, before_cr, clock_before, power_before, executed_before,
             after_start, after_end, after_cr, clock_after, power_after, executed_after,
             latency, hz, corr_sequence, sampled_after) = row
            diag_tail = row[6:]
            if not 0 < prior <= submit <= submit_return <= completion:
                raise ValueError('GPU dispatch CPU timestamps are unordered')
        else:
            (prior, submit, completion, kick_before, kick_after, kccb_last, kccb_first,
             pre, post, corr_os, corr_cr, corr_scale, before_start, before_end, before_cr, clock_before,
             power_before, executed_before, after_start, after_end, after_cr, clock_after, power_after,
             executed_after, latency, hz, corr_sequence, sampled_after) = row
            submit_return = irq_counter = wake_counter = 0
            stage_before = cccb_last = cccb_first = timeline_last = timeline_first = 0
            diag_tail = row[3:]
            if not 0 < prior <= submit <= completion:
                raise ValueError('GPU dispatch CPU timestamps are unordered')

        intervals['rtt'].append((ns(completion) - ns(submit)) / 1000)
        if version == 5 and irq_counter:
            if not submit <= irq_counter <= completion:
                raise ValueError('GPU dispatch IRQ counter out of sample bounds')
            intervals['irq_to_wait'].append((ns(completion) - ns(irq_counter)) / 1000)
            if wake_counter:
                if not irq_counter <= wake_counter <= completion:
                    raise ValueError('GPU dispatch wake counter out of bounds')
                intervals['irq_to_wake'].append((ns(wake_counter) - ns(irq_counter)) / 1000)
        if not measured:
            if any(diag_tail):
                raise ValueError('Ordinary GPU dispatch contains diagnostic samples')
            intervals['reissue_gap'].append((ns(submit) - ns(prior)) / 1000)
            if version == 5:
                intervals['submit_wall'].append((ns(submit_return) - ns(submit)) / 1000)
                if irq_counter:
                    intervals['submit_return_to_irq'].append(
                        max(0, ns(irq_counter) - ns(submit_return)) / 1000)
            continue
        if not (submit <= before_start <= before_end <= kick_before <= kick_after <= completion
                and 0 <= before_cr < 1 << 48 and 0 <= corr_cr < 1 << 48
                and corr_os and corr_scale and hz and corr_sequence and sampled_after in (0, 1)):
            raise ValueError('GPU dispatch kick or first clock observation differs')
        if version == 5:
            if not (before_end <= stage_before <= kick_before):
                raise ValueError('GPU dispatch stage timestamp out of bounds')
            intervals['stage_to_kick'].append((ns(kick_before) - ns(stage_before)) / 1000)
        intervals['kick_bracket'].append((ns(kick_after) - ns(kick_before)) / 1000)
        intervals['reissue_gap'].append((ns(kick_before) - ns(prior)) / 1000)
        key = (power_before, bool(clock_before & CDM_RUNNING), bool(clock_before & USC_RUNNING), latency, hz)
        observations[key] = observations.get(key, [0, {}])
        observations[key][0] += 1
        if not before_end <= kccb_last <= completion or (
                kccb_first and not max(kick_after, kccb_last) <= kccb_first <= completion):
            raise ValueError('GPU KCCB cursor observation differs')
        if kccb_first:
            intervals['kick_to_kccb_lower'].append((ns(kccb_last) - ns(kick_after)) / 1000)
            intervals['kick_to_kccb_upper'].append((ns(kccb_first) - ns(kick_before)) / 1000)
            intervals['kccb_observation_width'].append((ns(kccb_first) - ns(kccb_last)) / 1000)
        if version == 5:
            if not before_end <= cccb_last <= completion or (
                    cccb_first and not max(kick_after, cccb_last) <= cccb_first <= completion):
                raise ValueError('GPU CCCB cursor observation differs')
            if cccb_first:
                intervals['kick_to_cccb_lower'].append((ns(cccb_last) - ns(kick_after)) / 1000)
                intervals['kick_to_cccb_upper'].append((ns(cccb_first) - ns(kick_before)) / 1000)
                intervals['cccb_observation_width'].append((ns(cccb_first) - ns(cccb_last)) / 1000)
            if not before_end <= timeline_last <= completion or (
                    timeline_first and not max(kick_after, timeline_last) <= timeline_first <= completion):
                raise ValueError('GPU timeline observation differs')
            if timeline_first:
                intervals['timeline_observation_width'].append(
                    (ns(timeline_first) - ns(timeline_last)) / 1000)
                if irq_counter:
                    tl_mid = (ns(timeline_last) + ns(timeline_first)) // 2
                    intervals['timeline_to_irq'].append((ns(irq_counter) - tl_mid) / 1000)
        if not sampled_after:
            continue
        if not (kick_after <= after_start <= after_end <= completion and 0 <= after_cr < 1 << 48):
            raise ValueError('GPU dispatch second clock observation differs')
        after_ok += 1
        activity = (power_after, bool(clock_after & CDM_RUNNING), bool(clock_after & USC_RUNNING),
                    (executed_after - executed_before) & 0xffffffff)
        after_counts = observations[key][1]
        after_counts[activity] = after_counts.get(activity, 0) + 1
        device_ns = lambda cr: corr_os + (((cr - corr_cr) & ((1 << 48) - 1)) * corr_scale >> 20)
        gpu_before, gpu_after = device_ns(before_cr), device_ns(after_cr)
        cpu_before = (ns(before_start) + ns(before_end)) // 2
        cpu_after = (ns(after_start) + ns(after_end)) // 2
        before_offset, after_offset = cpu_before - gpu_before, cpu_after - gpu_after
        intervals['clock_alignment_drift'].append(abs(before_offset - after_offset) / 1000)
        if not (kccb_first and gpu_before <= pre <= post <= gpu_after):
            continue
        offset_mid = (before_offset + after_offset) // 2
        pre_host = pre + offset_mid
        post_host = post + offset_mid
        lower = pre + min(ns(before_start) - gpu_before, ns(after_start) - gpu_after)
        upper = pre + max(ns(before_end) - gpu_before, ns(after_end) - gpu_after)
        intervals['kick_to_pre'].append((pre_host - (ns(kick_before) + ns(kick_after)) // 2) / 1000)
        intervals.setdefault('kick_to_pre_lower', []).append((lower - ns(kick_after)) / 1000)
        intervals.setdefault('kick_to_pre_upper', []).append((upper - ns(kick_before)) / 1000)
        intervals['pre_minus_kccb_read'].append((pre_host - (ns(kccb_last) + ns(kccb_first)) // 2) / 1000)
        if upper < ns(kccb_last):
            first_earlier += 1
        intervals['pre_to_post'].append((post - pre) / 1000)
        if version == 5 and timeline_first:
            tl_mid = (ns(timeline_last) + ns(timeline_first)) // 2
            intervals['post_to_timeline'].append((tl_mid - post_host) / 1000)
        complete += 1

    result = {f'{name}_us': dist for name, values in intervals.items() if (dist := distribution(values))}
    if measured:
        result.update(complete_phase_samples=complete, state_after_samples=after_ok,
                      pre_certainly_before_cursor_samples=first_earlier, state=[
            dict(power_before=k[0], cdm_running_before=k[1], usc_running_before=k[2], apm_ms=k[3],
                 runtime_clock_hz=k[4], samples=count, after=[
                    dict(power=a[0], cdm_running=a[1], usc_running=a[2], executed_delta=a[3], samples=n)
                    for a, n in sorted(after.items())])
            for k, (count, after) in sorted(observations.items())
        ])
    return result


def decode_dispatch(payload):
    magic, version, cache, samples, frequency, warmup, jobs, words = DISPATCH_HEADER.unpack_from(payload)
    expected_verified = (8, 520) if version == 5 else (2, 130)
    if (magic != 0x31464750 or version not in (4, 5) or samples != DISPATCH_SAMPLES
            or frequency != 24000000 or warmup != 64 or (jobs, words) != expected_verified or cache > 1):
        raise ValueError('GPU dispatch identity or output verification differs')
    row_fmt = DISPATCH_ROW_V5 if version == 5 else DISPATCH_ROW_V4
    size = samples * row_fmt.size
    if len(payload) != DISPATCH_HEADER.size + len(DISPATCH_CASES) * size:
        raise ValueError('GPU dispatch needs all four sample cohorts')
    result = dict(version=version, payload_cache=('writeback', 'uncached')[cache],
                  warmup_jobs=warmup, verified_jobs=jobs, verified_words=words,
                  total_gpu_jobs=warmup + samples * len(DISPATCH_CASES) + jobs)
    for i, name in enumerate(DISPATCH_CASES):
        at = DISPATCH_HEADER.size + i * size
        result[name] = dispatch_case(payload[at:at + size], i != 0, frequency, version)
    return result


def decode(payload):
    if len(payload) >= DISPATCH_HEADER.size:
        version_peek = struct.unpack_from('<I', payload, 4)[0]
        if version_peek == 4 or (version_peek == 5 and len(payload) == DISPATCH_HEADER.size + 4 * DISPATCH_SAMPLES * DISPATCH_ROW_V5.size):
            return decode_dispatch(payload)
    if len(payload) not in (96, 128, 160):
        raise ValueError('GPU benchmark needs its complete result')
    w = struct.unpack(f'<{len(payload)//4}I', payload)
    magic, version, cache, jobs, frequency, serial, pipeline, irq = w[:8]
    if magic != 0x31464750 or version not in (1, 2, 3, 5) or cache > 1 or jobs not in (0, 10000) or frequency != 24000000:
        raise ValueError('GPU benchmark identity, mode, sample count or counter differs')
    expected_words = {1: 24, 2: 24, 3: 32, 5: 40}[version]
    if len(w) != expected_words:
        raise ValueError('GPU benchmark length differs from its version')
    wake_samples = irq >> 16 if version >= 2 else 0
    irq = irq & 65535 if version >= 2 else irq
    if (serial, pipeline) != (jobs, jobs) or irq > jobs or wake_samples > irq or w[19] != (4 if jobs else 0) or w[20] != (64 if jobs else 0) or (version == 1 and any(w[21:])):
        raise ValueError('GPU benchmark completion, depth, warmup or reserved fields differ')
    if not jobs and (any(w[8:35]) or (version == 5 and any(w[36:]))):
        raise ValueError('Zero-job control contains measurements')
    for values in (w[8:11], w[11:14], w[14:17], w[21:24], w[24:27]):
        if values and (list(values) != sorted(values) or (jobs and values[-1] >= frequency // 5)):
            raise ValueError('GPU benchmark distribution is unordered or exceeds the job deadline')
    us = lambda values: dict(zip(('p50', 'p99', 'maximum'), [round(v * 1e6 / frequency, 3) for v in values]))
    throughput = round(jobs * frequency / w[17], 3) if jobs and w[17] else 0
    result = dict(payload_cache=('writeback', 'uncached')[cache], jobs=jobs, serial_jobs=serial, pipeline_jobs=pipeline,
                  irq_samples=irq, wake_samples=wake_samples, rtt_us=us(w[8:11]), submit_wall_us=us(w[11:14]),
                  irq_to_wait_return_us=us(w[14:17]), irq_to_notification_return_us=us(w[21:24]),
                  pipeline_jobs_per_second=throughput, pipeline_us_per_job=round(w[17] * 1e6 / (frequency * jobs), 3) if jobs and w[17] else 0,
                  pipeline_submit_wall_us=round(w[18] * 1e6 / frequency, 3),
                  software_depth=w[19], warmup_jobs=w[20],
                  targets_met=bool(jobs and w[9] * 1e6 / frequency <= 50 and w[13] * 1e6 / frequency <= 5 and
                                   wake_samples == jobs and w[23] * 1e6 / frequency <= 20 and throughput >= 10000))
    if version == 3:
        paired, elapsed, cpu, checked_jobs, checked_words = w[27:32]
        if (paired, checked_jobs, checked_words) != (jobs, 2 if jobs else 0, 130 if jobs else 0) or (
                jobs and (not elapsed or not w[17] or cpu > elapsed or w[18] > w[17])):
            raise ValueError('GPU paired pipeline or output verification is incomplete')
        result.update(
            submit_return_to_irq_us=us(w[24:27]), paired_jobs=paired,
            paired_jobs_per_second=round(paired * frequency / elapsed, 3) if elapsed else 0,
            paired_submit_wall_us=round(cpu * 1e6 / frequency, 3),
            verified_jobs=checked_jobs, verified_words=checked_words,
            total_gpu_jobs=serial + pipeline + paired + w[20] + checked_jobs)
    elif version == 5:
        b8_jobs, b8_ticks, b8_cpu, checked_jobs, checked_words, b64_jobs, b64_ticks, b64_cpu, priority = w[27:36]
        busy_retries, last_phase, last_completed, last_slot = w[36:40]
        if priority > 2 or last_phase > 10 or last_slot >= 64:
            raise ValueError('GPU benchmark v5 priority or diagnostic fields differ')
        expected_b64 = 9984 if jobs else 0
        if ((b8_jobs, b64_jobs, checked_jobs, checked_words) !=
                (jobs, expected_b64, 8 if jobs else 0, 520 if jobs else 0) or
                (jobs and (not b8_ticks or not b64_ticks or not w[17]
                           or b8_cpu > b8_ticks or b64_cpu > b64_ticks or w[18] > w[17]))):
            raise ValueError('GPU batched benchmark or output verification is incomplete')
        result.update(
            version=5,
            priority=('low', 'normal', 'high')[priority],
            busy_retries=busy_retries,
            last_phase=last_phase,
            last_completed=last_completed,
            last_slot=last_slot,
            submit_return_to_irq_us=us(w[24:27]),
            batch8_jobs=b8_jobs,
            batch8_jobs_per_second=round(b8_jobs * frequency / b8_ticks, 3) if b8_jobs else 0,
            batch8_us_per_job=round(b8_ticks * 1e6 / (frequency * b8_jobs), 3) if b8_jobs else 0,
            batch8_submit_wall_us_per_job=round(b8_cpu * 1e6 / (frequency * b8_jobs), 3) if b8_jobs else 0,
            batch64_jobs=b64_jobs,
            batch64_jobs_per_second=round(b64_jobs * frequency / b64_ticks, 3) if b64_jobs else 0,
            batch64_us_per_job=round(b64_ticks * 1e6 / (frequency * b64_jobs), 3) if b64_jobs else 0,
            batch64_submit_wall_us_per_job=round(b64_cpu * 1e6 / (frequency * b64_jobs), 3) if b64_jobs else 0,
            verified_jobs=checked_jobs, verified_words=checked_words,
            total_gpu_jobs=serial + pipeline + b8_jobs + b64_jobs + w[20] + checked_jobs)
    return result
