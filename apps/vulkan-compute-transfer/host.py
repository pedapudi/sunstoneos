"""Verify the exact Vulkan filter result and its completed GPU job count."""
import struct


def decode(payload):
    magic, version, status, line, submits, fences, differences, transfer = struct.unpack_from('<IIi5I', payload)
    if (magic, status, line, differences, transfer) != (0x52544356, 0, 0, 0, 0):
        raise ValueError(f'Vulkan result differs (status {status}, line {line}, differences {differences}/{transfer})')
    device = payload[32:288].split(b'\0', 1)[0].decode()
    if version == 1 and len(payload) == 288 and submits == fences == 2:
        return dict(device=device, total_gpu_jobs=2, verified_words=100)
    if version != 2 or len(payload) != 320 or submits != 5 or fences != submits:
        raise ValueError('Vulkan filter result identity or fence count differs')
    jobs, words, submit_us, elapsed_us, kicks = struct.unpack_from('<IIQQQ', payload, 288)
    if jobs != 40 or words != jobs * 32768 or not 0 < submit_us <= elapsed_us or not submits <= kicks <= jobs:
        raise ValueError('Vulkan filter job, timing, kick or output count differs')
    macs = (jobs - 8) * 1048576
    return dict(device=device, total_gpu_jobs=jobs, verified_words=words, kicks=kicks,
                measured_macs=macs, submit_us=submit_us, elapsed_us=elapsed_us,
                gmac_per_s=round(macs / (1000 * elapsed_us), 4))
