#!/usr/bin/env python3
"""Show that a predicted H.264 picture started with the fast batch leaves the encoder's registers as the library's full sequence does.

The pinned library's run (tools/h264-encode-trace.py, four pictures: an IDR and three predicted ones) shows which registers differ
between two consecutive predicted pictures: the three source plane addresses, the reference and reconstruction pair (four words), the two
auxiliary buffers and the bit position of the slice data. checks/a733-video-encode-h264-fast.c runs the executor (drivers/video/a733_video_h264_encode.c)
twice over an IDR picture and three predicted ones against a register file that answers the status and bit count reads as the device
does: with the full sequence for every picture, and with the batch write (the fast start of a predicted picture after a predicted
picture). For each size of the grid this check requires that

- the register file after each of the four pictures is the same in the two runs (so the words the fast start leaves out already hold what
  the full sequence would write);
- the fast start's thirteen words and values for the third and fourth picture equal the library's final values of those registers (the
  buffers placed where the library placed its allocations, the ring offsets the library's);
- the writes of the fourth picture are those ten, the header command words (0xb20 = 0xf, 0xb18 = 0x601), the trigger (0xb18 = 8) and the
  acknowledgment of the status, and no others: no reset, no enable, no status clear before the trigger;
- the picture after an IDR picture is not started fast (the register files equal for it too).

The mutants each change one rule of the executor and must make a size differ."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from harness import CLANG

sys.dont_write_bytecode = True
GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
LIBS = Path.home() / '.cache/sunstoneos/sources/video-codecs/runtime/usr/lib/aarch64-linux-gnu'
PINS = {'libvenc_base.so': '5282b1cd4f69014bb11b3dba9e13daa734de2407c39f4dec3566b7af534b599d',
        'libvenc_codec.so': 'b39fcc6e9c0b7deb58cfd4263c93825135c662fcc770b869d78caa5af91097cb',
        'libVE.so': '3af49a5eb24f6832518a858274fb206d60e490985bff02f5d5be36d053f65be4'}
CHECK_INPUTS = ['drivers/video/a733_video_h264_encode.c', 'include/a733_video_h264_encode.h', 'checks/a733-video-encode-h264-fast.c',
                'tools/h264-encode-trace.py']
EXECUTOR = 'drivers/video/a733_video_h264_encode.c'
GRID = [(96, 48, 96, 0), (640, 480, 640, 0), (640, 480, 704, 2), (1280, 720, 1280, 1), (250, 96, 250, 3), (1920, 1080, 1920, 0),
        (2560, 1440, 2560, 0)]
FAST = [0xa78, 0xa7c, 0xa80, 0xba0, 0xba4, 0xbb0, 0xbb4, 0xbb8, 0xbbc, 0xb88, 0xb80, 0xb84, 0xb8c]  # the order of the full sequence
MUTANTS = [
    ('the bit position left out', '0xa80,0xb88,0xba0', '0xa80,0xa80,0xba0'),
    ('the ring size word left out', '0xbbc,0xb80,0xb84,0xb8c}', '0xbbc,0xb80,0xb84,0xb84}'),
    ('the second auxiliary buffer left out', '0xbb8,0xbbc,0xb80', '0xbb8,0xbb8,0xb80'),
    ('the reconstruction pair left out', '0xbb0,0xbb4,0xbb8', '0xbb0,0xbb0,0xbb8'),
    ('the chroma source address left out', '{0xa78,0xa7c,0xa80,', '{0xa78,0xa78,0xa80,'),
    ('a fast start after the IDR picture', 's->ordinal>=2', 's->ordinal>=1'),
    ('a fast start for every picture', 's->ordinal>=2', 's->ordinal>=0'),
    ('the fast words not written', 'r=SS_STACK_CALL(a733_h264_encode_ops.write_many, s->ops.write_many)'
     '(s->context,s->token,pairs,A733_H264_ENCODE_FAST_PAIRS,s->deadline);',
     'r=1;(void)pairs;'),
]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output
out.mkdir(parents=True, exist_ok=False)
for name, digest in PINS.items():
    assert hashlib.sha256((LIBS / name).read_bytes()).hexdigest() == digest, f'{name} differs from the pinned library'


def build(root, binary):
    include = ['-I', root / 'include'] if root != ROOT else []
    units = [root / s if (root / s).exists() else ROOT / s
             for s in ('drivers/video/a733_video_h264_encode.c', 'drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c')]
    result = subprocess.run(list(map(str, [CLANG, '-std=c11', '-Wall', '-Wextra', '-O1', '-g', '-fsanitize=address,undefined',
                                           '-fno-sanitize-recover=all', *include, '-I', ROOT / 'include',
                                           ROOT / 'checks/a733-video-encode-h264-fast.c', *units, '-o', binary])),
                            capture_output=True, text=True)
    assert result.returncode == 0, result.stderr[-2000:]


traces = {}


def trace(picture):
    if picture not in traces:
        w, h, s, f = picture
        d = out / 'traces' / f'{w}x{h}-s{s}-f{f}'
        run = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/h264-encode-trace.py'), '--libraries', str(LIBS), '--output', str(d),
                              '--width', str(w), '--height', str(h), '--stride', str(s), '--format', str(f), '--frames', '4'],
                             capture_output=True, text=True)
        assert run.returncode == 0, (picture, run.stderr[-1500:])
        r = json.loads((d / 'result.json').read_text())
        assert r['passed'], picture
        groups, cur = [], None
        for m in r['mmio']:
            if m['offset'] == 0xa00:
                cur = {}
                groups.append(cur)
            cur[m['offset']] = m['value']
        assert len(groups) == 4, picture
        palloc = [a['address'] for a in r['allocations'] if a['kind'] == '__EncAdapterMemPalloc']
        traces[picture] = (groups, palloc)
    return traces[picture]


def difference(binary, picture):
    groups, palloc = trace(picture)
    w, h, s, f = picture
    cursors = [groups[2][0xb88] // 8 - 9, groups[3][0xb88] // 8 - 9]
    argv = [w, h, s, f, groups[0][0xa78], groups[1][0xa78]] + palloc[:8] + cursors
    run = subprocess.run([str(binary), *map(str, argv)], capture_output=True, text=True)
    if run.returncode != 0:
        return 'the harness failed: ' + run.stderr[-300:]
    e = json.loads(run.stdout)
    if 'error' in e:
        return e['error']
    if e['equal'] != [1, 1, 1, 1]:
        return f"register files differ after pictures {[k for k, v in enumerate(e['equal']) if not v]}"
    for k in (0, 1):
        for o, v in e['pairs'][k]:
            if groups[k + 2].get(o) != v:
                return f'picture {k + 2} word {o:#x}: executor {v:#x}, library {groups[k + 2].get(o)}'
        if [o for o, _ in e['pairs'][k]] != FAST:
            return f"fast words {[hex(o) for o, _ in e['pairs'][k]]}"
    writes = [o for o, _ in e['fast_writes']]
    if writes != FAST + [0xb20, 0xb18, 0xb18, 0xb1c]:
        return f'writes of the last picture: {[hex(o) for o in writes]}'
    if e['full_writes'] < 75:
        return f"the full sequence wrote {e['full_writes']} words"
    return None


binary = out / 'fast'
build(ROOT, binary)
for picture in GRID:
    d = difference(binary, picture)
    assert d is None, (picture, d)
refused = []
for i, (name, old, new) in enumerate(MUTANTS):
    text = (ROOT / EXECUTOR).read_text()
    assert text.count(old) == 1, (name, old[:60])
    root = out / 'mutants' / str(i)
    (root / EXECUTOR).parent.mkdir(parents=True)
    (root / EXECUTOR).write_text(text.replace(old, new))
    mutant = root / 'fast'
    try:
        build(root, mutant)
    except AssertionError:
        refused.append(dict(mutant=name, refused_by='build'))
        continue
    caught = None
    for picture in GRID:
        d = difference(mutant, picture)
        if d:
            caught = f'{picture}: {d}'
            break
    assert caught, ('mutant survived', name)
    refused.append(dict(mutant=name, refused_by=caught))
record = dict(libraries=PINS, grid=[list(p) for p in GRID], mutants_refused=refused,
              inputs={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS})
(out / 'result.json').write_text(json.dumps(record, indent=1) + '\n')
print(f'PASS H.264 fast start: registers equal the full sequence after every picture for {len(GRID)} sizes, {len(refused)} mutants refused')
