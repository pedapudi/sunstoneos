"""Decode the GPU pre-tiled operand layout benchmark returning result."""
import struct

GPU_FP32_PEAK = 16 * 2 * 1.008  # 32.256 GMAC/s
GPU_INT32_PEAK = 16 * 1 * 1.008  # 16.128 GMAC/s
GPU_FP16_PEAK = 16 * 4 * 1.008  # 64.512 GMAC/s

KERNELS = (
    ('gemm_f32',          256 * 256 * 512, 256 * 256,              GPU_FP32_PEAK),
    ('gemm_i32_exact',    256 * 256 * 512, 256 * 256 + 16 * 32,    GPU_INT32_PEAK),
    ('gemm_i8_f32_exact', 256 * 256 * 512, 256 * 256 + 16 * 32,    GPU_FP32_PEAK),
    ('gemm_f16',          256 * 256 * 512, 256 * 256,              GPU_FP16_PEAK),
    ('gemm_f32_local',    256 * 256 * 512, 256 * 256,              GPU_FP32_PEAK),
    ('conv2d_f32',        32 * 32 * 64 * 9 * 32, 32 * 32 * 64,     GPU_FP32_PEAK),
    ('conv2d_i32_exact',  32 * 32 * 64 * 9 * 32, 32 * 32 * 64,     GPU_INT32_PEAK),
    ('conv2d_f16',        32 * 32 * 64 * 9 * 32, 32 * 32 * 64,     GPU_FP16_PEAK),
)


def decode(payload):
    if len(payload) != 272:
        raise ValueError(f'GPU layout bench expects 272-byte result, got {len(payload)}')
    words = struct.unpack('<68I', payload)
    magic, version, warmup, total = words[:4]
    if magic != 0x31424c47 or version != 1 or warmup != 2 or total != 8 * (2 + 8) + 2:
        raise ValueError(f'GPU layout bench header mismatch: magic={magic:#x} v={version} w={warmup} jobs={total}')
    out = {
        'total_gpu_jobs': total,
        'fp32_peak_gmac_per_s': GPU_FP32_PEAK,
        'int32_peak_gmac_per_s': GPU_INT32_PEAK,
        'fp16_peak_gmac_per_s': GPU_FP16_PEAK,
        'kernels': {},
    }
    for idx, (name, exp_macs, exp_elems, peak) in enumerate(KERNELS):
        base = 4 + idx * 8
        macs, samples, elems, low, median, high, elapsed, pack_us = words[base:base + 8]
        if (macs, samples, elems) != (exp_macs, 8, exp_elems) or not (
            0 < low <= median <= high < 200000 and low * samples <= elapsed <= high * samples
        ):
            raise ValueError(f'{name} verification or timing bounds failed')
        rate = macs * samples / (elapsed * 1000.0)
        out['kernels'][name] = {
            'macs_per_job': macs,
            'jobs': samples,
            'checked_elements': elems,
            'minimum_us': low,
            'median_us': median,
            'maximum_us': high,
            'mean_us': round(elapsed / samples, 2),
            'pack_us': pack_us,
            'gmac_per_s': round(rate, 4),
            'percent_of_kernel_peak': round(100.0 * rate / peak, 2),
            'percent_of_fp32_peak': round(100.0 * rate / GPU_FP32_PEAK, 2),
        }
    return out
