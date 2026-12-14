#!/usr/bin/env python3
"""Check the stop registrations of every OS owner and execute the production registry.

Every owner with a quiesce descriptor in apps/os is in every image, and each optional service registers when it is opened,
so a boot's registry holds the owners of the core services and the board (thermal and the CPU clock, the PMIC, the card
and the storage service) and any of the others. The runtime cases run that base set alone, the base set with each other
owner, and every owner at once, through the classes a reboot's stop steps (apps/os/cpu-return.c os_stop_supervise).
Owner delays model publication and scheduler interleaving, not device hardware. An application failure does not step the
registry: it records itself and fails the board (apps/os/application.c ss_fail), which the source check verifies.
The source check verifies registration and direct registered callback bodies; it
is not a C call-graph proof. Device checks cover their owner tasks and adapters.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ('apps/os', 'apps/os/main.c', 'include/sunstone_app.h', 'include/sunstone_host.h')
# The owners every boot registers before the scheduler: the core services' (thermal and the CPU clock, apps/os/thermal.c;
# the card, apps/os/large.c os_large_start; the storage service, apps/os/storage.c) and the stop's PMIC step
# (apps/os/cpu-return.c os_cpu_return_start). The optional services register at their first open (apps/os/os-services.h).
BASE = ('CPU_CLOCK', 'PMIC_OWNER', 'STORAGE', 'STORAGE_SERVICE', 'THERMAL_OWNER')
# An application failure: the first-failure record and the board's failure (board_fail_at), never an owner's stop.
FAILURES = ('ss_fail', 'ss_fail_value')
OWNER_STOP = r'\b(?:os_npu_thermal|os_npu_close|os_quiesce_\w+|os_stop_request|xTaskResume\w*|vTaskResume\w*)\s*\('
STOP_MUTATION = '\n os_npu_thermal(0,1,0,0,OS_NPU_STOP_UNKNOWN);\n'
FORBIDDEN = r'\b(?:platform_exit|board_fail(?:_at)?|fail_close|a733_smp_exit_privileged)\s*\('


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def uncomment(text):
    return re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)


def function_span(text, name):
    match = re.search(r'\b' + re.escape(name) + r'\s*\([^;{}]*\)\s*\{', text)
    if not match:
        raise AssertionError('missing function ' + name)
    start = text.index('{', match.start())
    depth, end = 1, start + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return start, end


def function(text, name):
    a, b = function_span(uncomment(text), name)
    return uncomment(text)[a:b]


def expected_order(owner):
    """The order class of apps/os/quiesce.h: the application's own finish first, then the queues that drain into devices."""
    if owner == 'APPLICATION':
        return 'WORK'
    if owner in ('NPU', 'GPU', 'STORAGE_SERVICE'):
        return 'QUEUES'
    return {'CPU_CLOCK': 'CLOCK', 'THERMAL_OWNER': 'THERMAL', 'PMIC_OWNER': 'PMIC'}.get(owner, 'DEVICES')


def inventory(sources):
    found = {}
    for path, raw in sources.items():
        text = uncomment(raw)
        for match in re.finditer(r'\bstruct\s+os_quiesce\s+(\w+)\s*=\s*\{([^;]*?)\};', text, re.S):
            fields = dict(re.findall(r'\.(owner|order|step)\s*=\s*(\w+)', match.group(2)))
            if len(fields) != 3:
                continue
            owner = fields['owner'].removeprefix('OS_QUIESCE_')
            found.setdefault(owner, []).append({'path': path, 'symbol': match.group(1),
                                                'callback': fields['step'],
                                                'order': fields['order'].removeprefix('OS_QUIESCE_')})
    return found


def source_problems(sources, required):
    errors, descriptors = [], inventory(sources)
    for owner in required:
        if owner not in descriptors:
            errors.append(owner + ': no quiesce descriptor')
            continue
        for d in descriptors[owner]:
            text = uncomment(sources[d['path']])
            if not re.search(r'\bos_quiesce_register\s*\(\s*&\s*' + re.escape(d['symbol']) + r'\s*\)', text):
                errors.append(owner + ': registration missing in ' + d['path'])
            if d['order'] != expected_order(owner):
                errors.append(owner + ': wrong order class ' + d['order'])
            body = function(text, d['callback'])
            if re.search(FORBIDDEN, body):
                errors.append(owner + ': stop in quiesce callback')
            # The NPU's step never closes the application's queue itself: closing it under an outstanding completion
            # would turn that completion into retention. Only for an application the stop has parked, which can close
            # nothing, may it ask the NPU's own terminal stop (os_npu_thermal), in which the worker drains or cancels
            # the job in hardware before the client, the queue's sole owner, closes the queue.
            if owner == 'NPU' and re.search(r'\bos_npu_(?:close|queue_sdk_fail)\s*\(', body):
                errors.append('NPU: supervisor callback closes the application queue')
            if owner == 'NPU' and re.search(r'\bos_npu_thermal\s*\(', body) and \
                    not re.search(r'\bif\s*\((?:\s*os_application_stopped\s*&&)?\s*os_application_stopped\s*\(\s*\)[^;]*\bos_npu_thermal\s*\(', body):
                errors.append('NPU: terminal stop for an application that is not parked')
    # An application failure records itself and fails the board; WDT0 ends it. It neither stops an owner nor starts a stop.
    application = sources['apps/os/application.c']
    for name in FAILURES:
        failure = function(application, name)
        if not re.search(r'\bboard_fail_at\s*\(', failure) or re.search(OWNER_STOP, failure):
            errors.append(name + ': the failure stops an owner itself')
    # The stop steps the owners through the registry alone; the NPU queue closes through the application's own close.
    supervisor = function(sources['apps/os/cpu-return.c'], 'os_stop_supervise')
    if re.search(r'\bos_npu_(?:thermal|close)\s*\(', supervisor):
        errors.append('supervisor closes the application NPU queue')
    clock = function(sources['apps/os/cpu.c'], 'os_cpu_clock_step')
    done = re.search(r'if\s*\(atomic_load_explicit\(&return_done,[^)]*\)\)\s*return\s+1\s*;', clock)
    if not done or done.start() > clock.index('a733_cpu_clock_burst'):
        errors.append('clock owner runs after lowering completed')
    return errors


def source_mutants(sources, required):
    count = 0
    for owner, items in inventory(sources).items():
        if owner not in required:
            continue
        for d in items:
            path, text = d['path'], sources[d['path']]
            pattern = r'\bos_quiesce_register\s*\(\s*&\s*' + re.escape(d['symbol']) + r'\s*\)'
            removed, n = re.subn(pattern, '1', text)
            assert n, owner
            errors = source_problems({**sources, path: removed}, required)
            assert any(e.startswith(owner + ': registration missing') for e in errors), (owner, errors)
            a, _ = function_span(text, d['callback'])
            stopped = text[:a+1] + '\n platform_exit(6);\n' + text[a+1:]
            errors = source_problems({**sources, path: stopped}, required)
            assert owner + ': stop in quiesce callback' in errors, (owner, errors)
            count += 2
    for path, name, error in [*(('apps/os/application.c', n, n + ': the failure stops an owner itself') for n in FAILURES),
                              ('apps/os/cpu-return.c', 'os_stop_supervise', 'supervisor closes the application NPU queue')]:
        a, _ = function_span(sources[path], name)
        mutated = sources[path][:a+1] + STOP_MUTATION + sources[path][a+1:]
        assert error in source_problems({**sources, path: mutated}, required), (path, name)
        count += 1
    npu = sources['apps/os/npu.c']
    for mutation, error in ((('os_application_stopped&&os_application_stopped()&&', ''), 'NPU: terminal stop for an application that is not parked'),
                            (('clock_now(&now))os_npu_thermal(0,1,0,now,OS_NPU_STOP_QUEUES);', 'clock_now(&now))os_npu_close();'), 'NPU: supervisor callback closes the application queue')):
        assert npu.count(mutation[0]) == 1, mutation
        assert error in source_problems({**sources, 'apps/os/npu.c': npu.replace(*mutation)}, required), error
        count += 1
    clock = sources['apps/os/cpu.c']
    mutated, n = re.subn(r'if\s*\(atomic_load_explicit\(&return_done,[^)]*\)\)\s*return\s+1\s*;', '', clock)
    assert n == 1
    assert 'clock owner runs after lowering completed' in source_problems({**sources, 'apps/os/cpu.c': mutated}, required)
    return count + 1


def build(root, out, actors, name, registry=None, publication_probe=False):
    directory = out / name
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'actors.inc').write_text(''.join('ACTOR(%s, %s)\n' % (owner, expected_order(owner)) for owner in actors))
    (directory / 'quiesce.h').write_text((root / 'apps/os/quiesce.h').read_text())
    registry = registry if registry is not None else (root / 'apps/os/quiesce.c').read_text()
    if publication_probe:
        store = 'atomic_store_explicit(&p->requested,1,memory_order_release);'
        assert registry.count(store) == 2, 'review request-publication interleaving points'
        registry = registry.replace('#include "quiesce.h"', '#include "quiesce.h"\nextern void os_quiesce_publication_probe(struct os_quiesce *);')
        registry = registry.replace(store, '{' + store + 'os_quiesce_publication_probe(p);}')
    (directory / 'quiesce.c').write_text(registry)
    # The stop's shared bound of a class whose owners declare none (os_stop_supervise, os_quiesce_class_bound).
    limit = re.search(r'#define OS_FAILURE_RETURN_US UINT64_C\((\d+)\)', (root / 'apps/os/cpu-return.h').read_text())
    assert limit and int(limit.group(1)) == 3000000, 'stop bound changed: review the modeled owner delays'
    command = ['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
               '-DRETURN_LIMIT_US=' + limit.group(1), '-I' + str(root / 'include'), '-I' + str(directory), '-I' + str(root / 'apps/os'),
               str(ROOT / 'checks/os-failure-step.c'),
               str(directory / 'quiesce.c'), '-o', str(directory / 'model')]
    compiled = subprocess.run(command, capture_output=True, text=True)
    (directory / 'compile.log').write_text(compiled.stdout + compiled.stderr)
    assert compiled.returncode == 0, compiled.stderr
    return directory / 'model'


def run(binary, mode, target=0, delay=0, success=True):
    result = subprocess.run([str(binary), str(mode), str(target), str(delay)], capture_output=True, text=True)
    if success:
        assert result.returncode == 0, '%s mode %d target %d: %s' % (binary, mode, target, result.stderr)
    return result.returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--source-root', type=Path, default=ROOT, help='source under review; default this checkout')
    args = parser.parse_args()
    root = args.source_root.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    sources = {str(p.relative_to(root)): p.read_text() for p in (root / 'apps/os').glob('*.c')}
    required = sorted(inventory(sources))
    assert set(BASE) <= set(required), ('an owner every boot registers has no descriptor', sorted(set(BASE) - set(required)))
    scenarios = sorted({tuple(sorted(BASE))} | {tuple(sorted({*BASE, owner})) for owner in required} | {tuple(required)})
    errors = source_problems(sources, required)
    assert not errors, '\n'.join(errors)
    mutants = source_mutants(sources, required)
    cases = 0
    for i, actors in enumerate(scenarios):
        binary = build(root, args.output, actors, 'scenario-%d' % i)
        for mode in (0, 1, 5):
            run(binary, mode);cases += 1
    # Stress all declared owners in one registry. Some of them share an
    # exclusive controller, so no boot opens all of them at once.
    binary = build(root, args.output, required, 'all-owner-registry')
    for i, owner in enumerate(required):
        run(binary, 2, i);cases += 1
        run(binary, 3, i);cases += 1
        run(binary, 11, i);cases += 1
    run(binary, 4);cases += 1
    orders = ('WORK', 'QUEUES', 'DEVICES', 'CLOCK', 'THERMAL', 'PMIC')
    earliest = min(range(len(required)), key=lambda i: orders.index(expected_order(required[i])))
    for mode in (6, 8):
        run(binary, mode, earliest);cases += 1
    late_observer = required.index('NPU') if 'NPU' in required else earliest
    for mode in (9, 10):
        run(binary, mode, late_observer);cases += 1
    observed = build(root, args.output, required, 'class-publication', publication_probe=True)
    run(observed, 7);cases += 1
    for ms in range(40):
        run(binary, 1, delay=100000 + ms * 1000);cases += 1
    registry = (root / 'apps/os/quiesce.c').read_text()
    changes = [
        ('does-not-wait', 'if(pending)return OS_QUIESCE_PENDING;', 'if(pending&&0)return OS_QUIESCE_PENDING;'),
        ('repeats-failed-owner', 'if(r!=OS_QUIESCE_FAULT){', 'if(1){'),
        ('fault-hides-later-owner', 'faults|=r==OS_QUIESCE_FAULT;', 'faults|=r==OS_QUIESCE_FAULT;if(faults)return OS_QUIESCE_FAULT;'),
        ('fault-replaces-first-code',
         'if(atomic_compare_exchange_strong_explicit(&q->fault_state,&none,1,memory_order_acq_rel,memory_order_acquire)){',
         'if(1){(void)none;'),
    ]
    if len({expected_order(owner) for owner in required}) < len(required):
        changes.append(('peer-not-requested',
                        'if(p->order==order&&!skipped(p))atomic_store_explicit(&p->requested,1,memory_order_release);',
                        '(void)p;'))
    # The drained test: a fault the owner contained finishes its owner; any other fault does not.
    drained = 'return r==OS_QUIESCE_DONE||(r==OS_QUIESCE_FAULT&&atomic_load_explicit(&p->contained,memory_order_acquire));'
    assert registry.count(drained) == 1
    for name, new, mode in (('contained-fault-holds-back', 'return r==OS_QUIESCE_DONE;', 11),
                            ('every-fault-drains', 'return r!=OS_QUIESCE_PENDING;', 3)):
        bad = build(root, args.output, required, 'mutant-' + name, registry=registry.replace(drained, new))
        assert not run(bad, mode, 0, success=False), 'undetected registry mutant ' + name
        mutants += 1
    for name, old, new in changes:
        assert registry.count(old) == 1, name
        bad = build(root, args.output, required, 'mutant-' + name, registry=registry.replace(old, new))
        mode = 3 if name.startswith('fault-') or name == 'repeats-failed-owner' else 1
        assert not run(bad, mode, 0, success=False), 'undetected registry mutant ' + name
        mutants += 1
    # DONE is a stopped proof that remains under observation until the stop
    # ends. A late hardware fault must invalidate that proof while a later
    # owner is pending, including observers that return FAULT directly.
    stopped = 'if(r!=OS_QUIESCE_FAULT){'
    assert registry.count(stopped) == 1
    bad = build(root, args.output, required, 'mutant-skips-completed-health',
                registry=registry.replace(stopped, 'if(r!=OS_QUIESCE_DONE){'))
    assert not run(bad, 9, late_observer, success=False), 'a completed owner hid a late fault'
    mutants += 1
    expected = 'unsigned expected=previous;'
    assert registry.count(expected) == 1
    bad = build(root, args.output, required, 'mutant-cannot-revoke-done',
                registry=registry.replace(expected, 'unsigned expected=OS_QUIESCE_PENDING;(void)previous;'))
    assert not run(bad, 10, late_observer, success=False), 'a direct FAULT reply kept DONE'
    mutants += 1
    # A raw request must remain invisible until every peer request has been
    # stored. The probe schedules the observer at each publication boundary.
    armed = '(atomic_load_explicit(&armed_classes,memory_order_acquire)&(1u<<q->order))&&'
    assert registry.count(armed) == 1
    bad = build(root, args.output, required, 'mutant-class-visible-before-release',
                registry=registry.replace(armed, ''), publication_probe=True)
    assert not run(bad, 7, success=False), 'partial class publication was observable'
    mutants += 1
    # Fault reporting is independent of class advancement. An unrequested
    # later owner can fail while the first class is still waiting.
    a, b = function_span(registry, 'os_quiesce_step_to')
    driven = registry[a:b]
    assert driven.count('os_quiesce_note_faults(note);') == 2
    bad = build(root, args.output, required, 'mutant-pending-hides-later-fault',
                registry=registry[:a] + driven.replace('os_quiesce_note_faults(note);', '(void)note;') + registry[b:])
    assert not run(bad, 6, earliest, success=False), 'a pending class hid a later fault'
    mutants += 1
    unsafe_complete = '{atomic_store_explicit(&q->result,OS_QUIESCE_DONE,memory_order_release);}'
    a, b = function_span(registry, 'os_quiesce_complete')
    bad = build(root, args.output, required, 'mutant-complete-erases-fault',
                registry=registry[:a] + unsafe_complete + registry[b:])
    assert not run(bad, 3, 0, success=False), 'completion erased an asynchronous fault'
    mutants += 1
    report = {'actors': required, 'registrations': {a: inventory(sources)[a] for a in required},
              'scenario_actor_sets': scenarios, 'runtime_cases': cases, 'caught_mutants': mutants,
              'scope': 'registry and direct callback source checks; no hardware or full call-graph proof'}
    (args.output / 'coverage.json').write_text(json.dumps(report, indent=2) + '\n')
    print('PASS stop of every owner: %d actors, %d runtime cases, %d caught mutants' % (len(required), cases, mutants))


if __name__ == '__main__':
    main()
