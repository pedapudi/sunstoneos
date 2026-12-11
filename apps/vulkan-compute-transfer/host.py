"""Verify the exact Vulkan filter result and its completed GPU job count."""
import struct


def decode(payload):
    if len(payload) == 640:
        batched, alternate = decode(payload[:320]), decode(payload[320:])
        if batched['device'] != alternate['device'] or batched['kicks'] != 5 or batched['total_gpu_jobs'] != 40:
            raise ValueError('Vulkan comparison needs eight batched tasks per round')
        result = dict(device=batched['device'],
                      total_gpu_jobs=batched['total_gpu_jobs'] + alternate['total_gpu_jobs'],
                      verified_words=batched['verified_words'] + alternate['verified_words'],
                      batched=batched)
        if alternate['total_gpu_jobs'] == alternate['kicks'] == 5:
            result['combined'] = alternate
        elif alternate['total_gpu_jobs'] == alternate['kicks'] == 40:
            result['serial'] = alternate
        else:
            raise ValueError('Vulkan comparison needs one kick for each serial or combined task')
        return result
    magic, version, status, line, submits, fences, differences, transfer = struct.unpack_from('<IIi5I', payload)
    if (magic, status, line, differences, transfer) != (0x52544356, 0, 0, 0, 0):
        raise ValueError(f'Vulkan result differs (status {status}, line {line}, differences {differences}/{transfer})')
    device = payload[32:288].split(b'\0', 1)[0].decode()
    if version == 1 and len(payload) == 288 and submits == fences == 2:
        return dict(device=device, total_gpu_jobs=2, verified_words=100)
    if version == 4 and len(payload) == 320 and submits == fences == 5:
        jobs, halfs, submit_us, elapsed_us, kicks = struct.unpack_from('<IIQQQ', payload, 288)
        if jobs != 5 or halfs != jobs * 32768 or not 0 < submit_us <= elapsed_us or not submits <= kicks <= jobs:
            raise ValueError('Vulkan FP16 job, timing, kick or output count differs')
        macs = (jobs - 1) * 393216
        return dict(device=device, total_gpu_jobs=jobs, verified_words=halfs, verified_halfs=halfs, kicks=kicks,
                    measured_macs=macs, submit_us=submit_us, elapsed_us=elapsed_us,
                    gmac_per_s=round(macs / (1000 * elapsed_us), 4))
    if version not in (2, 3) or len(payload) != 320 or submits != 5 or fences != submits:
        raise ValueError('Vulkan filter result identity or fence count differs')
    images, words, submit_us, elapsed_us, kicks = struct.unpack_from('<IIQQQ', payload, 288)
    jobs = images if version == 2 else submits
    if images != 40 or words != images * 32768 or not 0 < submit_us <= elapsed_us or not submits <= kicks <= jobs:
        raise ValueError('Vulkan filter job, timing, kick or output count differs')
    macs = (images - 8) * 1048576
    return dict(device=device, total_gpu_jobs=jobs, verified_words=words, kicks=kicks,
                measured_macs=macs, submit_us=submit_us, elapsed_us=elapsed_us,
                gmac_per_s=round(macs / (1000 * elapsed_us), 4))
