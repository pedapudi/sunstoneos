#!/usr/bin/env python3
"""Check the audio-only OS session and the Secure DMA0 sequence offline."""
import argparse
import importlib.util
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['{elf:ret-audio}', '{output}', '--control', '{elf:sup}']]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path, help='the returning audio fixture ELF under its CMake build')
    parser.add_argument('out', type=Path, help='the output directory for the model and its session')
    parser.add_argument('--control', type=Path, help='the ordinary OS fixture without the Secure audio profile')
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    model = args.out / 'audio-el3-model'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Iinclude', '-Iapps/os',
                    'checks/os-audio-return.c', 'apps/os/audio-return.c', '-o', model], cwd=ROOT, check=True)
    cases = ('nominal', 'no-grant', 'running', 'i2s-live', 'remote', 'pending', 'deadline', 'security',
             'audio-pll-live', 'busy-at-entry', 'busy-at-return', 'remote-at-return', 'route-drift', 'i2s-drift')
    for case in cases:
        subprocess.run([model, case], check=True)

    session = load('session_tool', 'tools/session.py')
    producer = dict(clock_grant=True, devices=('audio-i2s',), device_profile='audio-i2s', run_us=2500000)
    if args.control:
        symbols, _ = session.read_symbols(args.control)
        assert 'os_audio_return_pin_profile' not in symbols
        try:
            session.build(args.control, args.out, **producer)
        except session.SessionError as failure:
            assert 'cannot be granted' in str(failure) or 'not a returning OS image' in str(failure) or 'no application' in str(failure)
        else:
            raise AssertionError('returning audio was granted to the ordinary OS fixture')
    session.build(args.image, args.out, **producer)
    raw = (args.out / 'template/session.bin').read_bytes()
    host = session.records()
    original = host.session_decode(raw)
    base = original['offsets'][host.AUDIO]
    assert session.admit(args.image, raw)['admitted']
    # The daemon always reseeds the board prefix and CPU grant. The sealed
    # audio request fills its private handoff with that boot's lease at EL1.
    reseeded = bytearray(raw)
    struct.pack_into('<3Q', reseeded, 24, 51, 53, 55)
    struct.pack_into('<2Q', reseeded, original['offsets'][host.CPU_GRANT]+32, 51, 53)
    assert session.admit(args.image, reseeded)['admitted']
    corruptions = {'evidence': 1, 'handoff': 1, 'dma_evidence': 1, 'expected_cpu': 2,
                   'desired_mcu': 1, 'service_channels': 3, 'established': 0x5f, 'inherited': 1}
    for field, value in corruptions.items():
        corrupt = bytearray(raw)
        at = base + session.offset('audio', field)
        # Each value differs from what the builder writes, except that the evidence digest names the image and can
        # already begin with it: then the case writes another byte, so that every case changes the record.
        corrupt[at] = value if raw[at] != value else value ^ 0xff
        assert not session.admit(args.image, corrupt)['admitted'], field
    # Without the fixture profile, audio-i2s is a capture session: it needs the capture length the fixture declares.
    try:
        session.build(args.image, args.out, **{**producer, 'device_profile': None})
    except session.SessionError as failure:
        assert '--capture-samples' in str(failure), failure
    else:
        raise AssertionError('the session builder granted audio without its profile or a capture length')
    print(f'PASS {len(cases)} modeled EL3 cases, returning and reseeded session, {len(corruptions)} extent refusals')


if __name__ == '__main__':
    main()
