"""Decode the G2D diagnostic that reuses a pair of device addresses for different physical regions."""

import struct

HEAD = struct.Struct('<IIii4I')
OP = struct.Struct('<i9I4Q')
OPS = 3
SIZE = HEAD.size + OPS * OP.size


def decode(payload):
    if len(payload) != SIZE:
        raise ValueError(f'G2D IOVA result has {len(payload)} bytes, expected {SIZE}')
    magic, size, opened, closed, completed, fault_step, fault_value, module_hz = HEAD.unpack_from(payload)
    if magic != 0x41564f49 or size != SIZE:
        raise ValueError('G2D IOVA result has an unknown layout')

    ops = []
    for k in range(OPS):
        (status, source, output, interrupts, scan, attached, *rest) = OP.unpack_from(payload, HEAD.size + k * OP.size)
        checks = rest[:4]
        base, prelaunch, engine, retire = rest[4:]
        ops.append({'result': status, 'source_iova': source, 'output_iova': output, 'output_base': base,
                    'interrupts': interrupts, 'iommu_scan': scan, 'iommu_attached': attached, 'mismatches': checks,
                    'prelaunch_us': prelaunch / 24, 'engine_us': engine / 24, 'retire_us': retire / 24})

    bases = [op['output_base'] for op in ops]
    reused = all(len({op[key] for op in ops}) == 1 and ops[0][key] for key in ('source_iova', 'output_iova'))
    switched = bases[0] == bases[2] and bases[0] and bases[1] and bases[0] != bases[1]
    verified = all(op['result'] == op['iommu_scan'] == 1 and op['interrupts'] == k + 1 and
                   op['iommu_attached'] == (k == 0) and not any(op['mismatches']) for k, op in enumerate(ops))
    passed = bool(opened == closed == 1 and completed == OPS and not fault_step and reused and switched and verified)
    return {'passed': passed, 'io_addresses_reused': reused, 'output_bases_alternated': bool(switched),
            'open_result': opened, 'close_result': closed, 'completed': completed, 'fault_step': fault_step,
            'fault_value': fault_value, 'module_hz': module_hz, 'ops': ops}
