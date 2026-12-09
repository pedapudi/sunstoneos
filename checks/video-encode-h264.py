#!/usr/bin/env python3
"""Compare the H.264 executor's programming, buffer sizes and stream headers with the pinned vendor library's, over a grid of sizes.

tools/h264-encode-trace.py runs the pinned libraries' own instructions (H264EncOpenVer2, H264SetParameterVer2, H264InitVer2 and
H264EncEncodeVer2 for an IDR and a P picture) in isolated Unicorn for a picture size, stride and pixel format. checks/a733-video-encode-h264.c
prints what drivers/video/a733_video_h264_encode.c computes for the same picture, placing the buffers where the library placed its
allocations. For every picture of the grid this check requires that

- the four buffer sizes the library allocates (reconstruction, auxiliary, line, miscellaneous) equal the executor's;
- each of the 68 words the executor programs for the IDR and for the first P picture ends with the value the library writes (the
  trigger word 0xb18 excepted: the library ends on the trigger);
- the miscellaneous buffer's contents (the rate table the library writes into it before the first picture) equal the executor's;
- the stream headers (sequence and picture parameter sets) equal the 22 to 38 bytes the library writes, including the crop of a size
  that is not a whole number of macroblocks, and the level is the one the trace was run with;
- a size outside the executor's parameters is refused.

The mutants each change one rule of the executor and must make some picture of the grid differ."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import pickle
import gzip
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
CHECK_INPUTS = ['drivers/video/a733_video_h264_encode.c', 'include/a733_video_h264_encode.h', 'checks/a733-video-encode-h264.c',
                'tools/h264-encode-trace.py', 'drivers/video/a733_video_jpeg_encode.c']
EXECUTOR = 'drivers/video/a733_video_h264_encode.c'
# (width, height, stride, format)
GRID = ([(w, h, w, 0) for w, h in [(96, 48), (96, 96), (100, 50), (130, 66), (144, 96), (160, 96), (176, 144), (192, 128), (194, 96),
                                   (208, 96), (226, 96), (256, 144), (320, 240), (352, 288), (384, 216), (512, 384), (640, 360), (640, 480),
                                   (704, 576), (800, 600), (960, 540), (1024, 768), (1280, 720), (1280, 960), (1920, 1080),
                                   (1920, 1088), (2048, 1152), (2560, 1440), (3840, 2160), (4096, 2304), (98, 64), (2000, 100)]]
        + [(640, 480, 640, f) for f in (1, 2, 3)]
        + [(640, 480, 704, 0), (1280, 720, 1536, 2), (100, 50, 112, 3), (96, 96, 128, 1)])
REFUSED = [(94, 96, 94, 0), (96, 46, 96, 0), (97, 96, 97, 0), (96, 97, 96, 0), (640, 480, 639, 0), (640, 480, 640, 4), (0, 480, 0, 0),
           (4098, 2304, 4098, 0), (4096, 2306, 4096, 0), (8192, 4320, 8192, 0), (640, 480, 8193, 0)]
MUTANTS = [
    ('the chroma plane of 64-row groups', '(((h16+127u)&~127u)*pitch)>>1', '(((h16+63u)&~63u)*pitch)>>1'),
    ('the luma rows without the 71', '((h16+71u)&~63u)*pitch', '((h16+0u)&~63u)*pitch'),
    ('the pitch not rounded to 32', 'pitch=up(w16,32)', 'pitch=w16'),
    ('the auxiliary buffer without the wide extra', '+32u*ceil_div(mw,48))*', '+0u*ceil_div(mw,48))*'),
    ('the line buffer of the width, not its 16-aligned', '.line=8u*w16', '.line=8u*width'),
    ('the miscellaneous buffer without its rows', '500u+12u*mh', '500u+12u*8u'),
    ('the level rate limit ignored', '{50,19660},{51,32768}', '{50,22080},{51,36864}'),
    ('the rate table scaled by the wrong factor', '{38,26,45,19,51,13}', '{38,26,45,19,51,14}'),
    ('the rate table in natural word order', '{0,2,4,1,3,5}', '{0,1,2,3,4,5}'),
    ('the Baseline profile declared', 'static const uint8_t head[]={0,0,0,1,0x67,0x64,0};', 'static const uint8_t head[]={0,0,0,1,0x67,0x42,0};'),
    ('the picture parameter set without the 8x8 transform', '0xce,0x3c,0xb0};', '0xce,0x3c,0x80};'),
    ('the crop not written', 'if(right||bottom){', 'if(0){'),
    ('the crop of the width only', 'put_ue(&b,0);put_ue(&b,bottom);}', 'put_ue(&b,0);put_ue(&b,0);}'),
    ('the height in macroblocks rounded down', 'put_ue(&b,mh-1)', 'put_ue(&b,height/16u-1u)'),
    ('the picture size in eighths of the width', 'case 0xa00:*value=ceil_div(w,8)<<16|ceil_div(h,8)', 'case 0xa00:*value=(w/8)<<16|ceil_div(h,8)'),
    ('the format code ignored', '|a733_jpeg_encode_format_code(job->format)<<24;break;', ';break;'),
    ('the P picture control without its extra bit', '(wide?0x100u:0)', '0'),
    ('the extra bit from 192', 'w16>192u', 'w16>=192u'),
    ('the picture control columns rounded down', '0x1au|ceil_div(mw,48)<<10', '0x1au|(mw/48)<<10'),
    ('the P word of 3 over 80 from the width', '(3u*w16/80u)<<16|w16/160u', '(3u*w/80u)<<16|w/160u'),
    ('the second P word swapped', '(w16/5u)<<16|13u*w16/80u', '(13u*w16/80u)<<16|w16/5u'),
    ('the chroma plane address from the luma extent of the picture', 'case 0xba4:*value=(ref+z.recon_y)>>8', 'case 0xba4:*value=(ref+z.recon/2u)>>8'),
    ('the reference of a P picture its own reconstruction', 'ref=(uint32_t)job->buffers[A733_H264_ENCODE_RECON0+prior].iova', 'ref=recon'),
    ('the chroma source from the width, not the stride', 'luma=job->stride*h', 'luma=w*h'),
    ('the third source plane a half beyond the second', 'input+luma+luma/4u', 'input+luma+luma/2u'),
    ('an odd side admitted', '((width|height)&1u)||', ''),
    ('a width below 96 admitted', 'width<A733_H264_ENCODE_MIN_WIDTH||', ''),
    ('a size above the level limit admitted', '>A733_H264_ENCODE_MAX_MACROBLOCKS)return 0', '>4u*A733_H264_ENCODE_MAX_MACROBLOCKS)return 0'),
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
             for s in ('drivers/video/a733_video_h264_encode.c', 'drivers/video/a733_video_jpeg_encode.c',
                       'drivers/video/a733_video_jpeg_encode_tables.c', 'drivers/video/a733_range.c')
             if (ROOT / s).exists()]
    result = subprocess.run(list(map(str, [CLANG, '-std=c11', '-Wall', '-Wextra', '-O1', '-g', '-fsanitize=address,undefined',
                                           '-fno-sanitize-recover=all', *include, '-I', ROOT / 'include',
                                           ROOT / 'checks/a733-video-encode-h264.c', *units, '-o', binary])),
                            capture_output=True, text=True)
    assert result.returncode == 0, result.stderr[-2000:]


traces = {}


def trace(picture):
    if picture not in traces:
        w, h, s, f = picture
        d = out / 'traces' / f'{w}x{h}-s{s}-f{f}'
        run = subprocess.run([PYTHON, '-B', str(ROOT / 'tools/h264-encode-trace.py'), '--libraries', str(LIBS), '--output', str(d),
                              '--width', str(w), '--height', str(h), '--stride', str(s), '--format', str(f), '--frames', '2'],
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
        assert len(groups) == 2, picture
        snapshot = pickle.load(gzip.open(d / 'frame1.pkl.gz'))
        header = b''
        for at, data in snapshot['memory']:
            i = data.find(bytes([0, 0, 0, 1, 0x67]))
            if i >= 0:
                j = data.find(bytes([0, 0, 0, 1, 0x68]), i)
                header = data[i:j + 8]
        palloc = [a['address'] for a in r['allocations'] if a['kind'] == '__EncAdapterMemPalloc']
        misc = b''
        for at, data in snapshot['memory']:
            if at <= palloc[7] < at + len(data):
                misc = data[palloc[7] - at:palloc[7] - at + [a['bytes'] for a in r['allocations'] if a['kind'] == '__EncAdapterMemPalloc'][7]]
        sizes = [a['bytes'] for a in r['allocations'] if a['kind'] == '__EncAdapterMemPalloc']
        traces[picture] = (r, groups, header, palloc, sizes, r['inputs']['level'], misc)
    return traces[picture]


def executor(binary, picture):
    r, groups, header, palloc, sizes, level, _ = trace(picture) if picture not in REFUSED else (None,) * 7
    w, h, s, f = picture
    if r is None:
        args_ = [w, h, s, f] + [0x1000] * 12
    else:
        cursors = [groups[0][0xb88] // 8 - 10, groups[1][0xb88] // 8 - 9]
        args_ = [w, h, s, f, groups[0][0xa78], groups[1][0xa78]] + palloc[:8] + cursors
    run = subprocess.run([str(binary), *map(str, args_)], capture_output=True, text=True)
    assert run.returncode == 0, run.stderr[-1500:]
    return json.loads(run.stdout)


def difference(binary, picture):
    """The first way the executor differs from the library for a picture, or None."""
    e = executor(binary, picture)
    if e['refused']:
        return 'refused'
    r, groups, header, palloc, sizes, level, misc = trace(picture)
    # recon0, aux0, line0 and misc: the library's own sizes.
    lib = [sizes[1], sizes[3], sizes[5], sizes[7]]
    mine = [e['sizes'][1], e['sizes'][3], e['sizes'][4], e['sizes'][5]]
    if lib != mine:
        return f'sizes: executor {mine}, library {lib}'
    if e['level'] != level:
        return f'level: executor {e["level"]}, library {level}'
    if bytes.fromhex(e['misc']) != misc:
        return 'the miscellaneous buffer differs'
    if bytes.fromhex(e['headers']) != header:
        return f'headers: executor {e["headers"]}, library {header.hex()}'
    for k in range(2):
        words = {}
        for o, v in e['pictures'][k]:
            words[o] = v
        for o, v in words.items():
            if o in (0xb18,):
                continue
            if groups[k].get(o) != v:
                return f'picture {k} word {o:#x}: executor {v:#x}, library {groups[k].get(o)}'
    return None


binary = out / 'h264'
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
    mutant = root / 'h264'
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
print(f'PASS video H.264 grid: executor equals the library for {len(compared)} pictures, {len(REFUSED)} refused, {len(refused)} mutants refused')
