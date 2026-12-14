#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the C result layout, the read kernel's digests and the decoder's rejection paths on the host."""
import argparse
from pathlib import Path
import struct
import subprocess
import host

p = argparse.ArgumentParser()
p.add_argument('--cc', default='cc')
p.add_argument('--build', type=Path, required=True)
a = p.parse_args()
a.build.mkdir(parents=True, exist_ok=True)
here = Path(__file__).parent
exe = a.build / 'bandwidth-model'
subprocess.run([a.cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', str(here / 'model.c'),
                str(here / 'kernel.c'), '-o', str(exe)], check=True)
payload = subprocess.check_output([str(exe)])
assert len(payload) == host.RESULT_BYTES == 1376
result = host.decode(payload)
assert [c['cores'] for c in result['configs']] == [1, 1, 2, 6, 8]
config = host.HEAD.size + 8 * 8 + 512
for offset, replacement in ((0, 0x58), (16, 7), (host.HEAD.size, 1), (config + host.CONFIG.size, 0x41),
                            (config + 24, 5), (config + 16, 0)):
    altered = bytearray(payload)
    struct.pack_into('<B' if offset < 8 else '<I', altered, offset, replacement)
    try:
        host.decode(bytes(altered))
    except ValueError:
        pass
    else:
        raise AssertionError(f'decoder accepted corruption at {offset}')
print('DRAM bandwidth result layout, fill and pass digests pass; corrupt header, fill digest, core set, pass digest and duration rejected')

# The task protocol: the real main.c and kernel.c run on host threads with a stand-in for the
# FreeRTOS calls. Without early wake-ups and with them, every digest equals the fill pattern.
# The earlier protocol, which treated any notification as completion, fails with early wake-ups.
import re
shim = here / 'shim'
def build(source, name):
    out = a.build / name
    subprocess.run([a.cc, '-std=gnu11', '-O2', '-pthread', '-Wall', '-Wextra', '-Werror', '-I' + str(shim),
                    '-I' + str(here), '-I' + str(here.parents[1] / 'include'), str(source),
                    str(shim / 'shim.c'), str(here / 'kernel.c'), '-o', str(out)], check=True)
    return out
def run(exe, spurious):
    env = {'SHIM_SPURIOUS': '1'} if spurious else {}
    done = subprocess.run([str(exe)], capture_output=True, env=env, timeout=120)
    return done.returncode, done.stdout
current = build(here / 'main.c', 'bandwidth-protocol')
for spurious in (False, True):
    code, out = run(current, spurious)
    assert code == 0, (spurious, code)
    host.decode(out)
earlier = subprocess.check_output(['git', '-C', str(here), 'show', 'd4cd997d:apps/dram-bandwidth/main.c'], text=True)
earlier = earlier.replace('#include "dram_bandwidth-app.h"', '#include "sunstone_app.h"\nvoid dram_bandwidth_init(void);\nvoid dram_bandwidth_main(void);', 1)
# The earlier source ran in a session: its placement check and its entry argument go, and ss_live is ss_stop_requested.
earlier = earlier.replace('    const struct ss_grant *g = ss_grant();\n    if (!g || g->main_core != 6 || g->worker_cores != 0xbf) ss_fail(0xb701);\n', '', 1)
earlier = earlier.replace('void dram_bandwidth_main(const struct ss_grant *g)', 'void dram_bandwidth_main(void)', 1)
earlier = earlier.replace('ss_live() < 0', 'ss_stop_requested()')
earlier = earlier.replace('#include "result.h"', '#include "result.h"\n#include "portable.h"', 1)
earlier = re.sub(r'static uint64_t counter\(void\)\n\{.*?\n\}\n', '#define counter bw_counter\n', earlier, count=1, flags=re.S)
earlier = earlier.replace('__asm__ volatile("yield")', 'bw_relax()').replace('__asm__ volatile("dsb ish" ::: "memory");', 'bw_publish();')
# The earlier source took its buffer from a manifest region; the machinery under test is the task protocol, so it takes it as the current one does.
earlier = earlier.replace('    buffer = g->regions[DRAM_BANDWIDTH_REGION_BUFFER].base;\n    if (g->regions[DRAM_BANDWIDTH_REGION_BUFFER].bytes < BW_BUFFER_BYTES) ss_fail(0xb703);\n',
                          '    void *taken;\n    if (ss_memory_acquire(BW_BUFFER_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &taken) != SS_MEMORY_OK) ss_fail(0xb703);\n    buffer = taken;\n')
earlier = earlier.replace('__asm__ volatile("mrs %0,cntfrq_el0" : "=r"(result.counter_hz));', 'result.counter_hz = bw_counter_hz();')
(a.build / 'main-earlier.c').write_text(earlier)
legacy = build(a.build / 'main-earlier.c', 'bandwidth-protocol-earlier')
code, out = run(legacy, False)
assert code == 0
host.decode(out)
rejected = False
try:
    code, out = run(legacy, True)
    if code == 0:
        host.decode(out)
except ValueError:
    rejected = True
rejected = rejected or code != 0
assert rejected, 'the earlier protocol survived early wake-ups'
print('task protocol passes with and without early wake-ups; the earlier protocol fails with them')
