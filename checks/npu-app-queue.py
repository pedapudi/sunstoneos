#!/usr/bin/env python3
"""Check the EL0 NPU ring protocol and buffer ownership with modeled hardware."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['runtime/npu_app_queue.c', 'include/sunstone_npu_queue.h',
                'include/sunstone_npu_queue_service.h', 'checks/npu-app-queue.c',
                'drivers/npu/npu_queue.c', 'include/npu_queue.h', 'include/a733_npu_controller.h']

# The joined-sequence cases of checks/npu-app-queue.c (mode 10) and, for each, a change to the ring that it must catch:
#   joined        the parts' tensor groups are not joined at registration, so a part's output looks free while the joined job
#                 runs and the first submit cleans only one part's tensors;
#   single        registration writes the new handle over the last part's record;
#   backpressure  the ring takes one job more than its depth;
#   timeout       a failed completion is not retained, so the waiter is told the job completed;
#   cancel        a registration pending when the ring is cancelled keeps answering pending;
#   close         close asks the owner to close while a registration is still pending.
SEQUENCE_CASES = [
    ('joined', """        if(from==to)continue;
        for(unsigned w=0;w<q->member_words;++w){q->group[to].members[w]|=q->group[from].members[w];q->group[from].members[w]=0;}
        for(unsigned j=0;j<q->handles;++j)if(q->handle[j].group==from)q->handle[j].group=to;
""", """        if(from==to)continue;
"""),
    ('single', 'q->handle[h]=(struct ss_npu_queue_handle){.group=to};', 'q->handle[h-1]=(struct ss_npu_queue_handle){.group=to};'),
    ('backpressure', 'tail-atomic_load_explicit(&q->released,memory_order_acquire)>=q->depth',
     'tail-atomic_load_explicit(&q->released,memory_order_acquire)>q->depth'),
    ('timeout', 'if(!q->consuming||SS_STACK_CALL(npu_queue_backend.finish, q->backend.finish)(q->context,q->consuming)!=1)goto fail;',
     'if(!q->consuming)goto fail;(void)SS_STACK_CALL(npu_queue_backend.finish, q->backend.finish)(q->context,q->consuming);'),
    ('cancel', """    if(!ready(q)||!out)return -1;
    const unsigned r=""", """    if(!producer(q)||!out)return -1;
    const unsigned r="""),
    ('close', """if(s==CLOSED)return 1;if(s==CLOSE_REQUEST)return 0;if(s!=READY)return -1;
    if(atomic_load_explicit(&q->registration,memory_order_acquire)==1)return 0;
""", """if(s==CLOSED)return 1;if(s==CLOSE_REQUEST)return 0;if(s!=READY)return -1;
"""),
]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cc', type=Path, default=Path('/usr/bin/clang-21'))
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    temporary = a.output / 'tmp'
    temporary.mkdir()
    env = dict(os.environ, TMPDIR=str(temporary.resolve()))
    exe = a.output.resolve() / 'npu-app-queue'
    commands = []
    def run(label, command):
        command = list(map(str, command))
        r = subprocess.run(command, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, timeout=60)
        (a.output / (label + '.log')).write_text(r.stdout)
        commands.append(dict(label=label, command=command, returncode=r.returncode))
        (a.output / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
        r.check_returncode()
    flags = [a.cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-Iinclude']
    run('build', [*flags, 'checks/npu-app-queue.c', '-o', exe])
    # The ring depth is the declaration's, carved at run time: a ring of 64 accepts 64 and refuses 65, one of 2000 accepts 2000
    # and refuses 2001, from the same build.
    run('depth-64', [exe, '8'])
    run('links-at-open', [exe, '9'])
    env['NPU_QUEUE_DEPTH'] = '2000'
    run('depth-2000', [exe, '8'])
    del env['NPU_QUEUE_DEPTH']
    for label, args in [('normal', []), ('start-failure', ['1']), ('completion-failure', ['2']), ('linked', ['3']),
                        ('undeclared-alias', ['4']), ('bad-edge-index', ['5']),
                        ('duplicate-edge', ['6']), ('partial-alias', ['7'])]:
        run(label, [exe, *args])
    # Joined sequences (mode 10), each case with the mutation of the ring that it must catch: a build of the check against a
    # copy of runtime/npu_app_queue.c with one change has to fail that case.
    source = (ROOT / 'runtime/npu_app_queue.c').read_text()
    for case, old, new in SEQUENCE_CASES:
        run('sequence-' + case, [exe, '10', case])
        assert source.count(old) == 1, ('mutation anchor', case)
        mutant_source = a.output.resolve() / ('mutant-%s.c' % case)
        mutant_source.write_text(source.replace(old, new))
        mutant = a.output.resolve() / ('mutant-%s' % case)
        run('mutant-%s-build' % case, [*flags, '-DNPU_APP_QUEUE_SOURCE="%s"' % mutant_source, 'checks/npu-app-queue.c', '-o', mutant])
        r = subprocess.run([str(mutant), '10', case], cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, timeout=60)
        (a.output / ('mutant-%s.log' % case)).write_text(r.stdout)
        assert r.returncode != 0, ('the %s case passes with its mutation' % case, r.stdout[-400:])
        print('PASS mutation caught:', case)
    digest = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
    record = dict(passed=True, physical_access=False, cases=10 + len(SEQUENCE_CASES), mutations=len(SEQUENCE_CASES),
                  hardware='modeled; no physical qualification',
                  inputs={p: digest(ROOT / p) for p in CHECK_INPUTS},
                  executable_sha256=digest(exe), compiler_sha256=digest(a.cc.resolve()))
    (a.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print('PASS EL0 NPU ring ownership, refill, dependencies, joined sequences and retained faults')
if __name__ == '__main__':
    main()
