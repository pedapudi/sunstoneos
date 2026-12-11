"""Decode the GPU linear-layer replay timings and exact-output counts."""
import struct

HEADER = struct.Struct("<4sIII")
SHAPE = struct.Struct("<8IQ")
PROGRAMS = ("control", "tiled_pristine", "tiled_overlay", "tiled_predicated", "tiled_indexed")
INTEGER_PEAK = 16 * 1.008


def decode(payload):
    magic, programs, shapes, jobs = HEADER.unpack_from(payload)
    if (magic != b"GLR1" or programs not in (4, len(PROGRAMS)) or shapes < 2 or
            len(payload) != HEADER.size + programs * shapes * SHAPE.size):
        raise ValueError("GPU linear replay result dimensions differ")
    rows = list(SHAPE.iter_unpack(payload[HEADER.size:]))
    completed = 0
    result = {"total_gpu_jobs": jobs, "kernels": {}}
    for index, program in enumerate(PROGRAMS[:programs]):
        summary = dict(jobs=0, checked_sums=0, checked_tags=0, kick_us=0, macs=0)
        per_shape = []
        for shape, row in enumerate(rows[index * shapes:(index + 1) * shapes]):
            r, k, n, z, count, sums, tags, reserved, elapsed = row
            if (min(r, k, n, z) < 1 or reserved or row[:4] != rows[shape][:4] or
                    sums != r * n * z * count or tags != ((r + 15) // 16) * ((n + 15) // 16) * z * count * 32 or
                    not (0 < count <= elapsed < count * 60000 if count else elapsed == 0)):
                raise ValueError("GPU linear replay verification or timing differs")
            completed += count
            if shape == shapes - 1:
                if (r, k, n, z, count) != (1, 512, 1, 1, int(index != 0)):
                    raise ValueError("Full-range boundary coverage differs")
                continue
            if not count or count != rows[shape][4]:
                raise ValueError("Programs did not complete the same original cases")
            macs = r * n * k * z * count
            per_shape.append(dict(rows=r, depth=k, channels=n, projections=z, jobs=count,
                                  kick_us=elapsed, macs=macs, gmac_per_s=round(macs / (elapsed * 1000), 4)))
            summary["jobs"] += count
            summary["checked_sums"] += sums
            summary["checked_tags"] += tags
            summary["kick_us"] += elapsed
            summary["macs"] += macs
        rate = summary["macs"] / (summary["kick_us"] * 1000)
        summary.update(gmac_per_s=round(rate, 4), percent_integer_peak=round(100 * rate / INTEGER_PEAK, 2),
                       checked_full_range_boundary=bool(index), shapes=per_shape)
        result["kernels"][program] = summary
    if completed != jobs:
        raise ValueError("GPU receipt count differs")
    return result
