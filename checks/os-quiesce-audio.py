#!/usr/bin/env python3
"""Check the audio owner's return steps with the native owner and modeled replies."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:sup}', '--output', '{output}']]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def function(text, name):
    match = re.search(r'\b' + re.escape(name) + r'\([^;{}]*\)\s*\{', text)
    assert match, name
    begin = text.index('{', match.start())
    depth = 0
    for i in range(begin, len(text)):
        depth += text[i] == '{'
        depth -= text[i] == '}'
        if not depth:
            return text[begin:i + 1]
    raise AssertionError(name)


def source_problem(text, owner):
    start, callback = 'os_audio_stream_open', 'audio_quiesce_step'
    if not re.search(r'os_quiesce_register\(&' + owner + r'_quiesce\)', function(text, start)):
        return 'missing registration'
    if re.search(r'\b(platform_exit|board_fail|fail_close|a733_smp_exit_privileged)\s*\(', function(text, callback)):
        return 'stop in the quiesce callback'
    if 'os_quiesce_fault' not in function(text, 'fail_with'):
        return 'failure closes admission'
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    temporary = args.output / 'tmp'
    temporary.mkdir(exist_ok=True)
    os.environ['TMPDIR'] = str(temporary.resolve())
    commands = json.loads((args.build / 'compile_commands.json').read_text())
    model = load('audio_model', ROOT / 'checks/os-image-audio.py')
    lld = Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld'
    owners = ('audio',)
    records = {}
    for owner in owners:
        text = (ROOT / ('apps/os/' + owner + '.c')).read_text()
        assert source_problem(text, owner) is None
        no_registration = text.replace('os_quiesce_register(&' + owner + '_quiesce)', '1')
        assert source_problem(no_registration, owner) == 'missing registration'
        callback = function(text, owner + '_quiesce_step')
        stopped = text.replace(callback, callback.replace('{', '{ platform_exit(6);', 1), 1)
        assert source_problem(stopped, owner) == 'stop in the quiesce callback'
        unit = next(u for u in commands if u['file'].endswith('/apps/os/' + owner + '.c'))
        compiled_root = str(Path(unit['file']).resolve().parents[2])
        flags = [flag.replace(compiled_root, str(ROOT)) for flag in shlex.split(unit['command'])
                 if not flag.endswith('sunstone_relaxed_memory.h')]
        flags = flags[:flags.index('-o')]
        sources = ('checks/os-image-audio.c', 'apps/os/capture.c', 'drivers/audio/a733_i2s.c')
        command = flags + [str(ROOT / p) for p in (*sources, 'runtime/memory.c', 'runtime/memmove.c')] + [
            '-nostdlib', '--ld-path=' + str(lld), '-Wl,-Ttext=0x41000000', '-Wl,-e,os_check_run', '-Wl,--gc-sections']
        command += ['-Wl,--wrap=os_audio_stream_open']
        runs = [(mode, case, frames) for mode, case in enumerate(model.CASES) if case
                for frames in (model.LENGTHS if mode == 0 else [16000])]
        segments, symbols = model.image(command, args.output, owner + '-return')
        cases = {}
        for mode, case, frames in runs:
            result, _ = model.run(segments, symbols, mode, frames)
            cases[case + '-' + str(frames)] = result
            assert result == 1, (owner, mode, frames, result)
        rejected = 2
        register_sources = ['checks/os-audio-register.c', 'drivers/audio/a733_i2s_platform.c',
            'drivers/audio/a733_i2s.c', 'drivers/audio/a733_i2s_stream.c',
            'drivers/audio/a733_audio_leases.c', 'drivers/clock/a733_clock_leases.c',
            'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
            'drivers/dma/a733_dma.c', 'drivers/dma/a733_dma_controller.c',
            'runtime/memory.c', 'runtime/memmove.c']
        register_command = flags + [str(ROOT / p) for p in register_sources] + [
            '-nostdlib', '--ld-path=' + str(lld), '-Wl,-Ttext=0x41000000',
            '-Wl,-e,os_check_run', '-Wl,--gc-sections']
        parts, names = model.image(register_command, args.output, 'audio-register')
        for mode, case in enumerate(('two-tick-contention', 'global-expiry', 'late-access-leaves-the-lock')):
            result, _ = model.run(parts, names, mode, 0)
            assert result == 1, ('actual stream register', case, result)
            cases['actual-stream-register-' + case] = result
        replacements = {
            'skip-stream-drain': ('audio->stage=CANCEL;return 0;', 'audio->stage=RETURN_POOL;return 0;', 13),
            'skip-parent-proof': ('audio->stage=RETURN_PARENT;return 0;',
                                  'audio->stage=RETURN_DONE;os_quiesce_complete(&audio_quiesce);return 0;', 13),
            'slice-steady-stream': ('if(self!=audio->handle||slice>d)slice=d;', 'if(slice>d)slice=d;', 17),
            'spin-mask-wait': ('sunstone_deadline_wait_until(end-time<1000?end:time+1000)', '0', 18),
            'reply-is-device-progress': ('if(event&DMA_SERVICE_PROGRESS_EVENT)', 'if(event)', 19),
            'tick-idle-wait': ('int result=sunstone_deadline_wait_until(until);', 'int result=(int)ulTaskNotifyTake(pdTRUE,1);', 19),
        }
        fixture = (ROOT / 'checks/os-image-audio.c').read_text()
        for name, (old, new, mode) in replacements.items():
            assert old in text
            mutant = args.output / (name + '.c')
            mutant.write_text(text.replace(old, new, 1))
            replay = args.output / (name + '-fixture.c')
            replay.write_text(fixture.replace('"../apps/os/audio.c"', '"' + str(mutant.resolve()) + '"'))
            changed = [str(replay.resolve()) if arg == str(ROOT / 'checks/os-image-audio.c') else arg for arg in command]
            changed += ['-I' + str(ROOT / 'checks'), '-I' + str(ROOT / 'apps/os')]
            parts, names = model.image(changed, args.output, name)
            result, _ = model.run(parts, names, mode, 16000)
            assert result != 1, (name, 'accepted unsafe retirement')
            rejected += 1
        records[owner] = {'cases': cases, 'mutants_rejected': rejected,
                          'source_sha256': hashlib.sha256(text.encode()).hexdigest(), 'command': command}
    record = {'passed': True, 'physical_access': False, 'owners': records}
    (args.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print('PASS return owners: ' + ', '.join(owners) + '; delayed completion, retained faults, capture regressions; '
          + str(sum(r['mutants_rejected'] for r in records.values())) + ' mutants rejected')


if __name__ == '__main__':
    main()
