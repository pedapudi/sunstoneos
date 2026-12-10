#!/usr/bin/env python3
"""Record one Mesa PowerVR Vulkan frame on the host for replay on the board.

First milestone of docs/designs/gpu-graphics.md. Subcommands, each building on
the previous one in BUILD (default ~/.cache/sunstoneos/build/gpu-vulkan):

  build      Build the pinned Mesa (the PowerVR Vulkan driver, its DRM shim and
             llvmpipe) and the host programs in tools/gpu-vulkan/.
  record     Draw the scene of tools/gpu-vulkan/scene.h with Mesa's Vulkan
             driver on the DRM shim, recording every kernel-interface call
             (record.c) into BUILD/record/.
  package    Decode the recording into BUILD/replay.bin, the board's input,
             and BUILD/replay.json, its summary.
  reference  Render the same scene with llvmpipe into BUILD/reference.rgba.
  compare    Check an image (64 x 64 RGBA8, row 0 first) against the scene's
             exact coverage and colours, and against the llvmpipe reference.
  all        build, record, package, reference, then compare the reference.

Mesa is the pinned revision of tools/gpu-conformance.py, under the MIT licence
(sources.lock.json, docs/sources.md). The DRM shim treats job submission as a
no-op, so no GPU runs on the host.
"""
import argparse
from fractions import Fraction as Q
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'tools/gpu-vulkan'
CACHE = Path.home() / '.cache/sunstoneos'
BUILD = CACHE / 'build/gpu-vulkan'
conformance = runpy.run_path(str(ROOT / 'tools/gpu-conformance.py'), run_name='gpu_conformance')
MESA_REVISION = conformance['MESA_REVISION']
MESA_SHA256 = conformance['MESA_SHA256']
MESA_ARCHIVE = conformance['MESA_ARCHIVE']
PRODUCER_HOST = conformance['PRODUCER_HOST']
PRODUCER_VENV = conformance['PRODUCER_VENV']
producer_env = conformance['producer_env']
MESA_OPTIONS = ['-Dbuildtype=release', '-Dvulkan-drivers=imagination', '-Dtools=drm-shim',
                '-Dgallium-drivers=llvmpipe', '-Dopengl=true', '-Degl=enabled', '-Dglx=disabled',
                '-Dgles1=disabled', '-Dgles2=disabled', '-Dplatforms=[]', '-Dgbm=disabled', '-Dglvnd=disabled',
                '-Dllvm=enabled', '-Dshared-llvm=enabled', '-Dmesa-clc=enabled', '-Dprecomp-compiler=enabled',
                '-Dbuild-tests=false', '-Dvideo-codecs=[]', '-Dshader-cache=disabled', '-Dvalgrind=disabled',
                '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dxmlconfig=disabled', '--wrap-mode=nodownload']
# At eight jobs the release build's largest process peaks at 2.7 GB resident.
JOBS = 8
BVNC = '36.56.104.183'
SIZE = 64

# drm/imagination interface numbers, relative to DRM_COMMAND_BASE (pvr_drm.h).
CREATE_BO, VM_MAP, VM_UNMAP, CREATE_CONTEXT, CREATE_FREE_LIST, CREATE_HWRT, SUBMIT = 1, 5, 6, 7, 9, 11, 13
CTX_RENDER = 0
JOB_GEOMETRY, JOB_FRAGMENT = 0, 1
FRAG_PARTIAL_RENDER = 1 << 6

# Firmware command layouts for BVNC 36.56.104.183: struct rogue_fwif_cmd_geom
# (112 bytes) and rogue_fwif_cmd_frag (480 bytes) of the drm/imagination headers
# pvr_rogue_fwif_client.h and pvr_rogue_fwif_shared.h. Each list is the field
# order of the kernel's stream definitions (pvr_stream_defs.c) with the
# fields this core's features select, which is also the order Mesa writes
# them (vulkan/pvr_arch_job_render.c): (offset in the command, bytes).
GEOM_BYTES, FRAG_BYTES, CASWITCH_BYTES = 112, 480, 184
GEOM_FIELDS = [(16, 8), (24, 8), (44, 4), (48, 4), (56, 4), (68, 4)]
FRAG_FIELDS = [(112, 8), (120, 8), (128, 8), (136, 8), (144, 8), (152, 8), (168, 192), (360, 8), (368, 24),
               (416, 24), (20, 32), (16, 4), (52, 4), (56, 4), (60, 4), (68, 4), (76, 4), (84, 4), (88, 4),
               (96, 4), (468, 4), (472, 4), (476, 4)]
GEOM_FLAGS_AT, FRAG_FLAGS_AT = 80, 464
# DRM job flags to firmware flags, as pvr_job.c converts them.
GEOM_FLAG_MAP = {1 << 0: 1 << 0, 1 << 1: 1 << 1, 1 << 2: 1 << 3}
FRAG_FLAG_MAP = {1 << 0: 1 << 3, 1 << 1: 1 << 7, 1 << 2: 1 << 8, 1 << 3: 1 << 26, 1 << 4: 1 << 19,
                 1 << 5: 1 << 5, 1 << 7: 1 << 15}

# Replay package (BUILD/replay.bin), little-endian. Header, then one record
# per buffer object, then the buffer contents, each starting on a 4 KiB page.
# The board maps every buffer at its recorded GPU address; its contents are
# the snapshot taken just before the submission.
MAGIC = b'SSVKRP01'
# Header fields: magic, version, header bytes, buffer count, image buffer
# index, image byte offset in that buffer, row pitch, width, height; render
# context callstack address and the 23 words of its static state (struct
# rogue_fwif_geom_registers_caswitch); global then local free list (GPU
# address, initial, maximum and grow pages, grow threshold); the HWRT dataset
# arguments (struct drm_pvr_ioctl_create_hwrt_dataset_args); the geometry,
# partial-render fragment and fragment firmware commands. The board fills the
# commands' HWRT data address and partial-render fence, as the kernel does.
HEADER = struct.Struct('<8sIIIIIIII Q23Q Q4I Q4I 136s 112s 480s 480s')
BO_RECORD = struct.Struct('<QQQII')     # GPU address, bytes, package offset, DRM flags, 0
PAGE = 4096


def run(cmd, log=None, env=None, cwd=None):
    if log is None:
        return subprocess.run(cmd, check=True, env=env, cwd=cwd)
    with open(log, 'w') as f:
        return subprocess.run(cmd, check=True, stdout=f, stderr=subprocess.STDOUT, env=env, cwd=cwd)


def lib_dir(build):
    return build / 'mesa-install/lib/x86_64-linux-gnu'


def build_mesa(build):
    env = producer_env()
    install = build / 'mesa-install'
    stamp = {'archive_sha256': MESA_SHA256, 'options': MESA_OPTIONS}
    stamp_path = build / 'mesa-stamp.json'
    if stamp_path.exists() and json.loads(stamp_path.read_text()) == stamp and \
            (lib_dir(build) / 'libvulkan_powervr_mesa.so').exists():
        return
    digest = hashlib.sha256(MESA_ARCHIVE.read_bytes()).hexdigest()
    if digest != MESA_SHA256:
        raise SystemExit(f'Mesa archive SHA-256 {digest} differs from the pin {MESA_SHA256}')
    trash = CACHE / 'trash' / f'gpu-vulkan-{os.getpid()}'
    for d in ('mesa-src', 'mesa-build', 'mesa-install'):
        if (build / d).exists():
            trash.mkdir(parents=True, exist_ok=True)
            (build / d).rename(trash / d)
    (build / 'mesa-src').mkdir()
    with tarfile.open(MESA_ARCHIVE) as tar:
        for m in tar.getmembers():
            parts = Path(m.name).parts[1:]       # strip the archive's top directory
            if parts:
                m.name = str(Path(*parts))
                tar.extract(m, build / 'mesa-src', filter='data')
    run(['nice', '-n', '10', str(PRODUCER_VENV / 'bin/meson'), 'setup', str(build / 'mesa-build'),
         str(build / 'mesa-src'), f'--prefix={install}'] + MESA_OPTIONS, build / 'mesa-configure.log', env)
    run(['nice', '-n', '10', str(PRODUCER_VENV / 'bin/ninja'), '-C', str(build / 'mesa-build'), f'-j{JOBS}',
         'install'], build / 'mesa-build.log', env)
    stamp_path.write_text(json.dumps(stamp, indent=1) + '\n')


def build_programs(build):
    env = producer_env()
    host = build / 'host'
    host.mkdir(exist_ok=True)
    include = build / 'mesa-src/include'
    flags = ['-O2', '-Wall', '-Wextra', '-Werror', f'-I{include}', f'-I{SOURCE}']
    run(['clang-21', *flags, '-shared', '-fPIC', str(SOURCE / 'record.c'), '-ldl', '-o', str(host / 'record.so')],
        env=env)
    run(['clang-21', *flags, str(SOURCE / 'triangle.c'), '-ldl', '-o', str(host / 'triangle')], env=env)
    run(['clang-21', *flags, f'-I{build / "mesa-install/include"}', str(SOURCE / 'reference.c'),
         f'-L{lib_dir(build)}', '-lEGL', f'-Wl,-rpath,{lib_dir(build)}', '-o', str(host / 'reference')], env=env)
    tools = PRODUCER_HOST / 'usr/bin'
    for stage in ('vert', 'frag'):
        spv = host / f'triangle.{stage}.spv'
        run([str(tools / 'spirv-as'), '--target-env', 'vulkan1.2', str(SOURCE / f'triangle.{stage}.spvasm'),
             '-o', str(spv)], env=env)
        run([str(tools / 'spirv-val'), '--target-env', 'vulkan1.2', str(spv)], env=env)


def build_all(build):
    build.mkdir(parents=True, exist_ok=True)
    build_mesa(build)
    build_programs(build)


def record(build):
    out = build / 'record'
    if out.exists():
        trash = CACHE / 'trash' / f'gpu-vulkan-record-{os.getpid()}'
        trash.parent.mkdir(parents=True, exist_ok=True)
        out.rename(trash)
    out.mkdir()
    lib, host = lib_dir(build), build / 'host'
    env = {'PATH': '/usr/bin:/bin', 'HOME': str(Path.home()), 'GPU_RECORD_DIR': str(out),
           'PVR_I_WANT_A_BROKEN_VULKAN_DRIVER': '1', 'PVR_SHIM_DEVICE_BVNC': BVNC,
           'LD_LIBRARY_PATH': f'{lib}:{producer_env()["LD_LIBRARY_PATH"]}',
           'LD_PRELOAD': f'{host / "record.so"} {lib / "libpowervr_noop_drm_shim.so"}'}
    # Mesa leaves a few host addresses in unused bytes of its PDS buffers;
    # without address randomization they, and so the package, repeat exactly.
    result = run(['setarch', 'x86_64', '--addr-no-randomize', str(host / 'triangle'), str(lib / 'libvulkan_powervr_mesa.so'), str(host / 'triangle.vert.spv'),
                  str(host / 'triangle.frag.spv')], out / 'triangle.log', env)
    return result


def calls(path):
    for line in path.read_text().splitlines():
        word, *rest = line.split()
        if word in ('state', 'job', 'sync'):
            yield word, [bytes.fromhex(x) for x in rest] or [b'']
        else:
            yield int(word), (int(rest[0]), bytes.fromhex(rest[1]))


def decode_stream(stream, fields, size):
    """Firmware command bytes from a drm/imagination command stream, as
    pvr_stream_process() fills them; the stream must hold exactly the main
    fields, because this core has none of the quirks of the extension headers."""
    main_len, padding = struct.unpack_from('<II', stream)
    if padding or main_len != len(stream):
        raise SystemExit(f'stream of {len(stream)} bytes declares main length {main_len} and padding {padding}')
    cmd, at = bytearray(size), 8
    for offset, n in fields:
        cmd[offset:offset + n] = stream[at:at + n]
        at += n
    if at != main_len:
        raise SystemExit(f'stream holds {main_len} bytes; this core\'s fields take {at}')
    return cmd


def convert_flags(flags, table, allowed_extra=0):
    out = 0
    for bit in range(32):
        if flags >> bit & 1:
            if (1 << bit) in table:
                out |= table[1 << bit]
            elif not (allowed_extra >> bit & 1):
                raise SystemExit(f'job flag bit {bit} has no firmware equivalent')
    return out


def package(build):
    """Decode BUILD/record into the replay package."""
    rec = build / 'record'
    bos, maps, contexts, free_lists, hwrts, jobs = {}, {}, {}, {}, {}, []
    pending_context = None
    for word, value in calls(rec / 'calls.txt'):
        if word == 'state':
            contexts[pending_context]['state'] = value[0]
            continue
        if word == 'job':
            raw, stream = value if len(value) == 2 else (value[0], b'')
            jtype, ctx, flags, length = struct.unpack_from('<IIII', raw)
            hwrt_handle, data_index = struct.unpack_from('<II', raw, 40)
            if length != len(stream):
                raise SystemExit('job stream length differs from its record')
            jobs.append({'type': jtype, 'context': ctx, 'flags': flags, 'stream': stream,
                         'hwrt': hwrt_handle, 'data': data_index})
            continue
        if word == 'sync':
            continue
        result, arg = value
        if result:
            raise SystemExit(f'call {word} failed with {result} during the recording')
        if word == CREATE_BO:
            size, handle, _, flags = struct.unpack_from('<QIIQ', arg)
            bos[handle] = {'bytes': size, 'flags': flags}
        elif word == VM_MAP:
            _, _, address, handle, _, offset, size = struct.unpack_from('<IIQIIQQ', arg)
            if offset or size != bos[handle]['bytes']:
                raise SystemExit(f'buffer {handle} is mapped in part; the replay maps whole buffers')
            maps[handle] = address
        elif word == VM_UNMAP:
            _, _, address, size = struct.unpack_from('<IIQQ', arg)
            maps = {h: a for h, a in maps.items() if a != address}
        elif word == CREATE_CONTEXT:
            ctype, _, priority, handle, _, state_len, _, callstack = struct.unpack_from('<IIiIQIIQ', arg)
            contexts[handle] = {'type': ctype, 'priority': priority, 'state_len': state_len, 'callstack': callstack}
            pending_context = handle
        elif word == CREATE_FREE_LIST:
            fields = struct.unpack_from('<QIIIIII', arg)
            free_lists[fields[6]] = dict(zip(('address', 'initial', 'maximum', 'grow', 'threshold'), fields[:5]))
        elif word == CREATE_HWRT:
            handle = struct.unpack_from('<I', arg, 132)[0]
            width, height, samples, layers = struct.unpack_from('<4I', arg, 88)
            hwrts[handle] = {'args': arg, 'free_lists': struct.unpack_from('<2I', arg, 80),
                             'width': width, 'height': height, 'samples': samples, 'layers': layers}
    submits = sum(1 for w, _ in calls(rec / 'calls.txt') if w == SUBMIT)
    if submits != 1 or len(jobs) != 3:
        raise SystemExit(f'expected one submission of three jobs, found {submits} with {len(jobs)}')
    geom, pr, frag = jobs
    if geom['type'] != JOB_GEOMETRY or pr['type'] != JOB_FRAGMENT or not pr['flags'] & FRAG_PARTIAL_RENDER or \
            frag['type'] != JOB_FRAGMENT or frag['flags'] & FRAG_PARTIAL_RENDER:
        raise SystemExit('expected geometry, partial-render fragment and fragment jobs')
    if len({(j['context'], j['hwrt'], j['data']) for j in jobs}) != 1:
        raise SystemExit('the three jobs name different contexts or HWRT data')
    context = contexts[geom['context']]
    hwrt = hwrts[geom['hwrt']]
    if context['type'] != CTX_RENDER or len(context['state']) != 8 + CASWITCH_BYTES or geom['data'] != 0:
        raise SystemExit('the jobs do not use a render context with static state and HWRT data 0')
    if (hwrt['width'], hwrt['height'], hwrt['samples'], hwrt['layers']) != (SIZE, SIZE, 1, 1):
        raise SystemExit('the jobs\' HWRT dataset is not the 64 x 64 single-sample target')
    state_len, padding = struct.unpack_from('<II', context['state'])
    if state_len != len(context['state']) or padding:
        raise SystemExit('static context state stream header is malformed')
    caswitch = struct.unpack_from('<23Q', context['state'], 8)
    local, global_ = (free_lists[h] for h in hwrt['free_lists'])

    geom_cmd = decode_stream(geom['stream'], GEOM_FIELDS, GEOM_BYTES)
    struct.pack_into('<I', geom_cmd, GEOM_FLAGS_AT, convert_flags(geom['flags'], GEOM_FLAG_MAP))
    pr_cmd = decode_stream(pr['stream'], FRAG_FIELDS, FRAG_BYTES)
    struct.pack_into('<I', pr_cmd, FRAG_FLAGS_AT, convert_flags(pr['flags'], FRAG_FLAG_MAP, FRAG_PARTIAL_RENDER))
    frag_cmd = decode_stream(frag['stream'], FRAG_FIELDS, FRAG_BYTES)
    struct.pack_into('<I', frag_cmd, FRAG_FLAGS_AT, convert_flags(frag['flags'], FRAG_FLAG_MAP))

    snapshot = rec / 'snapshot-0'
    mapped = sorted(maps.items(), key=lambda m: m[1])
    contents = {h: (snapshot / f'bo-{h}.bin').read_bytes() for h, _ in mapped}
    image = [(h, c.find(struct.pack('<I', 0x5a000000))) for h, c in contents.items()]
    image = [(h, at) for h, at in image if at >= 0 and
             all(struct.unpack_from('<I', contents[h], at + 4 * i)[0] == 0x5a000000 | i for i in range(SIZE * SIZE))]
    if len(image) != 1:
        raise SystemExit(f'expected one marked image buffer, found {len(image)}')
    image_bo, image_offset = image[0]
    image_index = [h for h, _ in mapped].index(image_bo)

    header_bytes = HEADER.size + BO_RECORD.size * len(mapped)
    at = -(-header_bytes // PAGE) * PAGE
    records, data = [], []
    for h, address in mapped:
        records.append(BO_RECORD.pack(address, bos[h]['bytes'], at, bos[h]['flags'], 0))
        data.append(contents[h])
        at += -(-bos[h]['bytes'] // PAGE) * PAGE
    header = HEADER.pack(MAGIC, 1, HEADER.size, len(mapped), image_index, image_offset, SIZE * 4, SIZE, SIZE,
                         context['callstack'], *caswitch,
                         *(free[k] for free in (global_, local)
                           for k in ('address', 'initial', 'maximum', 'grow', 'threshold')),
                         hwrt['args'], bytes(geom_cmd), bytes(pr_cmd), bytes(frag_cmd))
    blob = bytearray(header + b''.join(records))
    for chunk in data:
        blob += bytes(-len(blob) % PAGE) + chunk
    blob += bytes(-len(blob) % PAGE)
    (build / 'replay.bin').write_bytes(blob)
    summary = {
        'mesa_revision': MESA_REVISION, 'bvnc': BVNC, 'bytes': len(blob),
        'sha256': hashlib.sha256(blob).hexdigest(),
        'buffers': [{'address': f'{a:#x}', 'bytes': bos[h]['bytes'], 'flags': bos[h]['flags']} for h, a in mapped],
        'image': {'buffer': image_index, 'address': f'{maps[image_bo] + image_offset:#x}', 'row_pitch': SIZE * 4},
        'callstack': f'{context["callstack"]:#x}',
        'free_lists': {'global': {k: v for k, v in global_.items()}, 'local': {k: v for k, v in local.items()}},
        'hwrt': {k: hwrt[k] for k in ('width', 'height', 'samples', 'layers')},
        'job_flags': {'geometry': geom['flags'], 'partial_render': pr['flags'], 'fragment': frag['flags']},
    }
    (build / 'replay.json').write_text(json.dumps(summary, indent=1) + '\n')
    return summary


def reference(build):
    lib = lib_dir(build)
    env = {'PATH': '/usr/bin:/bin', 'HOME': str(Path.home()), 'EGL_PLATFORM': 'surfaceless',
           'LIBGL_ALWAYS_SOFTWARE': '1', 'GALLIUM_DRIVER': 'llvmpipe', 'MESA_SHADER_CACHE_DISABLE': 'true',
           'EGL_LOG_LEVEL': 'fatal', 'LD_LIBRARY_PATH': f'{lib}:{producer_env()["LD_LIBRARY_PATH"]}'}
    run([str(build / 'host/reference'), str(build / 'reference.rgba')], build / 'reference.log', env)


def scene():
    """Window positions, colours and clear value of scene.h, parsed from the
    header so the host model and the programs share one definition."""
    text = (SOURCE / 'scene.h').read_text()

    def number(term):
        parts = [Q(p.strip().rstrip('f')) for p in term.split('/')]
        return parts[0] / parts[1] if len(parts) == 2 else parts[0]

    def table(name):
        body = text.split(name, 1)[1].split('=', 1)[1].split(';', 1)[0]
        return [[number(x) for x in row.split(',') if x.strip()]
                for row in body.replace('{', ' ').split('}') if row.strip(' ,')]
    clear = [round(c * 255) for c in table('scene_clear')[0]]
    return table('scene_window'), table('scene_colour'), clear


def expected():
    """Per pixel: ('clear', rgba) when every sample-point edge function is
    negative, ('inside', rgba) when all are positive, and ('edge', inside) when
    the pixel centre lies on an edge, where either result is correct. Edge
    functions use exact rationals; the vertices lie on a 1/16-pixel grid, which
    every Vulkan rasterizer represents exactly."""
    window, colour, clear = scene()
    (x0, y0), (x1, y1), (x2, y2) = window
    area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
    out = []
    for y in range(SIZE):
        for x in range(SIZE):
            px, py = Q(2 * x + 1, 2), Q(2 * y + 1, 2)
            e = [((x2 - x1) * (py - y1) - (y2 - y1) * (px - x1)) / area,
                 ((x0 - x2) * (py - y2) - (y0 - y2) * (px - x2)) / area,
                 ((x1 - x0) * (py - y0) - (y1 - y0) * (px - x0)) / area]
            rgba = [round(255 * sum(e[i] * colour[i][c] for i in range(3))) for c in range(4)]
            if all(w > 0 for w in e):
                out.append(('inside', rgba))
            elif any(w < 0 for w in e):
                out.append(('clear', clear))
            else:
                out.append(('edge', rgba))
    return out, clear


def compare(image, build):
    """compare_pixels for an image file."""
    data = Path(image).read_bytes()
    if len(data) != SIZE * SIZE * 4:
        raise SystemExit(f'{image}: {len(data)} bytes, expected {SIZE * SIZE * 4}')
    result = compare_pixels(data, build, Path(image).resolve() != (build / 'reference.rgba').resolve())
    return {'image': str(image), **result}


def compare_pixels(data, build, reference=True):
    """Exact background, interior colours within one step per channel (one
    rounding of the interpolated value), and the same comparison for the
    llvmpipe reference when BUILD holds it; then the pixel count where the
    image and the reference differ."""
    model, clear = expected()

    def check(pixels):
        bad = []
        for i, (kind, rgba) in enumerate(model):
            got = list(pixels[4 * i:4 * i + 4])
            near = all(abs(a - b) <= 1 for a, b in zip(got, rgba))
            ok = got == clear if kind == 'clear' else near if kind == 'inside' else near or got == clear
            if not ok:
                bad.append((i % SIZE, i // SIZE, kind, got, rgba))
        return bad
    bad = check(data)
    result = {'pixels_outside_model': len(bad), 'first': bad[:4],
              'inside': sum(k == 'inside' for k, _ in model), 'edge': sum(k == 'edge' for k, _ in model),
              'marked_words': sum(struct.unpack_from('<I', data, 4 * i)[0] & 0xff000000 == 0x5a000000 and
                                  struct.unpack_from('<I', data, 4 * i)[0] & 0xffffff == i for i in range(SIZE * SIZE))}
    ref = build / 'reference.rgba'
    if reference and ref.exists():
        r = ref.read_bytes()
        result['reference_outside_model'] = len(check(r))
        result['pixels_differing_from_reference'] = sum(data[4 * i:4 * i + 4] != r[4 * i:4 * i + 4]
                                                        for i in range(SIZE * SIZE))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=('build', 'record', 'package', 'reference', 'compare', 'all'))
    parser.add_argument('image', nargs='?', help='compare: the 64 x 64 RGBA8 image to check')
    parser.add_argument('--build', type=Path, default=BUILD)
    args = parser.parse_args()
    build = args.build
    if args.command in ('build', 'all'):
        build_all(build)
    if args.command in ('record', 'all'):
        record(build)
    if args.command in ('package', 'all'):
        print(json.dumps({k: v for k, v in package(build).items() if k != 'buffers'}, indent=1))
    if args.command in ('reference', 'all'):
        reference(build)
    if args.command == 'compare' or args.command == 'all':
        result = compare(args.image or build / 'reference.rgba', build)
        print(json.dumps(result, indent=1))
        if result['pixels_outside_model']:
            return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
