#!/usr/bin/env python3
"""Check the application interface without an external application checkout.

The host header (include/sunstone_host.h) is compiled for the host and for AArch64 with -Wpadded, so
that its layout assertions hold on both targets. hello-compute is compiled for both
targets with -Wmissing-prototypes, then run on a host model of the OS calls (checks/sunstone-app-abi.c), which serves its
input file /input/data from a host file, with inputs at the boundaries of its checksum blocks and of its progress reports,
and at 1 MiB. Each result record carries the Adler-32 of the
input and its length, and the progress reports match the block count.
"""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import zlib

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{output}', '--cc', '/usr/bin/clang', '--clang', '/usr/bin/clang']]
p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('--build', type=Path, required=True, help='empty or absent scratch directory')
p.add_argument('--cc', default='cc')
p.add_argument('--clang', default='clang')
a = p.parse_args()
a.build.mkdir(parents=True, exist_ok=True)
assert not any(a.build.iterdir()), '%s is not empty' % a.build


def run(*argv, **kw):
    return subprocess.run([str(x) for x in argv], check=True, capture_output=True, text=True, **kw)


# 1. Compile for both targets. hello_compute_main carries its own prototype: -Wmissing-prototypes refuses it without one.
warn = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-Wpadded', '-Wmissing-prototypes']
for target, compiler, flags in [('host', a.cc, []),
                                ('aarch64', a.clang, ['--target=aarch64-none-elf', '-ffreestanding', '-mgeneral-regs-only'])]:
    out = a.build / target
    out.mkdir()
    # The header is for the OS, the loader and host tools; its layout assertions must hold on both targets too.
    run(compiler, *warn, *flags, '-I', ROOT / 'include', '-fsyntax-only', '-x', 'c', '-include', 'sunstone_host.h', '/dev/null')
    run(compiler, *warn[:-2], '-Wmissing-prototypes', *flags, '-I', ROOT / 'include', '-O2', '-c', ROOT / 'apps/hello-compute/main.c',
        '-o', out / 'hello-compute.o')
# C++ rejects a second declaration with different language linkage.
run(a.clang, '-std=c++17', '-pedantic-errors', '-I', ROOT / 'include', '-fsyntax-only', '-x', 'c++', '-', input="""
#include "sunstone_app.h"
#include "sunstone_dma.h"
#include "sunstone_g2d.h"
#include "sunstone_hogp.h"
#include "sunstone_ssh.h"
#include "sunstone_wifi.h"
extern "C" decltype(ss_dma_open) ss_dma_open;
extern "C" decltype(ss_g2d_run) ss_g2d_run;
extern "C" decltype(ss_hogp_start) ss_hogp_start;
extern "C" decltype(ss_ssh_serve) ss_ssh_serve;
extern "C" decltype(ss_wifi) ss_wifi;
""")
model = a.build / 'model'
run(a.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'include', ROOT / 'checks/sunstone-app-abi.c',
    ROOT / 'apps/hello-compute/main.c', '-o', model)


# 2. Run hello-compute on inputs at block and region boundaries.
def stream(n):
    out, counter = bytearray(), 0
    while len(out) < n:
        out += hashlib.sha256(counter.to_bytes(8, 'little')).digest()
        counter += 1
    return bytes(out[:n])


cases = [b'', b'Wikipedia', stream(5552), stream(5553), stream(5552 * 12), stream(5552 * 12 + 1), stream(1 << 20)]
for i, data in enumerate(cases):
    source, result = a.build / ('input-%d.bin' % i), a.build / ('result-%d.bin' % i)
    source.write_bytes(data)
    done = run(model, source, result)
    record = result.read_bytes()
    magic, version, size, epoch, generation, status, payload = struct.unpack_from('<7Q', record)
    assert (magic, version, size, status, payload) == (0x31544c5553455241, 1, 56 + 48, 1, 16) and len(record) == size
    adler, reserved, length = struct.unpack_from('<IIQ', record, 56)
    assert (adler, reserved, length) == (zlib.adler32(data), 0, len(data)), (i, hex(adler))
    reports = int(re.fullmatch(r'progress (\d+)\n', done.stderr).group(1))
    assert reports == -(-len(data) // (5552 * 12)), (i, reports)
assert zlib.adler32(b'Wikipedia') == 0x11e60398
print('PASS application interface: layouts on both targets, hello-compute on %d input sizes' % len(cases))
