#!/usr/bin/env python3
"""Check upper Bluetooth retirement and actual synchronous-audio wire closure.

The wire fixture is built from the pinned checks/bt-sco.py references, or an
existing output can be supplied. Core and HFP references construct the
controller replies independently of these changes.
The upper fixture models protocol boundaries and checks the production owner's
ordering, deadlines and retained buffers. Neither fixture qualifies hardware.

Each of the eight mutations of the owner (apps/bluetooth/headset.c) must make
its fixture fail. A mutation's verdict follows from this check's own files, the
wire references and the mutated text, so it is recorded under their content
(checks/result_cache.py control) and runs again only when one of them changes;
--all-mutants runs every one. The UART and Bluetooth units are compiled once and
linked into the SCO, timing and mutation fixtures.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys

from harness import CACHE, CLANG, SANITIZE, environment
import result_cache

ROOT = Path(__file__).resolve().parents[1]
# The standalone Bluetooth image's build (in the central applications build) supplies the pinned Zephyr security header and
# the compile command of apps/bluetooth/headset.c.
GATE_RUNS = [['--build', '{build:a733-applications}', '--output', '{output}']]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--build', type=Path, required=True)
    p.add_argument('--wire-fixture', type=Path)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--remaining', action='store_true', help='Run mutations and native compiles; reuse an already passing upper/SCO batch')
    p.add_argument('--all-mutants', action='store_true', help='run every mutation, recorded verdicts included')
    a = p.parse_args()
    verdicts = None if a.all_mutants else CACHE / 'gate-results/bluetooth-headset-return'
    out = a.output.resolve(); out.mkdir(parents=True, exist_ok=False)
    if a.wire_fixture is None:
        a.wire_fixture = out / 'wire-reference'
        command = [sys.executable, str(ROOT / 'checks/bt-sco.py'), '--references-only',
                   '--output', str(a.wire_fixture)]
        for option, source in [('source', 'bluetooth-hci'), ('l2cap-source', 'bluetooth-l2cap'),
                               ('sdp-source', 'bluetooth-sdp'), ('rfcomm-source', 'bluetooth-rfcomm'),
                               ('hfp-source', 'bluetooth-hfp'), ('audio-source', 'bluetooth-audio'),
                               ('core-source', 'bluetooth-incoming')]:
            command += ['--' + option, str(CACHE / 'sources' / source)]
        result = subprocess.run(command, cwd=ROOT, env=environment(), capture_output=True, text=True)
        (out / 'references-command.json').write_text(json.dumps(command, indent=2) + '\n')
        (out / 'references.log').write_text(result.stdout + result.stderr)
        assert result.returncode == 0, 'see ' + str(out / 'references.log')
    reference = json.loads((a.wire_fixture / 'results.json').read_text())
    assert reference['primary_sources']['Core54_HTML'] == '66d656a886aa0f0aa3e62baddffe5c517ce2fcda9886002c58208fe3f000b0e6'
    assert reference['primary_sources']['HFP19'] == '56f5fcce59cc4342c38d13ed44cc87b28ce73d1f2214dc909d121c378575fa41'
    for name, digest in reference['artifacts'].items():
        assert hashlib.sha256((a.wire_fixture / name).read_bytes()).hexdigest() == digest
    (out / 'headset-sco-fixture.h').write_text((ROOT / 'checks/bt-sco.c').read_text().replace(
        'int main(int argc,char **argv)', 'int previous_sco_main(int argc,char **argv)'))
    original = (ROOT / 'apps/bluetooth/headset.c').read_text()
    def function(name):
        start = original.index('static int ' + name + '(')
        body = original.index('{', start); depth = 1; end = body + 1
        while depth:
            depth += (original[end] == '{') - (original[end] == '}'); end += 1
        return original[start:end]
    scan_source = '\n'.join(function(n) for n in ('stop_audio_records', 'stop_control_step',
                                                 'stop_audio_service', 'stop_consumers_step', 'stop_acl_step'))
    bindings = {'classic.audio': 'scan.q', 'classic.acl': 'scan.g.rf.d.lower.a',
                'classic.l2cap': 'scan.g.rf.d.lower.q', 'classic.ag': 'scan.g.ag',
                'classic.rfcomm': 'scan.g.rf.client', 'classic.discovery': 'scan.g.rf.d.client',
                'classic.server': 'scan.g.sdp', 'voice.partial_serial': 'scan_partial_serial',
                'voice.partial_offset': 'scan_partial_offset'}
    for name, value in bindings.items():
        scan_source = scan_source.replace(name, value)
    (out / 'headset-scan-step.h').write_text(scan_source + '\n')
    kernel = CACHE / 'sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2'
    flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *SANITIZE,
             '-ffunction-sections', '-fdata-sections', '-I' + str(ROOT / 'include')]
    upper = ['-DSUNSTONE_AIC8800_RSN=1', '-DINCLUDE_xSemaphoreGetMutexHolder=1',
             '-DSUNSTONE_BLUETOOTH_HEADSET=1', '-I' + str(ROOT / 'network/include'),
             '-I' + str(ROOT / 'apps/bluetooth'), '-I' + str(kernel / 'include'),
             '-I' + str(kernel / 'portable/GCC/ARM_AARCH64_SRE'), '-I' + str(a.build / 'bluetooth-application/security')]
    commands = []

    def run(label, command, succeeds=True):
        if a.remaining and label in ('upper-build', 'upper', 'sco-build', 'sco'):
            return ''
        command = list(map(str, command)); commands.append(command)
        result = subprocess.run(command, cwd=ROOT, env=environment(), capture_output=True, text=True)
        (out / (label + '.log')).write_text(result.stdout + result.stderr)
        (out / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
        assert (result.returncode == 0) == succeeds, label + ': see ' + str(out / (label + '.log'))
        return result.stdout

    run('upper-build', [CLANG, *upper, *flags, ROOT / 'checks/bluetooth-headset-return.c',
                       '-Wl,--gc-sections', '-o', out / 'upper'])
    run('upper', [out / 'upper'])
    workers = ['bt_h4', 'bt_hci', 'bt_acl', 'bt_l2cap', 'bt_sdp', 'bt_rfcomm', 'bt_sdp_server', 'bt_hfp_ag', 'bt_sco']
    sources = [ROOT / ('drivers/bluetooth/' + name + '.c') for name in workers]
    # The stack's units include none of the fixture headers, so the SCO, timing and mutation fixtures link the same objects.
    stack = []
    for source in [ROOT / 'drivers/uart/a733_uart.c', *sources]:
        stack.append(out / 'stack' / (source.stem + '.o')); stack[-1].parent.mkdir(exist_ok=True)
        subprocess.run(list(map(str, [CLANG, *flags, '-c', source, '-o', stack[-1]])), cwd=ROOT, env=environment(), check=True)
    run('sco-build', [CLANG, *flags, '-I' + str(out), '-I' + str(a.wire_fixture), '-I' + str(ROOT / 'checks'),
                     *stack, ROOT / 'checks/bluetooth-headset-return-sco.c', '-o', out / 'sco'])
    run('sco', [out / 'sco'])
    run('timing-build', [CLANG, *flags, '-I' + str(out), '-I' + str(a.wire_fixture), '-I' + str(ROOT / 'checks'),
                        *stack, ROOT / 'checks/bluetooth-headset-return-timing.c', '-o', out / 'timing'])
    run('timing', [out / 'timing'])
    checker = result_cache.checker(Path(__file__), ROOT / 'checks/harness.py', ROOT / 'checks/bt-sco.c', ROOT / 'checks/bt-sco.py',
                                   *(ROOT / ('checks/bluetooth-headset-return' + part + '.c') for part in ('', '-sco', '-timing')),
                                   a.wire_fixture / 'results.json', extra=(result_cache.compiler(CLANG, [*flags, *upper]),))
    recorded = 0

    def control(name, text, build, arguments=()):
        """Build one mutation from its text and require its fixture to fail, or reuse the recorded verdict."""
        def fails():
            run(name, [build(), *arguments], succeeds=False)
            return dict(mutation=name)
        return result_cache.control(verdicts, result_cache.key(checker, name, text, *arguments), fails)[1]
    consumer_source = function('stop_consumers_step')
    for name, value in bindings.items():
        consumer_source = consumer_source.replace(name, value)
    assert scan_source.count(consumer_source) == 1
    service = '||!stop_audio_service()'
    assert scan_source.count(service) == 4
    pump_mutations = {
        'scan-without-consumers': (scan_source.replace(consumer_source, 'static int stop_consumers_step(uint64_t bound){return bt_acl_step(&scan.g.rf.d.lower.a,64,bound);}\n'), []),
        'voice-without-consumers': (scan_source.replace(consumer_source, 'static int stop_consumers_step(uint64_t bound){return bt_hfp_ag_step(&scan.g.ag,64,128,bound);}\n'), ['--voice-only']),
        'discovery-without-consumers': (scan_source.replace(consumer_source, 'static int stop_consumers_step(uint64_t bound){return bt_sdp_step(&scan.g.rf.d.client,64,bound);}\n'), ['--discovery-only']),
        'defer-sco-service': (scan_source.replace(service, ''), ['--cadence-only']),
    }
    def variant_build(name, body, fixture):
        variant = out / name; variant.mkdir()
        (variant / 'headset-scan-step.h').write_text(body)
        run(name + '-build', [CLANG, *flags, '-Wno-unused-function', '-I' + str(variant),
            '-I' + str(out), '-I' + str(a.wire_fixture), '-I' + str(ROOT / 'checks'),
            *stack, ROOT / fixture, '-o', variant / 'run'])
        return variant / 'run'
    for name, (body, arguments) in pump_mutations.items():
        assert body != scan_source, name
        recorded += control(name, body, lambda: variant_build(name, body, 'checks/bluetooth-headset-return-sco.c'), arguments)
    acl_source = function('stop_acl_step')
    for name, value in bindings.items():
        acl_source = acl_source.replace(name, value)
    assert scan_source.count(acl_source) == 1
    timing_mutations = {
        'rotate-consumers': scan_source.replace(consumer_source,
            'static int stop_consumers_step(uint64_t bound){return previous_consumer_rotation(bound);}'),
        'defer-acl-refusal': scan_source.replace(acl_source,
            'static int stop_acl_step(uint64_t bound){return previous_acl_progress(bound);}'),
    }
    for name, body in timing_mutations.items():
        assert body != scan_source, name
        recorded += control(name, body, lambda: variant_build(name, body, 'checks/bluetooth-headset-return-timing.c'))
    mutations = {
        'skip-audio-drain': ('bt_sco_quiescent(&classic.audio)', '1'),
        'release-pending-pdu': ('if(classic.l2cap.tx[i].state!=BT_L2CAP_FREE||classic.l2cap.rx[i].state!=BT_L2CAP_FREE)return 0;',
                                'if(classic.l2cap.tx[i].state!=BT_L2CAP_FREE||classic.l2cap.rx[i].state!=BT_L2CAP_FREE)break;'),
    }
    for name, (before, after) in mutations.items():
        assert original.count(before) == (3 if name == 'skip-audio-drain' else 1)
        provider_text = original.replace(before, after)

        def upper_build():
            provider = out / (name + '.c'); provider.write_text(provider_text)
            fixture = out / (name + '-fixture.c')
            fixture.write_text((ROOT / 'checks/bluetooth-headset-return.c').read_text().replace(
                '#include "../apps/bluetooth/headset.c"', '#include "' + str(provider) + '"'))
            run(name + '-build', [CLANG, *upper, *flags, fixture, '-Wl,--gc-sections', '-o', out / name])
            return out / name
        recorded += control(name, provider_text, upper_build)
    units = json.loads((a.build / 'compile_commands.json').read_text())
    unit = next(u for u in units if u['file'].endswith('/apps/bluetooth/headset.c'))
    source_root = str(Path(unit['file']).parents[2])
    native = [f.replace(source_root, str(ROOT)) for f in shlex.split(unit['command'])]
    i = native.index('-o'); native[i + 1] = str(out / 'headset.o')
    run('native-headset', native)
    run('native-sco', [CLANG, '--target=aarch64-none-elf', '-std=c11', '-Wall', '-Wextra', '-Werror',
                       '-ffreestanding', '-fno-builtin', '-O2', '-I' + str(ROOT / 'include'),
                       '-c', ROOT / 'drivers/bluetooth/bt_sco.c', '-o', out / 'bt_sco.o'])
    inputs = [ROOT / 'apps/bluetooth/headset.c', ROOT / 'apps/bluetooth/headset.h', *sources,
              ROOT / 'include/bt_sco.h', ROOT / 'checks/bluetooth-headset-return.c',
              ROOT / 'checks/bluetooth-headset-return-sco.c', ROOT / 'checks/bluetooth-headset-return-timing.c',
              ROOT / 'checks/bt-sco.py', Path(__file__), a.wire_fixture / 'results.json']
    (out / 'result.json').write_text(json.dumps(dict(passed=True, physical_access=False,
        upper_cases=0 if a.remaining else 9, refused_modes=[] if a.remaining else [4, 5, 6],
        sco_wire_cases=0 if a.remaining else 9, owned_scan_composition=not a.remaining,
        owned_voice_composition=not a.remaining, concurrent_discovery_composition=not a.remaining,
        next_pass_refusal_cadence=not a.remaining, late_acl_data_proof=not a.remaining,
        timing_comparisons=10, caught_mutations=[*pump_mutations, *timing_mutations, *mutations], recorded_mutation_verdicts=recorded,
        references=reference['primary_sources'], inputs={str(f): hashlib.sha256(f.read_bytes()).hexdigest() for f in inputs}), indent=2) + '\n')
    print(('PASS ten timing comparisons, eight mutations and native objects' if a.remaining else
           'PASS nine upper cases, nine SCO wire cases, five compositions, ten timing comparisons, three mode refusals, eight mutations and native objects')
          + ' (%d mutations by their recorded verdicts)' % recorded)


if __name__ == '__main__':
    main()
