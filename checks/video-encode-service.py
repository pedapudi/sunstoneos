#!/usr/bin/env python3
"""The OS video encoder service (apps/os/video_encode.c) as shipped behaviour: open and close, the refusals, the order of a stream and the return of a fault.

checks/os-venc-service.c links the service's own owner task, its encode binding and both executors on the host runtime, against a model of
the encoder's registers and interrupt (its header lists the cases). This check builds it, runs every case, and then runs the cases against
mutants of the service, each of which breaks one rule and must make some case fail:

- the codec of the first picture is not latched, so a picture of the other codec is accepted;
- a picture of another size than the stream's first is accepted;
- the fault does not fail the pictures queued behind the one that hung;
- the application's close of a FAULT service does not run the binding's close;
- the access unit is copied without the parameter sets of an IDR picture;
- the completion is not acknowledged before the next picture (the interrupt check of the next start then refuses it).

A mutant's verdict follows from this check's own files, the fixture and the service text, so it is recorded under their content
(checks/result_cache.py control) and runs again only when one of them changes; --all-mutants runs every one. A mutant
recompiles only checks/os-venc-service.c, which includes the service, and links the other units' objects from the first build."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
import host_rtos
from harness import CACHE, environment
import result_cache

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/video_encode.c', 'apps/os/video-unit.c', 'apps/os/video-unit.h', 'apps/os/large-dma.h', 'apps/os/device-owner.c', 'apps/os/device-owner.h', 'checks/os-venc-service.c', 'drivers/video/a733_video_encode_platform.c',
                'drivers/video/a733_video_h264_encode.c', 'drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_unit.c',
                'checks/result_cache.py']
CASES = ['open-close', 'close-queued', 'close-active', 'close-retained', 'close-mask-busy', 'close-mask-enabled', 'open-deadline', 'quiesce-open', 'h264-stream',
         'h264-capacity', 'h264-memory', 'jpeg-stream', 'jpeg-alias', 'queue', 'queue-memory', 'deadline', 'hang', 'hang-retained', 'quiesce',
         'quiesce-active', 'quiesce-fault', 'jpeg-padding', 'h264-padding', 'late-owner', 'submit-fault']
UNITS = ['checks/os-venc-service.c', 'apps/os/video-unit.c', 'drivers/video/a733_video_encode_platform.c', 'drivers/video/a733_video_unit.c',
         'drivers/video/a733_video_h264_encode.c', 'drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c',
         'drivers/storage/storage_digest.c', 'runtime/deadline.c']
DEFINES = ['SUNSTONE_A733_OS=1', 'SUNSTONE_BOARD_APPLICATION=1']
MUTANTS = [
    ('the codec is not latched', 'if(job->codec>SS_VIDEO_CODEC_H264||(ve.requested_codec&&ve.requested_codec!=job->codec+1u))', 'if(job->codec>SS_VIDEO_CODEC_H264)'),
    ('another size is accepted', 'j->width!=h->width||j->height!=h->height||j->stride!=h->stride||fmt-1u!=h->format', '0'),
    ('a fault leaves the queue standing', '    for(uint64_t k=atomic_load(&ve.finished);k<atomic_load(&ve.submitted);++k)frame_done(k,-1);', '    (void)0;'),
    ('the parameter sets are left out of an IDR picture', 'const uint32_t hl=ordinal?0u:ve.h264.hlen;', 'const uint32_t hl=0u;'),
    ('the completion is not acknowledged',
     'if(o->write(&ve.h264.plat,VE_TOKEN,0xb1c,r->status&15u,ve.limit)!=1||',
     'if(0||'),
]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--case', choices=CASES, action='append', help='Run selected cases without mutants')
parser.add_argument('--all-mutants', action='store_true', help='run every mutant, recorded verdicts included')
args = parser.parse_args()
verdicts = None if args.all_mutants else CACHE / 'gate-results/video-encode-service'
out = args.output
out.mkdir(parents=True, exist_ok=False)
# The device owner's own code that the service runs on (apps/os/device-owner.c): the call queue and its stop, the waits, the clock
# lease, the GIC steps and the domain's rail and PCK leases, cut out of the source as checks/device-owner.py does, so that the check
# cannot drift from it.
owner = (ROOT / 'apps/os/device-owner.c').read_text()
cuts = (('struct os_owner_call {', 'uint32_t os_owner_rd(uintptr_t a)'), ('static uint64_t lease_now(void)', '/* The register lock is held'),
        ('int os_owner_clock(uint64_t', 'int os_owner_clock_release('), ('int os_owner_gic_enable(', '/* Power domains (device-owner.h)'),
        ('void os_owner_domain_wake(', 'int os_owner_domain_on('))
(out / 'owner.inc').write_text(''.join(owner[owner.index(a):owner.index(b)] for a, b in cuts))
includes = [out, ROOT / 'apps/os', ROOT / 'checks', ROOT / 'apps/os/config', ROOT / 'platform/a733-smp-cached',
            ROOT / 'drivers/usb', ROOT / 'network/include', ROOT / 'platform/qemu-smp']


FLAGS = ['-Wno-error', '-w', '-ffunction-sections', '-fdata-sections']


def build(name, service=None):
    root = out / name
    units, objects = list(UNITS), ()
    if service:
        # Only the fixture includes the service (VENC_SERVICE_SOURCE); the other units are the first build's objects.
        units, objects = UNITS[:1], [host_rtos.unit_object(out / 'exe', unit) for unit in UNITS[1:]]
        shutil.copytree(ROOT / 'apps/os', root / 'apps/os', dirs_exist_ok=True)
        (root / 'apps/os/video_encode.c').write_text(service)
        inc = [root / 'apps/os', *includes]
    else:
        inc = includes
    defines = DEFINES + ([f'VENC_SERVICE_SOURCE="{root}/apps/os/video_encode.c"'] if service else [])
    return host_rtos.build(root, units, 'os-venc', defines=defines, includes=inc, flags=FLAGS, objects=objects, deadline=True,
                           link=['-Wl,--gc-sections', '-Wl,--allow-multiple-definition'])


def run(exe, case):
    try:
        return subprocess.run([str(exe), case], capture_output=True, text=True, env=environment(), timeout=120)
    except subprocess.TimeoutExpired as e:
        return subprocess.CompletedProcess(e.cmd, 124, '', 'the case did not finish in 120 s')


exe = build('exe')
failures = []
for case in args.case or CASES:
    done = run(exe, case)
    if done.returncode != 0 or f'PASS {case}' not in done.stdout:
        failures.append((case, done.stdout[-500:], done.stderr[-1500:]))
assert not failures, failures
if args.case:
    print(f'PASS video encoder service: {len(args.case)} selected cases')
    sys.exit(0)
refused = []
text = (ROOT / 'apps/os/video_encode.c').read_text()
checker = result_cache.checker(Path(__file__), ROOT / 'checks/os-venc-service.c', ROOT / 'checks/host_rtos.py', ROOT / 'checks/harness.py',
                               *sorted(p for p in (ROOT / 'checks/host').rglob('*') if p.is_file()),
                               extra=(result_cache.compiler(host_rtos.CLANG, [*host_rtos.FLAGS, *FLAGS]),))
for i, (name, old, new) in enumerate(MUTANTS):
    assert text.count(old) == 1, (name, old[:60])
    mutated = text.replace(old, new)

    def control():
        mutant = build(f'm{i}', mutated)
        for case in CASES:
            done = run(mutant, case)
            if done.returncode != 0 or f'PASS {case}' not in done.stdout:
                return dict(mutant=name, refused_by=case)
        raise AssertionError(('mutant survived', name))

    verdict, reused = result_cache.control(verdicts, result_cache.key(checker, name, old, new, mutated), control)
    refused.append(dict(verdict, recorded=reused))
print(f'PASS video encoder service: {len(CASES)} cases on the real owner task and binding, {len(refused)} mutants refused ({sum(r["recorded"] for r in refused)} by their recorded verdicts)')
