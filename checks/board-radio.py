#!/usr/bin/env python3
"""Check the radio coordinator and its station's admission without protocol replay.

apps/os/board-radio.c is built once, as the OS image's, whose client exchanges run on the network task. The
service's other build, without the radio's interrupt and with no network, is gone, and so is its half of this check.
checks/board-radio.c is built with SUNSTONE_A733_RADIO_IRQ, which the radio's own headers and drivers still read."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/usb-net.c', 'apps/os/usb-net.h', 'apps/os/os-boot.h', 'platform/a733-smp-cached/boot.h']
GATE_RUNS = [
    ['--output', '{output}', '--freertos', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include'],
]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ['output', 'freertos', 'headers']:
        p.add_argument('--' + name, type=Path, required=True)
    p.add_argument('--cc', default='/usr/bin/clang-21')
    p.add_argument('--reuse-digest', type=Path,
                   help='Reuse only an unchanged preserved digest object from a stopped batch')
    a = p.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    commands = []
    artifacts = []

    def preserve():
        dependencies = {Path(__file__).resolve(), ROOT / 'docs/board-radio.md'}
        dependencies.update(ROOT / path for path in [
            'apps/os/board-radio.c', 'apps/os/wifi_card.c', 'apps/os/wifi-card-format.c', 'apps/os/radio.h', 'drivers/net/a733_radio_result.c', 'include/a733_radio_result.h', 'apps/os/identity.h',
            'checks/board-radio.c', 'checks/board-radio-security.c', 'checks/board-radio-status.c', 'network/sockring.c', 'network/sockring.h',
            'drivers/net/a733_radio.c', 'include/a733_radio.h',
            'drivers/net/aic8800_sdio_transport.c', 'include/aic8800_sdio_transport.h',
            'drivers/net/a733_radio_platform.c', 'include/a733_radio_platform.h',
            'drivers/storage/storage_digest.c'])
        for dep in out.glob('*.d'):
            for name in shlex.split(dep.read_text().replace('\\\n', ' ').split(':', 1)[1]):
                path = Path(name)
                dependencies.add(path.resolve() if path.is_absolute() else (ROOT / path).resolve())
        manifest = {}
        for source in sorted(dependencies):
            identity = digest(source)
            target = out / 'inputs' / identity / source.name
            target.parent.mkdir(parents=True, exist_ok=True)
            if not target.exists():
                shutil.copyfile(source, target)
            manifest[str(source)] = {'sha256': identity, 'snapshot': str(target.relative_to(out))}
        (out / 'inputs.json').write_text(json.dumps(manifest, indent=2) + '\n')
        (out / 'artifacts.json').write_text(json.dumps({str(f.relative_to(out)): digest(f) for f in artifacts}, indent=2) + '\n')
        (out / 'compiler.json').write_text(json.dumps({'path': a.cc, 'sha256': digest(Path(a.cc).resolve())}, indent=2) + '\n')

    def run(name, command):
        commands.append(command)
        result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True,
                                env={**os.environ, 'ASAN_OPTIONS': 'halt_on_error=1'})
        (out / (name + '.log')).write_text(result.stdout + result.stderr)
        if result.returncode:
            raise RuntimeError(name + ': see preserved log')
        return result.stdout

    try:
        common = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                  '-DSUNSTONE_AIC8800_RSN=1', '-DINCLUDE_xSemaphoreGetMutexHolder=1',
                  '-ffunction-sections', '-fdata-sections',
                  '-Inetwork/include', '-Iinclude', '-I' + str(a.freertos / 'include'),
                  '-I' + str(a.freertos / 'portable/GCC/ARM_AARCH64_SRE')]
        digest_object = out / 'host-digest.o'
        if a.reuse_digest:
            prior = a.reuse_digest.resolve()
            prior_inputs = json.loads((prior / 'inputs.json').read_text())
            prior_artifacts = json.loads((prior / 'artifacts.json').read_text())
            assert digest(prior / 'host-digest.o') == prior_artifacts['host-digest.o']
            assert digest(Path(a.cc).resolve()) == json.loads((prior / 'compiler.json').read_text())['sha256']
            for name in shlex.split((prior / 'host-digest.d').read_text().replace('\\\n', ' ').split(':', 1)[1]):
                source = Path(name).resolve() if Path(name).is_absolute() else (ROOT / name).resolve()
                assert digest(source) == prior_inputs[str(source)]['sha256']
            shutil.copyfile(prior / 'host-digest.o', digest_object)
            shutil.copyfile(prior / 'host-digest.d', out / 'host-digest.d')
            (out / 'reuse.json').write_text(json.dumps({'digest_object': str(prior / 'host-digest.o'),
                'sha256': digest(digest_object), 'scope': 'Unchanged successful digest compilation only.'}, indent=2) + '\n')
        else:
            run('host-digest', [a.cc, *common, '-fsanitize=address,undefined', '-MMD', '-MF',
                str(out / 'host-digest.d'), '-c', 'drivers/storage/storage_digest.c', '-o', str(digest_object)])
        artifacts.append(digest_object)
        # The scan events of board-radio come from the real codec, Wi-Fi scan parser and dispatcher; the event build's
        # sockets are the real rings of network/sockring.c.
        def host_object(source):
            obj = out / ('host-' + Path(source).stem + '.o')
            run('host-' + Path(source).stem, [a.cc, *common, '-fsanitize=address,undefined', '-MMD', '-MF',
                str(out / ('host-' + Path(source).stem + '.d')), '-c', source, '-o', str(obj)])
            artifacts.append(obj)
            return str(obj)

        producers = {
            'board-radio': [host_object(source) for source in (
                'drivers/net/aic8800_sdio_codec.c', 'drivers/net/aic8800_wifi.c', 'drivers/net/aic8800_dispatch.c',
                'network/sockring.c')],
            'board-radio-status': [host_object('apps/os/wifi_card.c'), host_object('apps/os/wifi-card-format.c')],
        }
        builds = {'board-radio': ('checks/board-radio.c', ['-DSUNSTONE_A733_RADIO_IRQ=1']),
                  'board-radio-security': ('checks/board-radio-security.c', []),
                  'board-radio-status': ('checks/board-radio-status.c', ['-DSUNSTONE_A733_OS=1', '-Iapps/os', '-Inetwork/ssh', '-Iplatform/a733-smp-cached',
                      '-fsanitize-address-globals-dead-stripping'])}
        for name, (source, defines) in builds.items():
            artifact = out / name
            obj = out / (name + '.o')
            run(name + '-build', [a.cc, *common, *defines, '-fsanitize=address,undefined',
                '-fno-omit-frame-pointer', '-MMD', '-MF', str(out / (name + '.d')),
                '-c', source, '-o', str(obj)])
            artifacts.append(obj)
            run(name + '-link', [a.cc, '-fsanitize=address,undefined', '-Wl,--gc-sections,-z,start-stop-gc',
                str(obj), str(digest_object), *producers.get(name, []), '-o', str(artifact)])
            artifacts.append(artifact)
        for index, source in enumerate(['apps/os/board-radio.c', 'apps/os/radio-bench.c', 'drivers/net/a733_radio.c',
                                        'drivers/net/aic8800_sdio_transport.c',
                                        'drivers/net/a733_radio_platform.c', 'drivers/net/a733_radio_result.c']):
            artifact = out / ('native-' + str(index) + '.o')
            run('native-' + str(index), [a.cc, '--target=aarch64-none-elf', '-mcpu=cortex-a55',
                '-ffreestanding', '-fno-builtin', '-mgeneral-regs-only', *common,
                '-isystem', str(a.headers), '-include', 'stdint.h', '-MMD', '-MF',
                str(out / ('native-' + str(index) + '.d')), '-c', source, '-o', str(artifact)])
            artifacts.append(artifact)
        preserve()
        for name in builds:
            assert 'PASS board radio' in run(name, [str(out / name)])
        (out / 'result.json').write_text(json.dumps({'passed': True,
            'scope': 'Actual coordinator/profile admission and station busy admission/retention with modeled lower protocol '
                     'observations; the build runs the address, HTTP and local '
                     'exchanges against a network task faked at net.h over the real socket rings. The OS owner model '
                     'checks channel and lease changes, remembered joins, hot-path skips, clean stop and faults. Native source compilation.',
            'limits': 'No physical SID, CE quality, RF, firmware transfer, WPA2 or IPv4 hardware qualification.'}, indent=2) + '\n')
    finally:
        preserve()
        (out / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')


if __name__ == '__main__':
    main()
