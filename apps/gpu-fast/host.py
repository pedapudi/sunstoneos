"""Decode GPU empty-job measurements in architectural-counter ticks."""
import struct



# CPU timestamps, kick and firmware times, time-correlation anchor,
# then the before and after observations and their validity fields.
DISPATCH_ROW = struct.Struct('<12Q4Q2I4Q6I')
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


def dispatch_case(data, measured, frequency):
    ns = lambda ticks: ticks * 1_000_000_000 // frequency
    observations = {}
    intervals = dict(rtt=[], reissue_gap=[], kick_to_kccb_lower=[], kick_to_kccb_upper=[],
                     kccb_observation_width=[], kick_to_pre=[], pre_minus_kccb_read=[],
                     pre_to_post=[], clock_alignment_drift=[], kick_bracket=[])
    complete = 0
    first_earlier = 0
    after_ok = 0
    for row in DISPATCH_ROW.iter_unpack(data):
        (prior, submit, completion, kick_before, kick_after, kccb_last, kccb_first,
         pre, post, corr_os, corr_cr, corr_scale, before_start, before_end, before_cr, clock_before,
         power_before, executed_before, after_start, after_end, after_cr, clock_after, power_after,
         executed_after, latency, hz, corr_sequence, sampled_after) = row
        if not 0 < prior <= submit <= completion:
            raise ValueError('GPU dispatch CPU timestamps are unordered')
        intervals['rtt'].append((ns(completion) - ns(submit)) / 1000)
        if not measured:
            if any(row[3:]):
                raise ValueError('Ordinary GPU dispatch contains diagnostic samples')
            intervals['reissue_gap'].append((ns(submit) - ns(prior)) / 1000)
            continue
        if not (submit <= before_start <= before_end <= kick_before <= kick_after <= completion
                and 0 <= before_cr < 1 << 48 and 0 <= corr_cr < 1 << 48
                and corr_os and corr_scale and hz and corr_sequence and sampled_after in (0, 1)):
            raise ValueError('GPU dispatch kick or first clock observation differs')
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
        # Estimate against both local clock observations. For a clock stop
        # or a long uncertain read bracket, the reported drift and bounds
        # take precedence over interpreting the midpoint as a phase.
        pre_host = pre + (before_offset + after_offset) // 2
        lower = pre + min(ns(before_start) - gpu_before, ns(after_start) - gpu_after)
        upper = pre + max(ns(before_end) - gpu_before, ns(after_end) - gpu_after)
        intervals['kick_to_pre'].append((pre_host - (ns(kick_before) + ns(kick_after)) // 2) / 1000)
        intervals.setdefault('kick_to_pre_lower', []).append((lower - ns(kick_after)) / 1000)
        intervals.setdefault('kick_to_pre_upper', []).append((upper - ns(kick_before)) / 1000)
        intervals['pre_minus_kccb_read'].append((pre_host - (ns(kccb_last) + ns(kccb_first)) // 2) / 1000)
        if upper < ns(kccb_last):
            first_earlier += 1
        intervals['pre_to_post'].append((post - pre) / 1000)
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
    if ((magic, version, samples, frequency, warmup, jobs, words) !=
            (0x31464750, 4, DISPATCH_SAMPLES, 24000000, 64, 2, 130) or cache > 1):
        raise ValueError('GPU dispatch identity or output verification differs')
    size = samples * DISPATCH_ROW.size
    if len(payload) != DISPATCH_HEADER.size + len(DISPATCH_CASES) * size:
        raise ValueError('GPU dispatch needs all four sample cohorts')
    result = dict(payload_cache=('writeback','uncached')[cache], warmup_jobs=warmup, verified_jobs=jobs,
                  verified_words=words, total_gpu_jobs=warmup + samples * len(DISPATCH_CASES) + jobs)
    for i, name in enumerate(DISPATCH_CASES):
        at = DISPATCH_HEADER.size + i * size
        result[name] = dispatch_case(payload[at:at+size], i != 0, frequency)
    return result


def decode(payload):
    if len(payload) >= DISPATCH_HEADER.size and struct.unpack_from("<I", payload, 4)[0] == 4:
        return decode_dispatch(payload)
    if len(payload) not in (96,128):
        raise ValueError('GPU benchmark needs its complete result')
    w=struct.unpack(f'<{len(payload)//4}I',payload)
    magic,version,cache,jobs,frequency,serial,pipeline,irq=w[:8]
    if magic!=0x31464750 or version not in (1,2,3) or cache>1 or jobs not in (0,10000) or frequency!=24000000:
        raise ValueError('GPU benchmark identity, mode, sample count or counter differs')
    if len(w)!=(32 if version==3 else 24):
        raise ValueError('GPU benchmark length differs from its version')
    wake_samples=irq>>16 if version>=2 else 0
    irq=irq&65535 if version>=2 else irq
    if (serial,pipeline)!=(jobs,jobs) or irq>jobs or wake_samples>irq or w[19]!=(4 if jobs else 0) or w[20]!=(64 if jobs else 0) or (version==1 and any(w[21:])):
        raise ValueError('GPU benchmark completion, depth, warmup or reserved fields differ')
    if not jobs and any(w[8:]):
        raise ValueError('Zero-job control contains measurements')
    for values in (w[8:11],w[11:14],w[14:17],w[21:24],w[24:27]):
        if values and (list(values)!=sorted(values) or (jobs and values[-1]>=frequency//5)):
            raise ValueError('GPU benchmark distribution is unordered or exceeds the job deadline')
    us=lambda values:dict(zip(('p50','p99','maximum'),[round(v*1e6/frequency,3) for v in values]))
    throughput=round(jobs*frequency/w[17],3) if jobs and w[17] else 0
    result=dict(payload_cache=('writeback','uncached')[cache],jobs=jobs,serial_jobs=serial,pipeline_jobs=pipeline,
                irq_samples=irq,wake_samples=wake_samples,rtt_us=us(w[8:11]),submit_wall_us=us(w[11:14]),
                irq_to_wait_return_us=us(w[14:17]),irq_to_notification_return_us=us(w[21:24]),
                pipeline_jobs_per_second=throughput,pipeline_submit_wall_us=round(w[18]*1e6/frequency,3),
                software_depth=w[19],warmup_jobs=w[20],
                targets_met=bool(jobs and w[9]*1e6/frequency<=50 and w[13]*1e6/frequency<=5 and
                                 wake_samples==jobs and w[23]*1e6/frequency<=20 and throughput>=10000))
    if version==3:
        paired,elapsed,cpu,checked_jobs,checked_words=w[27:32]
        if (paired,checked_jobs,checked_words)!=(jobs,2 if jobs else 0,130 if jobs else 0) or (
                jobs and (not elapsed or not w[17] or cpu>elapsed or w[18]>w[17])):
            raise ValueError('GPU paired pipeline or output verification is incomplete')
        result.update(
            submit_return_to_irq_us=us(w[24:27]), paired_jobs=paired,
            paired_jobs_per_second=round(paired*frequency/elapsed,3) if elapsed else 0,
            paired_submit_wall_us=round(cpu*1e6/frequency,3),
            verified_jobs=checked_jobs, verified_words=checked_words,
            total_gpu_jobs=serial+pipeline+paired+w[20]+checked_jobs)
    return result
