#!/usr/bin/env python3
"""Check the Vulkan replay package reader and its record builders
(drivers/gpu/pvr_replay.c) on a package with the recorded triangle's shape:
the HWRT records against the native render target, the free-list records
against drm/imagination's rules, the commands' kernel fields, and refusal of
mutated packages. --package adds a package that tools/gpu-vulkan.py wrote."""
import argparse
import importlib.util
import json
from pathlib import Path
import runpy
import struct
import subprocess

GATE_RUNS = [['--output', '{output}']]
if not __debug__: raise SystemExit('checks require assertions; unset PYTHONOPTIMIZE and do not pass -O')
ROOT = Path(__file__).resolve().parents[1]


def vulkan_tool():
    spec = importlib.util.spec_from_file_location('gpu_vulkan', ROOT / 'tools/gpu-vulkan.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_fence_result(tool):
    decoder = runpy.run_path(str(ROOT / 'apps/vulkan-replay/host.py'))
    # One BUILD and two measured frames, rendered into a linear 64x64 image.
    header = [0x5052564b, 6, 0, 0, 3, 3, 6, 64, 64, 256, 0, 0, 4096, 3, 3, 0, 450, 0, 0, 0, 0, 0]
    image = bytes(v for _, rgba in tool.expected()[0] for v in rgba)
    data = decoder['HEADER'].pack(*header) + bytes(decoder['FRAME'].size * decoder['FRAMES']) + image
    for comparison, timings in (
            ('greater-or-equal', (400, 410, 0, 0, 0, 0, 0)),
            ('equal', (400, 50410, 50010, 2, 4, 400, 1)),
            ('inconclusive', (400, 50410, 50010, 2, 4, 400, 0)),  # unknown dependency cursor
            ('inconclusive', (400, 50410, 50010, 3, 4, 400, 1)),  # geometry already done
            ('inconclusive', (1300, 410, 0, 0, 0, 0, 0))):       # slow control
        decoded = decoder['decode'](data + decoder['FENCE'].pack(*timings))
        assert decoded['fence']['comparison'] == comparison, decoded['fence']
        assert bool(decoder['failures'](decoded)) == (comparison == 'inconclusive')
    header[1] = 5
    legacy = decoder['decode'](decoder['HEADER'].pack(*header) + data[decoder['HEADER'].size:])
    assert 'fence' not in legacy and not decoder['failures'](legacy)


def synthetic(tool, version):
    """A 64 x 64 package laid out as Mesa lays out the triangle: both lists
    PM-protected, the image marked, both region-header arrays in one page."""
    size = 64
    buffers = [  # GPU address, bytes, DRM flags
        (0x8000000000, 4096, 0),          # 0: render-context callstack
        (0x8000009000, 65536 * 4, 3),     # 1: global free list
        (0x80000b4000, 8192, 3),          # 2: local free list
        (0x80000b6000, size * size * 4, 4),  # 3: image
        (0x80000c1000, 4096, 1),          # 4: vheap table
        (0x80000c2000, 4096, 1),          # 5: tail pointer cache
        (0x80000c3000, 8192, 3),          # 6: two mlists
        (0xdbf0001000, 4096, 1),          # 7: both region-header arrays
    ]
    contents = [bytearray(-(-n // tool.PAGE) * tool.PAGE) for _, n, _ in buffers]
    for i in range(size * size):
        struct.pack_into('<I', contents[3], 4 * i, 0x5a000000 | i)
    hwrt = bytearray(136)
    struct.pack_into('<QIIQQ', hwrt, 0, 0x80000c2000, 128, 0, 0x80000c1000, 0)
    struct.pack_into('<QQQ', hwrt, 32, 0x80000c3000, 0, 0xdbf0001000)
    struct.pack_into('<QQQ', hwrt, 56, 0x80000c4000, 0, 0xdbf0001080)
    struct.pack_into('<IIII6III', hwrt, 88, size, size, 1, 1, 0, 0, 0, 0, 0, 0, 16, 11)
    # The same three submissions as finished v1 commands or v2 streams.
    jobs = []
    for flags, size_cmd, size_stream, offset, word in ((0, 112, 40, 16, 11),
                                                       (64, 480, 384, 112, 22),
                                                       (0, 480, 384, 112, 33)):
        if version == 1:
            command = bytearray(size_cmd)
            struct.pack_into('<Q', command, offset, word)
            jobs.append(command)
        else:
            stream = bytearray(size_stream)
            struct.pack_into('<IIQ', stream, 0, size_stream, 0, word)
            jobs.append(struct.pack('<I', flags) + stream)
    switch = [0x1000 + i for i in range(23)]
    lists = ((0x8000009000, 512, 65536, 256, 13), (0x80000b4000, 32, 32, 0, 0))
    header_end = tool.HEADER.size + sum(map(len, jobs))
    header_bytes = header_end + tool.BO_RECORD.size * len(buffers)
    at = -(-header_bytes // tool.PAGE) * tool.PAGE
    records = []
    for (address, n, flags), data in zip(buffers, contents):
        records.append(tool.BO_RECORD.pack(address, n, at, flags, 0))
        at += len(data)
    header = tool.HEADER.pack(tool.MAGIC, version, header_end, len(buffers), 3, 0, size * 4, size, size,
                              0x8000000040, *switch, *lists[0], *lists[1], bytes(hwrt))
    blob = bytearray(header + b''.join(jobs) + b''.join(records))
    for data in contents:
        blob += bytes(-len(blob) % tool.PAGE) + data
    return bytes(blob)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--package', type=Path, action='append', default=[])
    parser.add_argument('--equivalent', nargs=2, type=Path, metavar=('VERSION1', 'VERSION2'))
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    tool = vulkan_tool()
    check_fence_result(tool)
    assert tool.HEADER.size == 416 and tool.BO_RECORD.size == 32
    packages = [args.output / f'synthetic-v{v}.bin' for v in (1, 2)]
    for version, path in enumerate(packages, 1):
        path.write_bytes(synthetic(tool, version))
    binary = args.output / 'gpu-render-replay'
    subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'checks/host'),
                    str(ROOT / 'checks/gpu-render-replay.c'), str(ROOT / 'drivers/gpu/pvr_replay.c'),
                    str(ROOT / 'drivers/gpu/pvr_job_stream.c'), str(ROOT / 'drivers/gpu/pvr_render_target.c'),
                    '-o', str(binary)], check=True)
    results = {}
    for pair in [packages, *([args.equivalent] if args.equivalent else [])]:
        subprocess.run([str(binary), *pair], check=True, capture_output=True)
    for path in [*packages, *args.package, *(args.equivalent or [])]:
        out = subprocess.run([str(binary), str(path)], check=True, capture_output=True, text=True).stdout
        value = json.loads(out)
        # 512 initial global pages at a 13 % threshold hold 64 back (at most
        # grow, 256); the local list starts full.
        assert (value['global_current'], value['global_ready'], value['local_current'], value['local_ready'],
                value['pm_pages']) == (448, 64, 32, 0, 544), value
        # The global list grows by 256 pages per request (four checked).
        assert value['growth_steps'] == 4, value
        results[str(path)] = value
    (args.output / 'results.json').write_text(json.dumps(results, indent=1) + '\n')
    print(f'PASS GPU replay package: {len(results)} package(s), '
          f'{min(v["refused_mutants"] for v in results.values())} refused mutants each, '
          f'{min(v["growth_steps"] for v in results.values())} growth steps')


if __name__ == '__main__':
    main()
