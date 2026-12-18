#!/usr/bin/env python3
"""Run native OS PCM capture and stream checks against a modeled DMA service.

The fixture includes apps/os/audio.c unchanged and links apps/os/capture.c
and the I2S format planner. DMA replies, audio-parent readiness, the ledger's
buffer and the audio service's first open are modeled. Provider construction is replaced at the existing
stream-fixture boundary. The runner uses the flags of apps/os/audio.c from
a configured build with CMAKE_EXPORT_COMPILE_COMMANDS=ON.

The cases cover two capture generations at three lengths, exact PCM bytes,
returned buffer identity and untouched 64-byte caller headroom; the open's
format validation, the buffer it takes for max_frames, the 16-bit rule with
I2S, a repeated open, nothing opened before the first ss_capture_open, and
the stream's run-time configuration, refused after a run has started;
discontinuous or stopped DMA; request refusals; progress reports; accepted
formats and the vendor rate families; direct
stream delivery and timestamps; and full-ring and start/stop handshakes. No
device or audio hardware is opened.

With --baseline REVISION, the historical capture fixture runs that revision's
capture client. Its WAV payload must equal the current PCM for each generation.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shlex
import subprocess
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_INTR
from harness import machine as harness_machine
from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X1

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:sup}', '--output', '{output}']]
CASES = ['two-generations-pcm-headroom-and-stream-reuse', 'discontinuous-period-refused',
         'self-stopped-stream-refused', 'request-rules', 'progress-reports',
         'formats-periods-and-buffers', 'rates-and-period-sizes', 'full-ring-and-handshakes',
         'cyclic-staging-and-reopen', 'cyclic-copy-refusal-retains-lease', 'reversed-timestamps-retain-lease',
         # Mode 12 tested the supervised lifetime, which is gone; the numbers of the later modes stay.
         'unopened-service-touches-nothing', None,
         'return-drains-and-retires-parents', 'return-waits-for-outstanding-request',
         'failure-window-keeps-admission-open', 'return-retains-unproven-phase-until-deadline',
         'return-observes-deadline-between-mutex-attempts', 'return-verifies-final-interrupt-mask',
         'owner-blocks-on-idle-and-busy-reply', 'owner-preserves-device-publication-racing-reply',
         'owner-retains-on-exact-operation-expiry', 'open-rules-and-run-time-configuration',
         'captures-more-than-64-periods-and-refuses-insufficient-memory']
LENGTHS = [16000, 20480, 80000]
if not __debug__:
    raise RuntimeError('checks require assertions')


def vendor_families(i2s, platform):
    """The vendor's rate families, from checks/i2s-rates-reference.py."""
    spec = importlib.util.spec_from_file_location('i2s_rates_reference', ROOT / 'checks/i2s-rates-reference.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.vendor_families(i2s, platform)


def image(command, out, name):
    path = out / (name + '.elf')
    subprocess.run(command + ['-o', str(path)], check=True)
    with path.open('rb') as stream:
        elf = ELFFile(stream)
        segments = [(int(p['p_vaddr']), bytes(p.data()), int(p['p_memsz']))
                    for p in elf.iter_segments() if p['p_type'] == 'PT_LOAD']
        symbols = {s.name: (int(s['st_value']), int(s['st_size']))
                   for s in elf.get_section_by_name('.symtab').iter_symbols()}
    return segments, symbols


def run(segments, symbols, mode, samples, read=()):
    uc = harness_machine()
    pages = set()
    for address, data, size in segments:
        for page in range(address & ~4095, (address + size + 4095) & ~4095, 4096):
            if page not in pages:
                uc.mem_map(page, 4096)
                pages.add(page)
        uc.mem_write(address, data)
    uc.mem_map(0x50000000, 0x10000)
    uc.reg_write(UC_ARM64_REG_SP, 0x5000f000)
    uc.reg_write(UC_ARM64_REG_X0, mode)
    uc.reg_write(UC_ARM64_REG_X1, samples)
    uc.hook_add(UC_HOOK_INTR, lambda machine, interrupt, unused: machine.emu_stop())
    uc.emu_start(symbols['os_check_run'][0], 0, count=400000000)
    result = int.from_bytes(uc.mem_read(symbols['os_check_result'][0], 4), 'little')
    return result, {name: bytes(uc.mem_read(*symbols[name])) for name in read}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True, help='audio OS build with compile_commands.json')
    parser.add_argument('--lld', type=Path, default=Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld')
    parser.add_argument('--vendor', type=Path, default=Path.home() / '.cache/sunstoneos/sources/i2s')
    parser.add_argument('--vendor-platform', type=Path, default=Path.home() / '.cache/sunstoneos/sources/i2s-platform')
    parser.add_argument('--baseline', help='revision whose historical capture payload must produce the same PCM bytes')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    families = vendor_families(args.vendor, args.vendor_platform)
    commands = json.loads((args.build / 'compile_commands.json').read_text())
    unit = next(u for u in commands if u['file'].endswith('/apps/os/audio.c'))
    flags = shlex.split(unit['command'])
    compiled_root = str(Path(unit['file']).resolve().parents[2])
    flags = [flag.replace(compiled_root, str(ROOT)) for flag in flags]
    flags = [f for f in flags[:flags.index('-o')] if not f.endswith('sunstone_relaxed_memory.h')]  # the model links the strict memory.c
    link = [str(ROOT / 'runtime/memory.c'), str(ROOT / 'runtime/memmove.c'), '-nostdlib', '--ld-path=' + str(args.lld),
            '-Wl,-Ttext=0x41000000', '-Wl,-e,os_check_run', '-Wl,--gc-sections',
            '-Wl,--wrap=os_audio_stream_open']
    command = flags + [str(ROOT / 'checks/os-image-audio.c'), str(ROOT / 'apps/os/capture.c'),
                       str(ROOT / 'drivers/audio/a733_i2s.c')] + link
    segments, symbols = image(command, out, 'os-image-audio')
    results, pcms = {}, {}
    for mode, case in enumerate(CASES):
        if case is None:
            continue
        lengths = LENGTHS if mode == 0 else [16000]
        for samples in lengths:
            read = ['os_check_pcm'] if mode == 0 else ['os_check_accepted', 'os_check_rates'] if mode == 5 else []
            result, memory = run(segments, symbols, mode, samples, read)
            results[case if mode else '%s-%d' % (case, samples)] = result
            assert result == 1, (case, samples, result)
            if mode == 0:
                pcms[samples] = memory['os_check_pcm']
            if mode == 5:
                rates = [int.from_bytes(memory['os_check_rates'][i:i + 4], 'little')
                         for i in range(0, len(memory['os_check_rates']), 4)]
                accepted = [r for r, ok in zip(rates, memory['os_check_accepted']) if ok]
                expected = [r for r in families[24576000] if r in rates]
                assert accepted == expected, (accepted, expected)
                assert not set(accepted) & set(families[22579200]), accepted
                assert set(families[24576000]) <= set(rates) and set(families[22579200]) <= set(rates)
                results['accepted-rates'] = accepted
    # Every image links the I2S service: the OS image holds a pointer to the stream's state, which the ledger supplies
    # when the stream is bound, and no state of its own.
    # Other units (the Bluetooth Classic audio and HFP services) have a static named audio too; the local symbols that
    # follow audio.c's STT_FILE entry are apps/os/audio.c's.
    with (args.build / 'sunstone-a733-os.elf').open('rb') as stream:
        state, unit = [], None
        for s in ELFFile(stream).get_section_by_name('.symtab').iter_symbols():
            if s['st_info']['type'] == 'STT_FILE':
                unit = s.name
            elif s.name == 'audio' and unit == 'audio.c':
                state.append(s)
    assert len(state) == 1 and state[0]['st_size'] == 8, [s['st_size'] for s in state]
    results['state-from-the-ledger'] = 1
    record = {'passed': True, 'physical_access': False, 'cases': results, 'command': command,
              'vendor_rate_families': {str(k): v for k, v in families.items()},
              'sources_sha256': {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in
                                 ('apps/os/audio.c', 'apps/os/audio-stream.h', 'apps/os/capture.c',
                                  'apps/os/application.h', 'include/sunstone_app.h', 'checks/os-image-audio.c',
                                  'checks/os-image-audio-model.h')}}
    if args.baseline:
        base = out / 'baseline' / 'apps' / 'os'
        base.mkdir(parents=True)
        for name in ('audio.c', 'os.h'):
            (base / name).write_bytes(subprocess.run(['git', '-C', str(ROOT), 'show', args.baseline + ':apps/os/' + name],
                                                     check=True, capture_output=True).stdout)
        command = flags + ['-iquote', str(base), str(ROOT / 'checks/os-image-audio-baseline.c')] + link
        segments, symbols = image(command, out, 'os-image-audio-baseline')
        identical = {}
        for samples in LENGTHS:
            result, memory = run(segments, symbols, 0, samples, ['os_check_wav'])
            assert result == 1, ('baseline', samples, result)
            size = 2 * samples
            new, old = pcms[samples], memory['os_check_wav']
            half_new, half_old = len(new) // 2, len(old) // 2
            for g in range(2):
                a, b = new[g * half_new:g * half_new + size], old[g * half_old + 44:g * half_old + 44 + size]
                assert a == b, ('PCM differs from the baseline', samples, g + 1)
                identical['%d-generation-%d' % (samples, g + 1)] = hashlib.sha256(a).hexdigest()
        record['baseline'] = {'revision': subprocess.run(['git', '-C', str(ROOT), 'rev-parse', args.baseline],
                                                         check=True, capture_output=True, text=True).stdout.strip(),
                              'identical_pcm_sha256': identical, 'command': command}
    (out / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print('PASS OS audio stream: ' + ', '.join(c for c in CASES if c) + (', baseline PCM identical' if args.baseline else ''))


if __name__ == '__main__':
    main()
