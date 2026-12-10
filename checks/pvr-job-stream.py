#!/usr/bin/env python3
"""Compare all BXM Vulkan job payloads with the pinned drm/imagination stream parser."""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

GATE_RUNS = [['--sources', '{cache}/sources/gpu/board-2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/imagination',
              '--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
JOBS = ('geom', 'frag', 'compute', 'transfer')
if not __debug__:
    raise SystemExit('checks require assertions')

SHIM = """
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t aligned_u64 __attribute__((aligned(8)));
#define __aligned(n) __attribute__((aligned(n)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof(*(a)))
#define BIT(n) (1u << (n))
#define BIT_MASK(n) BIT(n)
#define _BITULL(n) (1ull << (n))
#define U32_MAX UINT32_MAX
#define ALIGN(x,a) (((x)+(a)-1)&~((a)-1))
#include "pvr_device_info.h"
#include "pvr_rogue_fwif_client.h"
#include "pvr_rogue_fwif_stream.h"
#include "pvr_stream.h"
struct pvr_device {u32 stream_musthave_quirks[PVR_STREAM_TYPE_MAX][PVR_STREAM_EXTHDR_TYPE_MAX];};
static bool pvr_device_has_feature(struct pvr_device *p, u32 f)
{(void)p; return f == PVR_FEATURE_GPU_MULTICORE_SUPPORT || f == PVR_FEATURE_TPU_DM_GLOBAL_REGISTERS;}
static bool pvr_device_has_uapi_quirk(struct pvr_device *p, u32 q) {(void)p; (void)q; return false;}
"""


def reference(sources, output):
    manifest = {item['path']: item['sha256'] for item in json.loads((sources.parent / 'manifest.json').read_text())}

    def read(name):
        data = (sources / name).read_bytes()
        assert hashlib.sha256(data).hexdigest() == manifest['imagination/' + name], name
        return data.decode()

    for header in ('pvr_device_info.h', 'pvr_rogue_fwif_client.h', 'pvr_rogue_fwif_client_check.h',
                   'pvr_rogue_fwif_shared.h', 'pvr_rogue_fwif_shared_check.h', 'pvr_rogue_fwif_stream.h', 'pvr_stream.h'):
        (output / header).write_text(re.sub(r'^#include <linux/[^>]+>\n', '', read(header), flags=re.M))
    definitions = read('pvr_stream_defs.c')
    parser = read('pvr_stream.c')
    flags = read('pvr_job.c')
    ref = '// SPDX-License-Identifier: GPL-2.0-only OR MIT\n/* Copyright (c) 2023 Imagination Technologies Ltd. */\n'
    ref += SHIM + definitions[definitions.index('#define PVR_STREAM_DEF_SET'):
                              definitions.index('static const struct pvr_stream_def rogue_fwif_static_render')]
    ref += parser[parser.index('static __always_inline bool'):parser.index('/**\n * pvr_stream_create_musthave_masks')]
    ref += '\n'.join(re.findall(r'^#define DRM_PVR_SUBMIT_JOB_\w+ _BITULL\(\d+\)', read('include/pvr_drm.h'), re.M))
    for job in JOBS:
        ref += '\n' + re.search(r'static u32\nconvert_' + job + r'_flags\(.*?\n\}', flags, re.S)[0]
    ref += '\nint reference(unsigned kind, u32 flags, void *src, size_t n, void *dst) {\n'
    ref += 'struct pvr_device device = {0};\nswitch (kind) {\n'
    for i, job in enumerate(JOBS):
        ref += f'''case {i}: {{
        struct rogue_fwif_cmd_{job} cmd = {{0}};
        if (pvr_stream_process(&device, &pvr_cmd_{job}_stream, src, n, &cmd)) return 0;
        cmd.flags = convert_{job}_flags(flags);
        memcpy(dst, &cmd, sizeof(cmd));
        return sizeof(cmd);
        }}
'''
    return ref + '} return 0; }\n'


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--sources', required=True, type=Path)
    ap.add_argument('--output', required=True, type=Path)
    ap.add_argument('--calls', type=Path, help='Also compare Mesa jobs from a gpu-vulkan calls.txt capture')
    args = ap.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    ref = args.output / 'reference.c'
    ref.write_text(reference(args.sources, args.output))
    library = args.output / 'streams.so'
    subprocess.run(['clang-21', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',
                    '-I' + str(ROOT / 'include'), str(ref), str(ROOT / 'drivers/gpu/pvr_job_stream.c'),
                    '-o', str(library)], check=True)
    lib = ctypes.CDLL(str(library.resolve()))
    cargs = [ctypes.c_uint, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
    lib.reference.argtypes = cargs
    lib.pvr_job_stream_decode.argtypes = [*cargs, ctypes.c_size_t]
    checks = 0

    def compare(kind, flags, data):
        nonlocal checks
        golden = ctypes.create_string_buffer(480)
        n = lib.reference(kind, flags, data, len(data), golden)
        assert n > 0, (kind, flags)
        # Both caller buffers can be unaligned. Check every byte past the command.
        backing = ctypes.create_string_buffer(b'!' + data)
        output = ctypes.create_string_buffer(b'!' * 482)
        dst = ctypes.byref(output, 1)
        src = ctypes.byref(backing, 1)
        assert lib.pvr_job_stream_decode(kind, flags, src, len(data), dst, 480)
        assert output.raw[1:1+n] == golden.raw[:n], (kind, flags)
        assert output.raw[:1] + output.raw[n+1:-1] == b'!' * (482-n)
        original = output.raw
        invalid = [(kind, flags, data[:-1], n), (kind, flags, data + b'?', n),
                   (kind, flags, data[:4] + b'\1' + data[5:], n), (kind, flags, bytes(4) + data[4:], n),
                   (kind, flags, data, n-1), (kind, 1 << 31, data, n), (4, flags, data, n)]
        for k, f, bad, capacity in invalid:
            assert not lib.pvr_job_stream_decode(k, f, bad, len(bad), dst, capacity)
            assert output.raw == original
        assert not lib.pvr_job_stream_decode(kind, flags, src, len(data), src, n)
        assert backing.raw[1:-1] == data
        checks += 1

    # Tag each register byte, including fields that a small Mesa shader leaves zero.
    for k, (size, bits) in enumerate(((40, 3), (384, 8), (44, 2), (176, 1))):
        data = struct.pack('<II', size, 0) + bytes((i % 253) + 1 for i in range(size - 8))
        for flags in [0, (1 << bits)-1, *(1 << i for i in range(bits))]:
            compare(k, flags, data)
    if args.calls:
        for line in args.calls.read_text().splitlines():
            if line.startswith('job '):
                _, header, stream = line.split()
                kind, _, flags, size = struct.unpack_from('<4I', bytes.fromhex(header))
                data = bytes.fromhex(stream)
                assert size == len(data)
                compare(kind, flags, data)
    print(f'PASS {checks} BXM payload comparisons with the kernel stream parser and flag conversion')


if __name__ == '__main__':
    main()
