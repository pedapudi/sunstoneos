"""Decode the GPU pre-tiled operand layout benchmark and diagnostic probe returning result."""
import struct

GPU_FP32_PEAK = 16 * 2 * 1.008  # 32.256 GMAC/s
GPU_INT32_PEAK = 16 * 1 * 1.008  # 16.128 GMAC/s
GPU_FP16_PEAK = 16 * 4 * 1.008  # 64.512 GMAC/s
DRAM_PEAK_GB_S = 16.32  # A733 32-bit LPDDR4-4080

KERNELS = (
    # (name, kind, expected_work_per_job, expected_elems, peak_or_divisor)
    ('gemm_f32',          'mac', 256 * 256 * 512,        256 * 256,           GPU_FP32_PEAK),
    ('gemm_i32_exact',    'mac', 256 * 256 * 512,        256 * 256 + 16 * 32, GPU_INT32_PEAK),
    ('gemm_i8_f32_exact', 'mac', 256 * 256 * 512,        256 * 256 + 16 * 32, GPU_FP32_PEAK),
    ('gemm_f16',          'mac', 256 * 256 * 512,        256 * 256,           GPU_FP16_PEAK),
    ('gemm_f32_local',    'mac', 256 * 256 * 512,        256 * 256,           GPU_FP32_PEAK),
    ('conv2d_f32',        'mac', 32 * 32 * 64 * 9 * 32,  32 * 32 * 64,        GPU_FP32_PEAK),
    ('conv2d_i32_exact',  'mac', 32 * 32 * 64 * 9 * 32,  32 * 32 * 64,        GPU_INT32_PEAK),
    ('conv2d_f16',        'mac', 32 * 32 * 64 * 9 * 32,  32 * 32 * 64,        GPU_FP16_PEAK),
    ('gemm_f32_k128',     'mac', 256 * 256 * 128,        256 * 256,           GPU_FP32_PEAK),
    ('bw_ld4_slc',        'bw',  256 * 64 * 1024,        256 * 32,            1.0),
    ('bw_ld4_dram',       'bw',  256 * 32 * 1024,        256 * 32,            1.0),
    ('bw_ld16_rep',       'bw',  256 * 32 * 4096,        256 * 32,            4.0),
)


def decode(payload):
    if len(payload) != 400:
        raise ValueError(f'GPU layout bench v2 expects 400-byte result, got {len(payload)}')
    words = struct.unpack('<100I', payload)
    magic, version, warmup, total = words[:4]
    if magic != 0x32424c47 or version != 2 or warmup != 2 or total != 12 * (2 + 8) + 2:
        raise ValueError(f'GPU layout bench header mismatch: magic={magic:#x} v={version} w={warmup} jobs={total}')
    out = {
        'version': version,
        'total_gpu_jobs': total,
        'fp32_peak_gmac_per_s': GPU_FP32_PEAK,
        'int32_peak_gmac_per_s': GPU_INT32_PEAK,
        'fp16_peak_gmac_per_s': GPU_FP16_PEAK,
        'dram_peak_gb_per_s': DRAM_PEAK_GB_S,
        'kernels': {},
        'diagnostics': {},
    }
    for idx, (name, kind, exp_work, exp_elems, param) in enumerate(KERNELS):
        base = 4 + idx * 8
        work, samples, elems, low, median, high, elapsed, pack_us = words[base:base + 8]
        if (work, samples, elems) != (exp_work, 8, exp_elems) or not (
            0 < low <= median <= high < 200000 and low * samples <= elapsed <= high * samples
        ):
            raise ValueError(f'{name} verification or timing bounds failed')
        rate = work * samples / (elapsed * 1000.0)
        entry = {
            'jobs': samples,
            'checked_elements': elems,
            'minimum_us': low,
            'median_us': median,
            'maximum_us': high,
            'mean_us': round(elapsed / samples, 2),
            'pack_us': pack_us,
        }
        if kind == 'mac':
            entry['macs_per_job'] = work
            entry['gmac_per_s'] = round(rate, 4)
            entry['percent_of_kernel_peak'] = round(100.0 * rate / param, 2)
            entry['percent_of_fp32_peak'] = round(100.0 * rate / GPU_FP32_PEAK, 2)
            out['kernels'][name] = entry
        else:
            entry['usc_bytes_per_job'] = work
            entry['usc_gb_per_s'] = round(rate, 4)
            entry['unique_gb_per_s'] = round(rate / param, 4)
            entry['percent_of_dram_peak'] = round(100.0 * (rate / param) / DRAM_PEAK_GB_S, 2)
            out['diagnostics'][name] = entry
    return out
