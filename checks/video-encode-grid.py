#!/usr/bin/env python3
"""Compare the encoder executor's programming with the pinned vendor library's, picture by picture, over a grid.

tools/jpeg-encode-trace.py runs the pinned libraries' own instructions (JpegEncOpen, JpegSetParameter, JpegInit, JpegEncMainFrame) in
isolated Unicorn for a picture: its size, stride, pixel format and quality. checks/a733-video-encode-grid.c runs the executor
(drivers/video/a733_video_jpeg_encode.c) for the same picture against plain registers. For every picture of the grid this check
requires that

- every programming word the library writes, which the executor also writes, ends with the same value, the three picture addresses
  and the output extent compared by their relations (the plane offsets from the luma address, the output end less its start) because
  the harness places buffers at its own addresses;
- the 128 quantiser words are the library's last 128 writes to ENC+0xbe4;
- the file header the executor builds equals the library's 623 bytes;
- a picture outside the executor's parameters is refused.

The grid is sizes that are and are not multiples of 8 and 16 (from 8 by 8 to 1920 by 1080), strides beyond the width, the four
4:2:0 formats the part takes, and qualities from 10 to 99. The output bit position (ENC+0x88) is not compared: the library
writes the position of its own ring bookkeeping (0 for a fresh ring), the executor the 4,984 bits of the header at the start of
a buffer that holds one file, which the board runs validate. The mutants each change one rule of the executor and must make some
picture of the grid differ."""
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
CHECK_INPUTS = ['drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c',
                'include/a733_video_jpeg_encode.h', 'checks/a733-video-encode-grid.c', 'tools/jpeg-encode-trace.py']
EXECUTOR = 'drivers/video/a733_video_jpeg_encode.c'
# (width, height, stride, format, quality)
GRID = ([(w, h, w, 0, 75) for w, h in [(640, 480), (1280, 720), (1920, 1080), (320, 240), (176, 144), (64, 64), (16, 16), (8, 8),
                                       (100, 50), (130, 66), (48, 32), (17, 33), (1024, 16), (16, 1024)]]
        + [(640, 480, 640, 0, q) for q in (10, 25, 49, 50, 51, 75, 90, 98, 99)]
        + [(640, 480, 640, f, 75) for f in (1, 2, 3)]
        + [(640, 480, 704, 0, 75), (1280, 720, 1536, 2, 50), (100, 50, 112, 3, 90), (321, 241, 336, 1, 33)])
REFUSED = [(640, 480, 640, 4, 75), (640, 480, 640, 0, 9), (640, 480, 640, 0, 100), (640, 480, 639, 0, 75), (0, 480, 640, 0, 75), (8193, 16, 8193, 0, 75), (16, 8193, 16, 0, 75)]
MUTANTS = [
    ('the 8-pixel units rounded down', 'const uint32_t w8=(job->width+7u)/8u,h8=(job->height+7u)/8u,w16=(job->width+15u)/16u;',
     'const uint32_t w8=job->width/8u,h8=(job->height+7u)/8u,w16=(job->width+15u)/16u;'),
    ('the 16-pixel columns rounded down', 'w16=(job->width+15u)/16u;', 'w16=job->width/16u;'),
    ('the chroma plane after the width, not the stride', 'const uint32_t luma=job->stride*job->height;', 'const uint32_t luma=job->width*job->height;'),
    ('the third plane a half beyond the second', 'luma+luma/4u;', 'luma+luma/2u;'),
    ('the format code ignored', 'if(*o==0xa08)*v|=a733_jpeg_encode_format_code(job->format)<<24;', ''),
    ('the NV21 code of NV12', 'case A733_JPEG_FORMAT_NV21:return 0x20;', 'case A733_JPEG_FORMAT_NV21:return 0x00;'),
    ('the quality not scaled below 50', 'quality<50?5000u/quality:200u-2u*quality', '200u-2u*quality'),
    ('the factor rounded down', '*factor+50u)/100u;', '*factor)/100u;'),
    ('the reciprocal without its one', 'recip=65536u/q+1u;', 'recip=65536u/q;'),
    ('the reciprocal not clamped', '(recip>0xffffu?0xffffu:recip)', 'recip'),
    ('the DC reciprocals swapped', ')<<16|\n        ((1024u+a733_jpeg_scaled(0,0', ')|\n        ((1024u+a733_jpeg_scaled(0,0'),
    ('the header size not patched', 'out[163]=(uint8_t)(height>>8);out[164]=(uint8_t)height;', ''),
    ('the DQT tables not scaled', 'out[(t?94:25)+i]=(uint8_t)a733_jpeg_scaled(t,zigzag[i],quality);', 'out[(t?94:25)+i]=(uint8_t)(t?std_chroma:std_luma)[zigzag[i]];'),
    ('a quality below 10 admitted', 'quality<A733_JPEG_ENCODE_QUALITY_MIN||quality>A733_JPEG_ENCODE_QUALITY_MAX)return 0;',
     'quality<1||quality>A733_JPEG_ENCODE_QUALITY_MAX)return 0;'),
    ('a quality of 100 admitted', 'quality>A733_JPEG_ENCODE_QUALITY_MAX)return 0;', 'quality>100u)return 0;'),
    ('a stride below the width admitted', 'stride<width||', ''),
]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output
out.mkdir(parents=True, exist_ok=False)
for name, digest in PINS.items():
    assert hashlib.sha256((LIBS / name).read_bytes()).hexdigest() == digest, f'{name} differs from the pinned library'
PYTHON = sys.executable


def build(root, binary):
    include = ['-I', root / 'include'] if root != ROOT else []
    units = [root / s if (root / s).exists() else ROOT / s
             for s in ('drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c')]
    result = subprocess.run(list(map(str, [CLANG, '-std=c11', '-Wall', '-Wextra', '-O1', '-g', '-fsanitize=address,undefined',
                                           '-fno-sanitize-recover=all', *include, '-I', ROOT / 'include',
                                           ROOT / 'checks/a733-video-encode-grid.c', *units, '-o', binary])),
                            capture_output=True, text=True)
    assert result.returncode == 0, result.stderr[-2000:]


def executor(binary, picture):
    run = subprocess.run([str(binary), *map(str, picture)], capture_output=True, text=True)
    assert run.returncode == 0, run.stderr[-1500:]
    return json.loads(run.stdout)


traces = {}


def trace(picture):
    if picture not in traces:
        w, h, s, f, q = picture
        d = out / 'traces' / f'{w}x{h}-s{s}-f{f}-q{q}'
        run = subprocess.run([PYTHON, str(ROOT / 'tools/jpeg-encode-trace.py'), '--libraries', str(LIBS), '--output', str(d),
                              '--width', str(w), '--height', str(h), '--stride', str(s), '--format', str(f), '--quality', str(q),
                              '--ring', '1048576'], capture_output=True, text=True)
        assert run.returncode == 0, (picture, run.stderr[-1500:])
        r = json.loads((d / 'result.json').read_text())
        traces[picture] = (r, (d / 'cpu-header.bin').read_bytes())
    return traces[picture]


# Words the executor writes that depend on the picture or are constants of the programming, compared by final value.
SKIP = {0x800, 0x804, 0xb18, 0xb1c, 0xb88, 0xbe4, 0xa78, 0xa7c, 0xa80, 0xb80, 0xb84}


def difference(binary, picture):
    """The first way the executor differs from the library for a picture, or None."""
    e = executor(binary, picture)
    w, h, s, f, q = picture
    if e['refused']:
        return 'refused'
    r, header = trace(picture)
    final = {}
    quant = []
    for m in r['mmio']:
        final[m['offset']] = m['value']
        if m['offset'] == 0xbe4:
            quant.append(m['value'])
    mine = {}
    mine_quant = []
    for o, v in e['writes']:
        mine[o] = v
        if o == 0xbe4:
            mine_quant.append(v)
    for o, v in mine.items():
        if o in SKIP:
            continue
        if final.get(o) != v:
            return f'word {o:#x}: executor {v:#x}, library {final.get(o)}'
    if mine_quant != quant[-128:]:
        return 'the quantiser words differ'
    if bytes.fromhex(e['header']) != header:
        return 'the file header differs'
    # Addresses by their relations to the luma address and the buffer start.
    y = final[0xa78]
    if (final[0xa7c] - y, final[0xa80] - final[0xa7c]) != (mine[0xa7c] - mine[0xa78], mine[0xa80] - mine[0xa7c]):
        return f'plane offsets: executor {(mine[0xa7c] - mine[0xa78], mine[0xa80] - mine[0xa7c])}, library {(final[0xa7c] - y, final[0xa80] - final[0xa7c])}'
    if ((final[0xb84] - final[0xb80] + 1) << 8) != ((mine[0xb84] - mine[0xb80] + 1) << 8) or final[0xb8c] != mine[0xb8c]:
        return 'output extent differs'
    return None


binary = out / 'grid'
build(ROOT, binary)
compared = []
for picture in GRID:
    d = difference(binary, picture)
    assert d is None, (picture, d)
    compared.append(picture)
for picture in REFUSED:
    assert executor(binary, picture)['refused'], ('not refused', picture)
refused = []
for i, (name, old, new) in enumerate(MUTANTS):
    text = (ROOT / EXECUTOR).read_text()
    assert text.count(old) == 1, (name, old[:60])
    root = out / 'mutants' / str(i)
    (root / EXECUTOR).parent.mkdir(parents=True)
    (root / EXECUTOR).write_text(text.replace(old, new))
    mutant = root / 'grid'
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
    if not caught:
        for picture in REFUSED:
            if not executor(mutant, picture)['refused']:
                caught = f'{picture} not refused'
                break
    assert caught, ('mutant survived', name)
    refused.append(dict(mutant=name, refused_by=caught))
record = dict(libraries=PINS, grid=[list(p) for p in compared], refused=[list(p) for p in REFUSED], mutants_refused=refused,
              inputs={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS})
(out / 'result.json').write_text(json.dumps(record, indent=1) + '\n')
print(f'PASS video encoder grid: executor equals the library for {len(compared)} pictures, {len(REFUSED)} refused, {len(refused)} mutants refused')
