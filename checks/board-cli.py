#!/usr/bin/env python3
"""Check offline board admission, application inputs and rail reports."""
import argparse
import contextlib
import io
import json
import os
from pathlib import Path
import sys
import types
from unittest.mock import patch
CHECK_INPUTS = ['tools/board.py', 'tools/board_state.py', 'tools/board_images.py', 'apps/hello-compute/host.py']
GATE_RUNS = [['--out', '{output}', '--image', '{elf:card-profile}']]

if not __debug__:
    raise RuntimeError('Checks require assertions.')
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools'))
import board
# These checks run the offline preparation in this process. A queue's admission replaces the process with the policy
# checkout's board.py and registers its checkouts in this repository; checks/board-runner.py covers it in its own.
board.Queue.admission = lambda queue, args, argv: contextlib.nullcontext()
import board_state as dev
rows = []

def passed(name):
    rows.append({'name': name, 'passed': True})


HELPER_RECORD = {'complete': True, 'transport_failed': False, 'mode': 'kernel',
                 'result': {'magic': 0x534b4552, 'stage': 5, 'status': 0}}

def helper_log(dcdc5, dcdc3, volt=None, end=None):
    clocks = []
    for phase in ('before', 'after'):
        for name, pll, mux, mhz in dev.BOOT_ROWS:
            clocks.append(f'{name} {phase} pll={pll:#x} mux={mux:#x} mhz={mhz} pat0=0x0 pat1=0x30000000 lfm=0x40000001')
    if volt is None:
        volt = [f'VOLT {r}_selector=0x9e {r}_uv=800000' for r, mv in (('dcdc3', dcdc3), ('dcdc5', dcdc5)) if mv != 800]
    return '\n'.join(['BEGIN board bundle 33: ' + dev.RAIL_COMPLETE[len('COMPLETE board bundle 33: '):],
                      'TEMP set=0 level=0', *clocks[:3],
                      f'SUPPLY dcdc5_uv={dcdc5 * 1000} dcdc3_uv={dcdc3 * 1000} sid=0x496 bin=4 dcxo_hz=26000000',
                      *volt, *clocks[3:], end or dev.RAIL_COMPLETE]) + '\n'

def helper_cases():
    for dcdc5, dcdc3, written in ((1000, 1050, ['dcdc3', 'dcdc5']), (800, 1050, ['dcdc3']),
                                  (1000, 800, ['dcdc5']), (800, 800, [])):
        r = dev.helper_report(HELPER_RECORD, helper_log(dcdc5, dcdc3))
        assert r['complete'] and r['written'] == written and len(r['volt']) == len(written), r
        assert r['supply'] == [f'SUPPLY dcdc5_uv={dcdc5 * 1000} dcdc3_uv={dcdc3 * 1000} sid=0x496 bin=4 dcxo_hz=26000000']
    refused = {'complete': False, 'transport_failed': False, 'mode': 'kernel',
               'result': {'magic': 0x534b4552, 'stage': 5, 'status': 1}}
    for name, record, log, reason in (
            ('refused', refused, helper_log(1000, 1050, volt=[], end='REFUSED board bundle 33: boot clock words'),
             'did not return normally'),
            ('missing-volt', HELPER_RECORD, helper_log(1000, 1050, volt=['VOLT dcdc3_selector=0x9e dcdc3_uv=800000']),
             'VOLT lines'),
            ('dcdc5-first', HELPER_RECORD, helper_log(1000, 1050, volt=['VOLT dcdc5_selector=0x9e dcdc5_uv=800000',
                                                                       'VOLT dcdc3_selector=0x9e dcdc3_uv=800000']),
             'VOLT lines'),
            ('wrong-readback', HELPER_RECORD, helper_log(1000, 800, volt=['VOLT dcdc5_selector=0x9f dcdc5_uv=810000']),
             'VOLT lines'),
            ('clock-after', HELPER_RECORD, helper_log(1000, 1050).replace('CPU-B after pll=0xf8802700',
                                                                          'CPU-B after pll=0xf8805300'), 'CPU-B after'),
            # A log truncated after the VOLT word.
            ('truncated-volt', HELPER_RECORD, helper_log(1000, 1050, volt=[
                'VOLT ', 'VOLT dcdc5_selector=0x9e dcdc5_uv=800000']), 'VOLT lines')):
        r = dev.helper_report(record, log)
        assert not r['complete'] and reason in r['reason'], (name, r)
        assert r['supply'] and r['outcome'], (name, r)
    passed('rail-helper-report')


def offline(out):
    words = board.images.offline_words()
    assert words, 'The state check needs recorded board words.'
    captured = out/'captured.json'
    captured.write_text(json.dumps({'words': words}))
    command = ['--queue', str(out/'private-queue'), 'check', str(IMAGE), '--kind', 'cpu-return',
               '--decode-application', '--state', str(captured)]
    with patch.object(board, 'run_image', side_effect=AssertionError('Offline check reached a live run')), \
            contextlib.redirect_stdout(io.StringIO()):
        assert board.main([*command, '--evidence', str(out/'offline')]) == 0
        report = json.loads((out/'offline/admission.json').read_text())
        assert report['admitted'] and report['physical_access'] is False
        assert (out/'offline/input-0/data').stat().st_size == 1048576
        words[hex(0x8871000)] = 0
        captured.write_text(json.dumps({'words': words}))
        try:
            board.main([*command, '--evidence', str(out/'unsafe')])
        except ValueError as error:
            assert 'CPU-L PLL/mux' in str(error)
        else:
            raise AssertionError('Unsafe captured state admitted')
    passed('real-preparation-and-unsafe-clock-refusal-stay-offline')


def queued_decoder(out):
    source = out/'application'
    source.mkdir()
    (source/'input.bin').write_bytes(b'original input')
    decoder = source/'host.py'
    decoder.write_text('from pathlib import Path\ndef inputs():\n'
                       '    return {"data": (Path(__file__).parent/"input.bin").read_bytes()}\n'
                       'def decode(payload):\n    return payload\n')
    parser = argparse.ArgumentParser()
    board.run_options(parser, submit=True)
    parser.set_defaults(worker='board-cli', hypothesis='Submitted inputs keep their names, order and bytes')
    common = [str(IMAGE), '--kind', 'cpu-return', '--port', '3-1',
              '--reference', 'docs/board-runner.md#submit-a-frozen-image-and-hypothesis']
    args = parser.parse_args([*common, '--decode-application', '--decoder', str(decoder)])
    queue = board.Queue(out/'queue')
    options = queue.submit(args)['options']
    # The declared name is the input's name under /input.
    assert Path(options['input'][0]).read_bytes() == b'original input' and Path(options['input'][0]).name == 'data'
    assert Path(options['decoder']).read_bytes() == decoder.read_bytes()
    assert options['decoder_origin'] == str(decoder)
    # Input construction uses source-relative files at submission; queued bytes are independent.
    (source/'input.bin').write_bytes(b'changed after submission')
    decoder.write_text('raise RuntimeError("changed after submission")\n')
    assert Path(options['input'][0]).read_bytes() == b'original input'
    frozen=board.load_decoder(types.SimpleNamespace(decoder=Path(options['decoder']), decoder_origin=decoder))
    assert frozen.decode(b'payload') == b'payload' and frozen.__file__ == str(decoder)
    passed('queue-freezes-decoder-and-source-relative-default-inputs')

    # Storage authorization reads the first input. Keep command order even when names sort differently.
    args = parser.parse_args([*common, '--input', 'z=' + str(decoder), '--input', str(source/'input.bin')])
    files = [Path(path) for path in queue.submit(args)['options']['input']]
    assert [path.name for path in files] == ['z', 'input.bin']
    assert [path.read_bytes() for path in files] == [decoder.read_bytes(), b'changed after submission']
    passed('explicit-input-names-and-order')


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out',type=Path,required=True)
    # The gate supplies its own hello-compute build.
    parser.add_argument('--image',type=Path,default=dev.CONTROL_IMAGE)
    args=parser.parse_args();args.out.mkdir(parents=True)
    global IMAGE
    IMAGE=args.image
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE=args.out.resolve()/'board-cache';board.CACHE.mkdir()
    # The fake cache is in a scratch directory, which the gate keeps in RAM: no disk-space guard (tools/host_space.py).
    os.environ['SUNSTONE_HOST_SPACE'] = 'off'
    helper_cases()
    offline(args.out)
    queued_decoder(args.out)
    (args.out/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'cases':rows},indent=2)+'\n')
    print(f'{len(rows)} checks passed; no device access')


if __name__ == '__main__':
    main()
