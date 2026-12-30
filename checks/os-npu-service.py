#!/usr/bin/env python3
"""The OS NPU runtime and service with a declaration of 400 graphs, some of 22 tensors, and the queue's open path, on the host.

Builds checks/os-npu-service.c with a catalogue of 400 entries that cycle through five graphs (add, chain A, relu, matrix
multiply and a graph of 12 inputs and 10 outputs made from add by tools/nbg_fixture.py) and runs
  case 30: one slot for each graph (400 slots): the runtime prepares, every slot's regions are in the NPU page tables, the page
           after every region is not, and the tables of the declaration lie inside the reservation;
  case 33: the same with the queue's tables: the open path of apps/os/npu-queue.c loads all 400 graphs, links nothing, builds
           400 handles and claims the direct queue; then a SUBMIT of a command beyond the declared 400, and of another
           slot's command by a client that was not given it, are refused by the service. Run again with the queue image's
           declaration and no linked graph: the owner registers graph-relu 31 times into 31 slots before the open. Run once
           more with six such slots and one declared sequence: the application joins two of them through the ring.
The limits that remain are memory and the NPU's 4 GiB of device addresses; the pool is sized from the declaration.
"""
import argparse, json, os, re, shutil, subprocess, sys
from pathlib import Path

import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}', '--graphs', '{fixture:npu-graphs}']]
CACHE = Path.home() / '.cache/sunstoneos'
CHECK_INPUTS = ('tools/npu-fixtures.json', 'checks/os-npu-unopened-traps.c', 'apps/os/npu.c', 'apps/os/npu-declaration.c', 'apps/os/npu-graph-index.c', 'apps/os/quiesce.c', 'apps/os/quiesce.h', 'apps/os/npu-queue.c', 'tools/npu-test-models.py', 'drivers/npu/a733_npu_runtime.c',
                'drivers/npu/npu_service.c', 'drivers/npu/nbg_assembly.c', 'runtime/npu_app_queue.c', 'drivers/npu/npu_runtime_sequence.c',
                'checks/os-npu-service.c', 'checks/os-npu-service.py', 'tools/nbg_fixture.py', 'include/npu_runtime.h',
                'apps/npu-graphs/queue-aliases.py', 'apps/npu-graphs/npu-joined.json', 'tools/npu_graph_layout.py')
sys.path.insert(0, str(ROOT / "tools"))
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--graphs', type=Path, default=CACHE / 'build/npu-graph-variants')
parser.add_argument('--count', type=int, default=400)
parser.add_argument('--artifacts', type=Path, help="run an image's own catalogue instead of the synthetic one (with --models; SUNSTONE_NPU_MODEL_DB names its database)")
parser.add_argument('--models', type=Path)
args = parser.parse_args()
out = args.output.resolve(); out.mkdir(parents=True, exist_ok=False)
import nbg_fixture
artifacts = json.loads((args.graphs / 'artifacts.json').read_text())
database = json.loads((ROOT / 'tools/npu-fixtures.json').read_text())
by_name = {m['name']: m for m in database['models']}
# The wide graph: the add graph with 12 inputs and 10 outputs; each tensor of the catalogue entry is the add graph's own.
add = artifacts['graph-add']
wide_file = out / 'wide.nb'
wide_file.write_bytes(nbg_fixture.widen(Path(add['model']).read_bytes(), 12, 10))
import hashlib
base = by_name['graph-add']
wide = json.loads(json.dumps(base))
wide['name'] = 'graph-wide'
wide['model'] = {'bytes': wide_file.stat().st_size, 'sha256': hashlib.sha256(wide_file.read_bytes()).hexdigest()}
wide['inputs'] = [dict(base['inputs'][-1]) for _ in range(12)]
wide['outputs'] = [dict(base['outputs'][-1]) for _ in range(10)]
for k, t in enumerate(wide['inputs'] + wide['outputs']):
    t['name'] = 'extra%d' % k
files = {}
for kind, count in (('in', 12), ('ref', 10)):
    for k in range(count):
        src = Path((add['inputs'][-1] if kind == 'in' else add['references'][-1]))
        f = out / ('wide-%s%d.bin' % (kind, k)); shutil.copy(src, f); files[(kind, k)] = str(f)
wide_artifact = {'model': str(wide_file), 'inputs': [files[('in', k)] for k in range(12)],
                 'references': [files[('ref', k)] for k in range(10)]}
sources = [('graph-add', by_name['graph-add'], artifacts['graph-add']), ('graph-chainA', by_name['graph-chainA'], artifacts['graph-chainA']),
           ('graph-relu', by_name['graph-relu'], artifacts['graph-relu']), ('graph-mm', by_name['graph-mm'], artifacts['graph-mm']),
           ('graph-wide', wide, wide_artifact)]
db = {'compiler_lock': database['compiler_lock'], 'models': []}
art, names = {}, []
for i in range(args.count):
    name, entry, files_of = sources[i % len(sources)]
    unique = 'n%03d-%s' % (i, name)
    e = json.loads(json.dumps(entry)); e['name'] = unique
    db['models'].append(e); art[unique] = files_of; names.append(unique)
(out / 'models-db.json').write_text(json.dumps(db))
(out / 'artifacts.json').write_text(json.dumps(art))
(out / 'list.json').write_text(json.dumps({'npu_models': names}))
EXPECT_WIDE = '1'
if args.artifacts:
    shutil.copy(args.artifacts, out / 'artifacts.json'); shutil.copy(args.models, out / 'list.json'); EXPECT_WIDE = ''
generated = out / 'generated'; generated.mkdir()
env = {**os.environ} if args.artifacts else {**os.environ, 'SUNSTONE_NPU_MODEL_DB': str(out / 'models-db.json')}
subprocess.run([sys.executable, str(ROOT / 'tools/npu-test-models.py'), '--artifacts', str(out / 'artifacts.json'),
                '--models', str(out / 'list.json'), '--model', '0', '--all', '--output', str(generated / 'npu-models.c')],
               check=True, env=env)
includes = [ROOT / 'apps/os', ROOT / 'checks', generated, ROOT / 'apps/os/config', ROOT / 'platform/a733-smp-cached',
            ROOT / 'drivers/usb', ROOT / 'network/include', ROOT / 'platform/qemu-smp']
UNITS = ('checks/os-npu-service.c', 'kernel/umem/umem.c', 'apps/os/npu-graph-index.c', 'drivers/npu/npu_declaration.c', 'drivers/npu/a733_npu_runtime.c', 'drivers/npu/a733_npu_runtime_interim.c',
         'drivers/npu/npu_pool.c', 'drivers/npu/npu_service.c', 'drivers/npu/a733_npu_controller.c', 'drivers/npu/a733_npu_memory.c',
         'drivers/npu/a733_npu_mmu.c', 'drivers/npu/nbg_model.c', 'drivers/npu/nbg_assembly.c', 'drivers/npu/nbg_checksum.c',
         'drivers/npu/nbg_relocation.c', 'drivers/storage/storage_digest.c',
         # The EL0 ring is in every image; a declaration of more than one job in flight selects it (case 33).
         'kernel/appmem/app_region.c', 'apps/os/npu-queue.c', 'runtime/npu_app_queue.c', 'drivers/npu/npu_queue.c',
         # The joined sequences an application registers on the ring (ss_npu_queue_register_sequence).
         'drivers/npu/npu_runtime_sequence.c', 'drivers/npu/a733_npu_sequence.c',
         'runtime/deadline.c')
DEFINES = ['SUNSTONE_A733_OS=1',
           'SUNSTONE_BOARD_APPLICATION=1', 'OS_NPU_CORE=0u']
exe = host_rtos.build(out / 'exe', [*UNITS, generated / 'npu-models.c'], 'os-npu-service', defines=DEFINES, includes=includes,
                      flags=['-Wno-error', '-w', '-ffunction-sections', '-fdata-sections'], link=['-Wl,--gc-sections'])
done = subprocess.run([str(exe), '30', str(out)], capture_output=True, text=True, env={**environment(), **({'EXPECT_WIDE': '1'} if EXPECT_WIDE else {})}, timeout=1800)
(out / 'case30.log').write_text(done.stdout + done.stderr)
assert done.returncode == 0, ('case 30', done.stdout[-600:], done.stderr[-1500:])
print(done.stdout.strip().splitlines()[-1])
done = subprocess.run([str(exe), '34', str(out)], capture_output=True, text=True, env={**environment(), 'CLOSE_AT_ONCE': '1'}, timeout=1800)
(out / 'close-at-once.log').write_text(done.stdout + done.stderr)
assert done.returncode == 0 and 'PASS a close right after' in done.stdout, ('close at once', done.stdout[-600:], done.stderr[-1500:])
print(done.stdout.strip().splitlines()[-1])
# Case 34: twenty cycles of start, SUBMIT, CLOSE and local stop through one lifetime; then the mutations. A restart the thermal
# readings do not admit is refused and leaves the NPU stopped; an interrupt or a startup that does not restart fails the lifetime
# with its record.
for name, env in (('restart', {}), ('submit longer than two seconds', {'CYCLES': '1', 'SUBMIT_US': '3000000', 'JOB_US': '2500000'}),
                  ('thermal STOP drains a long job', {'CYCLES': '1', 'STOP_DURING_JOB': '1',
                                                      'SUBMIT_US': '9000000', 'JOB_US': '8000000'}),
                  ('thermal STOP without ACK retains buffers', {'CYCLES': '1', 'STOP_DURING_JOB': '1',
                                                              'SUBMIT_US': '9000000', 'JOB_US': '8000000', 'NPU_NO_CANCEL': '1'}),
                  ('restart, thermal refusal', {'RESTART_COLD': '1', 'CYCLES': '4'}),
                  ('restart, a speed change posted too late', {'RESTART_RETUNE': '1', 'CYCLES': '4'}),
                  ('restart, interrupt refuses', {'RESTART_IRQ_REFUSE': '1', 'CYCLES': '3'}),
                  ('restart, startup retained', {'RESTART_STARTUP_RETAIN': '1', 'CYCLES': '3'})):
    done = subprocess.run([str(exe), '34'], capture_output=True, text=True, env={**environment(), **env}, timeout=600)
    (out / ('case34-%s.log' % name.replace(', ', '-').replace(' ', '-'))).write_text(done.stdout + done.stderr)
    assert done.returncode == 0, ('case 34 ' + name, done.stdout[-800:], done.stderr[-1500:])
    lines = done.stdout.strip().splitlines()
    assert lines[-1].startswith('PASS'), (name, lines[-2:])
    assert ('refused restart' in lines[-1]) == ('RESTART_IRQ_REFUSE' in env or 'RESTART_STARTUP_RETAIN' in env), (name, lines[-1])
    print('%s: %s' % (name, lines[-1]))
# Case 32 links the real os_npu_start. Every service call it makes after its first test is left unresolved, so that
# reaching one (a binding, a pool, a platform call) stops the program: an NPU the application has not opened makes none of them.
exe32 = host_rtos.build(out / 'exe32', [*(u for u in UNITS if u != 'apps/os/npu-graph-index.c'), 'checks/os-npu-unopened-traps.c', generated / 'npu-models.c'], 'os-npu-service-unopened', defines=[*DEFINES, 'UNOPENED_CASE=1'], includes=includes,
                        flags=['-Wno-error', '-w', '-ffunction-sections', '-fdata-sections'],
                        link=['-Wl,--gc-sections'])
done = subprocess.run([str(exe32), '32', str(out)], capture_output=True, text=True, env=environment(), timeout=600)
assert done.returncode == 0, ('case 32', done.stdout[-600:], done.stderr[-1500:])
print(done.stdout.strip().splitlines()[-1])
# Mutation: the same declaration with the metadata allocator handing out the pool's own memory. The trust-boundary check (every
# table the EL1 code trusts is outside the pool EL0 can write, outside the buffers the NPU maps and outside its page tables)
# must refuse it, or it checks nothing.
bad = subprocess.run([str(exe), '30', str(out)], capture_output=True, text=True,
                     env={**environment(), 'EXPECT_WIDE': '1', 'MUTATE_META_IN_POOL': '1'}, timeout=1800)
assert bad.returncode != 0 and 'lies in the pool EL0 can write' in bad.stderr, ('mutation not refused', bad.stdout[-300:], bad.stderr[-600:])
print('PASS mutation: metadata placed in the pool is refused by the trust-boundary check')

# Case 33: the queue's open path, with the MMIO of the modeled device checked strictly. The CPU instructions of the adapter
# (apps/os/npu-queue.c) are no-ops on the host, and the worker, the runtime and the service are the production code on the
# modeled device.
queue_units = [*UNITS, 'checks/host/strict_mmio.c', generated / 'npu-models.c']
queue_build = dict(defines=DEFINES, includes=[ROOT / 'checks/host/mmio', *includes],
                   flags=['-Wno-error', '-w', '-ffunction-sections', '-fdata-sections'], link=['-Wl,--gc-sections'])
qexe = host_rtos.build(out / 'qexe', queue_units, 'os-npu-service-queue', **queue_build)
if not args.artifacts and args.count >= 13:
    # Relink the same service with an immutable edge between ReLU slots 2 and 7.
    edge = generated / 'edges.c'
    edge.write_text('#include "sunstone_npu_queue.h"\n'
                    'static const struct ss_npu_queue_edge edge = {2, 0, 7, 0};\n'
                    'const struct ss_npu_queue_edges ss_npu_queue_edges = {&edge, 1};\n')
    fixed = host_rtos.build(out / 'qexe', [edge], 'os-npu-service-linked', **queue_build, deadline=True,
                            objects=[host_rtos.unit_object(out / 'qexe', unit) for unit in queue_units])
    done = subprocess.run([str(fixed), '33', str(out)], capture_output=True, text=True, env=environment(), timeout=3000)
    assert done.returncode == 0 and 'PASS only fixed links' in done.stdout, (done.stdout[-800:], done.stderr[-2500:])
done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, env={**environment(), **({'EXPECT_WIDE': '1'} if EXPECT_WIDE else {})}, timeout=3000)
(out / 'case33.log').write_text(done.stdout + done.stderr)
assert done.returncode == 0, ('case 33', done.stdout[-800:], done.stderr[-2500:])
print(done.stdout.strip().splitlines()[-1])

done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=3000,
                      env={**environment(), 'QUEUE_BOOT_FAULT': '1'})
assert done.returncode == 0 and 'PASS a bootstrap fault' in done.stdout, ('bootstrap fault', done.stdout[-800:], done.stderr[-2500:])
print(done.stdout.strip().splitlines()[-1])

# Case 33 with the queue image's declaration and no linked graph (every OS image since the one-image series): 31 slots and 31
# graphs of graph_bytes and tensor_bytes 262,144 (apps/npu-graphs/npu-queue.json); the owner registers graph-relu 31
# times, a 32nd registration is refused as full, and the open loads each registered graph into its slot.
if not args.artifacts:
    relu = next(i for i, n in enumerate(names) if n.endswith('-graph-relu'))
    done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=3000,
                          env={**environment(), 'REGISTER_LATER': '31', 'REGISTER_MODEL': str(relu), 'NPU_BOUNDS': '31,262144,262144'})
    (out / 'case33-registered.log').write_text(done.stdout + done.stderr)
    assert done.returncode == 0, ('case 33 with registered graphs', done.stdout[-800:], done.stderr[-2500:])
    line = done.stdout.strip().splitlines()[-1]
    assert line.startswith('queue: 31 handles, 31 registered'), line
    print('registered:', line)

# Join handles 1 and 2 through the public ring. Check one fetch, a linked pair across two fetches and a lost IRQ.
if not args.artifacts:
    done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=3000,
                          env={**environment(), 'REGISTER_LATER': '6', 'REGISTER_MODEL': str(relu), 'NPU_BOUNDS': '6,262144,262144,532480',
                               'NPU_SEQUENCES': '1'})
    (out / 'case33-sequence.log').write_text(done.stdout + done.stderr)
    assert done.returncode == 0, ('case 33 with a joined sequence', done.stdout[-800:], done.stderr[-2500:])
    assert 'PASS a joined sequence' in done.stdout, done.stdout[-800:]
    print('sequence:', done.stdout.strip().splitlines()[-1])

    for graph in ('graph-relu', 'graph-swish'):
        stage = out / graph
        subprocess.run([sys.executable, str(ROOT / 'apps/npu-graphs/queue-aliases.py'), '--graph', graph, '--long-join',
                        '--artifacts', str(args.graphs / 'artifacts.json'), '--output', str(stage)], check=True)
        first, second = (m['model'] for m in json.loads((stage / 'artifacts.json').read_text()).values())
        bounds = json.loads((stage / 'npu.json').read_text())
        cases = [('long', {}, 'PASS a joined sequence')]
        if graph == 'graph-relu':
            cases += [('stale', {'STALE_QUEUE': '1'}, 'PASS stale queue'),
                      ('stop-open', {'STALE_QUEUE': '1', 'STOP_OPEN': '1'}, 'PASS thermal stop cancels'),
                      ('refuse-next', {'REFUSE_NEXT': '1'}, 'PASS stop after refused dispatch'),
                      ('lost-irq', {'LOST_IRQ': '1'}, 'PASS timeout retains')]
        for case, extra, expected in cases:
            done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=60,
                                  env={**environment(), 'REGISTER_LATER': '2', 'LONG_FIRST': first, 'LONG_SECOND': second,
                                       'NPU_BOUNDS': '2,{graph_bytes},{tensor_bytes}'.format(**bounds),
                                       'NPU_SEQUENCES': '1', **extra})
            (stage / f'case33-{case}.log').write_text(done.stdout + done.stderr)
            assert done.returncode == 0 and expected in done.stdout, (case, done.stdout[-800:], done.stderr[-2500:])
            print(graph, case, done.stdout.strip().splitlines()[-1])

# Case 33 with a stop while the application's queue is open and has a job in the NPU: the queue gives the device back to the
# parked service worker, which then closes it.
if not args.artifacts:
    done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=3000,
                          env={**environment(), 'REGISTER_LATER': '6', 'REGISTER_MODEL': str(relu), 'NPU_BOUNDS': '6,262144,262144',
                               'QUEUE_STOP': '1'})
    (out / 'case33-stop.log').write_text(done.stdout + done.stderr)
    assert done.returncode == 0 and 'PASS a stop ends the job' in done.stdout, ('case 33 with a stop', done.stdout[-800:], done.stderr[-2500:])
    print(done.stdout.strip().splitlines()[-1])

# Case 33 with copies: the first ten graphs, then a second registration of each (npu_runtime_model.shares, a copy entry of
# the graph index). Each copy must read its original's coefficients in the original's slot, map none of its own, and copy
# none when it loads; a copy of itself, of a missing, later or copied entry, or of another graph is refused.
if not args.artifacts:
    done = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=3000,
                          env={**environment(), 'SHARE_COPIES': '10'})
    (out / 'case33-shared.log').write_text(done.stdout + done.stderr)
    assert done.returncode == 0, ('case 33 with copies', done.stdout[-800:], done.stderr[-2500:])
    line = done.stdout.strip().splitlines()[-1]
    assert line.startswith('shared: 10 copies') and not line.startswith('shared: 10 copies, 0 '), line
    print('PASS', line)

# Mutation: the kernel's table does not map the pool. The queue's open must be refused, and the refusal must carry its own
# failure detail (0x70c, the read region of slot 0), so a record never says only "retained".
bad = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True,
                     env={**environment(), 'MUTATE_POOL_UNMAPPED': '1', **({'EXPECT_WIDE': '1'} if EXPECT_WIDE else {})}, timeout=3000)
assert bad.returncode == 0 and 'PASS the open is refused' in bad.stdout, ('mutation not refused', bad.stdout[-400:], bad.stderr[-800:])
print('PASS mutation: an unmapped pool fails the queue open with its own reason')
# Mutation: the queue's open asks for more joined sequences than the NPU's open declared (one, as in the sequence run above). The open must be
# refused with its own failure detail (0x70f).
if not args.artifacts:
    bad = subprocess.run([str(qexe), '33', str(out)], capture_output=True, text=True, timeout=3000,
                         env={**environment(), 'REGISTER_LATER': '6', 'REGISTER_MODEL': str(relu), 'NPU_BOUNDS': '6,262144,262144',
                              'NPU_SEQUENCES': '1', 'MUTATE_SEQUENCES': '1'})
    assert bad.returncode == 0 and 'PASS an open asking for more sequences' in bad.stdout, (
        'sequence mutation not refused', bad.stdout[-400:], bad.stderr[-800:])
    print('PASS mutation: an open with more sequences than declared is refused with its own reason')
