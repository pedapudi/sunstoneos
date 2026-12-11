"""Decode the paired GPU compiler throughput run."""
import struct

GPU_FP32_PEAK = 16 * 2 * 1.008
KERNELS = ('fp32_baseline', 'fp32_grouped', 'int16_int8_baseline', 'int16_int8_grouped')
MACS = (65536 * 512, 65536 * 512, 128 * 128 * 1024, 128 * 128 * 1024)
WORDS = (65536 * 2, 65536 * 2, 8 * 4 * 32 + 128 * 128 * 2, 8 * 4 * 32 + 128 * 128 * 2)


def decode(payload):
    if len(payload) != 128:
        raise ValueError('GPU compiler timing needs its complete result')
    magic, version, warmup, total, *kernel = struct.unpack('<32I', payload)
    if magic != 0x31545047 or version not in (1, 2) or warmup != 2:
        raise ValueError('GPU compiler timing identity or completion count differs')
    result = {'total_gpu_jobs': total, 'fp32_peak_gmac_per_s': GPU_FP32_PEAK, 'kernels': {}}
    boundary_jobs = 0
    for index, name in enumerate(KERNELS):
        macs, samples, words, low, median, high, elapsed = kernel[index * 7:(index + 1) * 7]
        boundary = version == 2 and index >= 2 and words == 2 * WORDS[index]
        boundary_jobs += int(boundary)
        if (macs, samples, words) != (MACS[index], 16, (1 + boundary) * WORDS[index]) or not (
            0 < low <= median <= high < 200000 and low * samples <= elapsed <= high * samples
        ):
            raise ValueError(f'{name} has incomplete verification or invalid timings')
        rate = macs * samples / (elapsed * 1000)
        result['kernels'][name] = {
            'macs_per_job': macs, 'jobs': samples, 'checked_words': words,
            'checked_full_range_boundary': boundary,
            'minimum_us': low, 'median_us': median, 'maximum_us': high,
            'mean_us': elapsed / samples, 'gmac_per_s': round(rate, 4),
            'percent_of_fp32_peak': round(100 * rate / GPU_FP32_PEAK, 2),
        }
    if total != 72 + boundary_jobs:
        raise ValueError('GPU compiler timing completion count differs')
    return result
