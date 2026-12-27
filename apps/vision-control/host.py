"""Check the application result and replay the control commands in release order."""
import runpy
import struct
from pathlib import Path

replay_pi = runpy.run_path(str(Path(__file__).resolve().parents[1] / "accel-overlap" / "host.py"))["replay_pi"]

CONTROL_HEADER = struct.Struct('<16I')
CONTROL_BYTES = CONTROL_HEADER.size + 60000 * 4


def decode_control(raw, status):
    if len(raw) != CONTROL_BYTES:
        raise ValueError('wrong control report size')
    (core, opened, closed, sleep_failed, read_failures, samples, skipped, late,
     low, high, wake, store, loopback, edges, edge_late, edge_max) = CONTROL_HEADER.unpack_from(raw)
    errors = []
    if status != 1:
        errors.append(f'control returned {status}')
    if core != 7:
        errors.append('control task outside CPU7')
    if opened != 1:
        errors.append('ADC did not open')
    elif closed != 1:
        errors.append('ADC did not close')
    if sleep_failed:
        errors.append('control sleep failed')
    if read_failures:
        errors.append('fresh ADC read failed')
    remaining = 60000 - samples - skipped - read_failures - sleep_failed
    if remaining < 0 or (remaining and not errors) or late > samples:
        errors.append('invalid control release counts')
    if bool(late) != (store >= 24000) or bool(skipped) != (wake >= 24000):
        errors.append('control deadline counts disagree with maximum times')
    if loopback == 1:
        if edges != samples or not edges:
            errors.append('missing GPIO return edge')
        if (edge_late > edges or edge_late < late or edge_max < store
                or bool(edge_late) != (edge_max >= 24000)):
            errors.append('inconsistent GPIO return times')
    elif loopback or edges or edge_late or edge_max:
        errors.append('unexpected GPIO return data')
    pi = replay_pi(raw[CONTROL_HEADER.size:], samples, low, high if samples else -1, errors)
    return dict(core=core, samples=samples, skipped=skipped, late=late, unattempted=remaining,
                read_failures=read_failures, sleep_failed=sleep_failed, opened=opened, closed=closed,
                min_code=low if samples else None, max_code=high if samples else None,
                wake_max_us=wake / 24, store_max_us=store / 24, pi=pi, errors=errors, ok=not errors,
                loopback=dict(edges=edges, late=edge_late, release_to_irq_max_us=edge_max / 24) if loopback else None,
                deadlines_met=not (errors or late or skipped or edge_late))

# The board runner resolves this file and the controller replay at the submission's commit.
HEADER = struct.Struct('<7i21I3Q2I4Q')
FRAMES = 1800
PERIOD = 800000


def decode(raw):
    if len(raw) != HEADER.size + CONTROL_BYTES:
        raise ValueError('wrong vision-control result size')
    (gpu, infer, vision, adc, gpu_closed, infer_closed, vision_closed,
     warmed, on_time, late, dropped, failed, worst_slot, worst, wake, decode, scale, pack, npu,
     offset, expected, actual, throttled, jobs, gap, gpu_index, gpu_expected, gpu_actual,
     ledger, heap, c_heap, live, output, sequence, completed_us, gaps, camera_drops) = HEADER.unpack_from(raw)
    control = decode_control(raw[HEADER.size:], adc)
    status = dict(gpu=gpu, infer=infer, vision=vision, adc=adc, gpu_close=gpu_closed,
                  infer_close=infer_closed, vision_close=vision_closed)
    errors = [f'{key} returned {value}' for key, value in status.items() if key != 'adc' and value != 1]
    errors.extend(control['errors'])
    completed = on_time + late
    left = None if live else FRAMES - completed - dropped - failed
    if warmed != 2 or failed or left or not completed:
        errors.append('incomplete vision run')
    source = {0: 'replay', 1: 'uvc', 2: 'csi', 3: 'csi', 4: 'csi', 5: 'csi'}.get(live, 'unknown')
    if live and (source == 'unknown' or sequence < completed + gaps + 1 or not completed_us or output > 65535 or dropped):
        errors.append('invalid camera result')
    if (worst_slot >= (completed if live else FRAMES) or worst != wake + decode + scale + pack + npu
            or bool(late) != (worst > PERIOD)):
        errors.append('inconsistent frame timings')
    if not jobs:
        errors.append('no GPU completions')
    stages = dict(wake=wake, decode=decode, scale=scale, pack_check=pack, infer=npu)
    frames = dict(warmed=warmed, on_time=on_time, late=late, dropped=dropped, failed=failed,
                  unattempted=left, worst_slot=worst_slot, worst_us=worst / 24,
                  worst_stages_us={k: t / 24 for k, t in stages.items()})
    if live:
        frames.update(processed_fps=completed / 60 if not errors else None,
                      last_sequence=sequence, last_output=[output >> 8, output & 255], sequence_gaps=gaps)
        if source == 'csi':
            frames.update(exposure='fixed' if live == 2 else 'auto',
                          resolution=[1920, 1080] if live in (4, 5) else [640, 480],
                          xclk_profile_hz=24000000 if live == 5 else 25000000,
                          last_dma_done_irq_us=completed_us, dma_drops=camera_drops,
                          worst_stages_us=dict(dma_done_irq_to_receipt=wake / 24,
                                               receipt_to_infer_start=(worst - wake - npu) / 24, infer=npu / 24))
        else:
            frames.update(last_assembled_us=completed_us, no_slot_drops=camera_drops)
            stages = frames['worst_stages_us']
            stages['assembly_to_receipt'] = stages.pop('wake')
            stages['copy_release_decode'] = stages.pop('decode')
    if (not vision and infer == 1) or (not infer and vision == 1):
        frames.update(offset=offset, expected=expected, actual=actual)
    gpu_work = dict(jobs=jobs, max_gap_us=gap, progress_each_second=bool(jobs) and gap < 1000000)
    if gpu_expected != gpu_actual:
        gpu_work.update(index=gpu_index, expected=gpu_expected, actual=gpu_actual)
    met = on_time >= FRAMES and not (late or gaps or camera_drops)
    return dict(source=source, status=status, errors=errors, control=control, frames=frames, gpu=gpu_work,
                after_warmup_bytes=dict(ledger=ledger, heap=heap, c_heap=c_heap),
                throttled_at_end=throttled,
                deadlines_met=not errors and met and control['deadlines_met'])


def failures(record):
    return record['errors']
