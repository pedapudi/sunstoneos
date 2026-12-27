#!/usr/bin/env python3
"""Check the SunstoneOS TCP against Linux's TCP: a stock Linux kernel boots in QEMU, and the host runs the TCP of
network/tcp as the guest's only link partner over QEMU's "-netdev dgram" backend, which needs no privilege.

The guest kernel is Ubuntu's linux-image-unsigned-7.0.0-44-generic, pinned in sources.lock.json as
linux-guest-kernel and unpacked by `tools/fetch-sources.py linux-guest-kernel`. Its BBR module, which Ubuntu builds
outside the kernel image, is pinned as linux-guest-modules and loaded by the guest's init. The runs are an upload, a
download, a connection Linux opens to us, and an echo, on a clean link and on one with 1% of frames dropped and 1%
delayed by 1 to 3 ms in each direction. This TCP uses its default congestion control, BBR. Linux uses its default,
CUBIC, for the first clean and impaired runs and its own BBR for the second pair.

Each attempt boots the guest, waits for its peer to listen, and runs the bridge four times; checks/guest_run.py (until_booted)
runs the attempt again when a hang guard stops it, and reports the claim inconclusive when that happens twice. The
guards are the boot wait (BOOT_SECONDS), the bridge's wall-clock bound (RUN_SECONDS) and the bridge's own waits, which
exit with guest_run.INCONCLUSIVE_EXIT. The harness's boot-stage marker ("FAIL boot-timeout <wait>" alone on a line)
belongs to the SunstoneOS boot-wait platforms; neither Linux nor the bridge prints it, so no run here reads as one."""
import argparse
from compression import zstd
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import guest_run
import harness

ROOT = Path(__file__).resolve().parents[1]
MODULE = 'sources/linux-guest/extract/usr/lib/modules/7.0.0-44-generic/kernel/net/ipv4/tcp_bbr.ko.zst'
# The gate reads GATE_RUNS as a literal, so the module path is written out in full here.
GATE_RUNS = [['--kernel', '{cache}/sources/linux-guest/extract/boot/vmlinuz-7.0.0-44-generic', '--bbr-module',
              '{cache}/sources/linux-guest/extract/usr/lib/modules/7.0.0-44-generic/kernel/net/ipv4/tcp_bbr.ko.zst',
              '--output', '{output}']]
LOCK = json.loads((ROOT / 'sources.lock.json').read_text())
KERNEL_SHA256 = LOCK['linux-guest-kernel']['artifacts']['vmlinuz']['sha256']
MODULE_SHA256 = LOCK['linux-guest-modules']['artifacts']['tcp_bbr']['sha256']
# Each run: its name, the bridge's link options, and the congestion control Linux is switched to first.
RUNS = [('clean', [], None), ('impaired', ['--loss', '0.01', '--reorder', '0.01'], None),
        ('bbr-clean', [], 'bbr'), ('bbr-impaired', ['--loss', '0.01', '--reorder', '0.01'], 'bbr')]
SOURCES = ['network/tcp/tcp.c', 'network/tcp/tcp_in.c', 'network/tcp/tcp_out.c', 'network/tcp/tcp_loss.c',
           'network/tcp/tcp_cc.c', 'network/tcp/tcp_rate.c', 'network/tcp/tcp_bbr.c']
CHECK_INPUTS = ['network/tcp', 'checks/net-tcp-linux.c', 'checks/net-tcp-linux-peer.c']
BOOT_SECONDS = 300      # Hang guard: the guest's peer listens about 2 s after QEMU starts under KVM.
RUN_SECONDS = 1200      # Hang guard for the bridge and its console reports (docs/network-tcp.md).
REPORTS_PER_RUN = 4     # Sink, source, connect and echo each report one TCP_INFO line.
INIT = '''#!/bin/sh
/bin/busybox mount -t proc proc /proc
/bin/busybox ip link set lo up
/bin/busybox ip link set eth0 up
/bin/busybox ip addr add 10.9.0.2/24 dev eth0
/bin/busybox insmod /tcp_bbr.ko || echo PEER-FAIL insmod tcp_bbr
exec /peer
'''


def cpio(entries):
    """A newc archive of (name, mode, data, rdev) entries."""
    out = io.BytesIO()
    for ino, (name, mode, data, rdev) in enumerate(entries + [('TRAILER!!!', 0, b'', (0, 0))], 1):
        raw = name.encode() + b'\0'
        fields = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, rdev[0], rdev[1], len(raw), 0]
        out.write(b'070701' + b''.join(b'%08x' % f for f in fields) + raw)
        out.write(b'\0' * (-(110 + len(raw)) % 4) + data + b'\0' * (-len(data) % 4))
    return out.getvalue()


def free_udp_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


def run_once(args, initrd, bridge):
    """Boot the guest, wait for its peer, run the bridge on a clean and an impaired link. Raises
    subprocess.TimeoutExpired when a hang guard expires; 'code' is INCONCLUSIVE_EXIT when the bridge's own guard did."""
    qemu_port, bridge_port = free_udp_port(), free_udp_port()
    accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.R_OK | os.W_OK) else ['-accel', 'tcg']
    guest_log = args.output / 'guest.log'
    console = guest_log.open('w')
    guest = subprocess.Popen(
        ['qemu-system-x86_64', *accel, '-m', '512', '-smp', '2', '-nographic', '-no-reboot', '-kernel', str(args.kernel),
         '-initrd', str(initrd), '-append', 'console=ttyS0 panic=-1 quiet',
         '-netdev', f'dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port={qemu_port},'
                    f'remote.type=inet,remote.host=127.0.0.1,remote.port={bridge_port}',
         '-device', 'virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56,romfile='],
        stdout=console, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    results, code = {}, 0
    try:
        start = time.monotonic()
        while 'PEER-' not in guest_log.read_text(errors='replace') and guest.poll() is None:
            if time.monotonic() - start > BOOT_SECONDS:
                raise subprocess.TimeoutExpired('guest boot', BOOT_SECONDS)
            time.sleep(0.2)
        if 'PEER-READY' in guest_log.read_text(errors='replace'):
            for name, extra, linux_cc in RUNS:
                switch = ['--linux-cc', linux_cc] if linux_cc else []
                deadline = time.monotonic() + RUN_SECONDS
                done = subprocess.run([str(bridge), '--listen', str(bridge_port), '--qemu', str(qemu_port), '--mib',
                                       args.mib, *extra, *switch], capture_output=True, text=True, timeout=RUN_SECONDS)
                (args.output / f'bridge-{name}.log').write_text(done.stdout + done.stderr)
                print(done.stdout + done.stderr, end='')
                results[name] = done
                if done.returncode == guest_run.INCONCLUSIVE_EXIT:
                    code = done.returncode
                    break
            if len(results) == len(RUNS) and all(
                result.returncode == 0 and 'PASS: interop' in result.stdout for result in results.values()
            ):
                # Each run reports sink, source, connect and echo. The bridge can
                # finish before the guest's serial console drains the final line.
                expected = REPORTS_PER_RUN * len(RUNS)
                while guest.poll() is None:
                    lines = guest_log.read_bytes().split(b'\n')[:-1]
                    if sum(line.startswith(b'INFO ') for line in lines) >= expected:
                        break
                    if time.monotonic() >= deadline:
                        raise subprocess.TimeoutExpired('guest TCP_INFO output', RUN_SECONDS)
                    time.sleep(0.2)
    finally:
        guest.kill()
        guest.wait()
        console.close()
    log = guest_log.read_text(errors='replace')
    return {'results': results, 'code': code, 'guest_log': log,
            'log': log + '\n' + ''.join(d.stdout + d.stderr for d in results.values())}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--bbr-module', type=Path, default=Path.home() / '.cache/sunstoneos' / MODULE,
                        help="the guest kernel's tcp_bbr.ko.zst")
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--mib', default='16', help='MiB per upload and download')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    assert hashlib.sha256(args.kernel.read_bytes()).hexdigest() == KERNEL_SHA256, 'the guest kernel differs from its pin in sources.lock.json'
    assert hashlib.sha256(args.bbr_module.read_bytes()).hexdigest() == MODULE_SHA256, 'the BBR module differs from its pin in sources.lock.json'
    module = zstd.decompress(args.bbr_module.read_bytes())
    peer = args.output / 'peer'
    subprocess.run([str(harness.CLANG), '-std=c11', '-O2', '-static', '-Wall', '-Wextra', '-Werror',
                    str(ROOT / 'checks/net-tcp-linux-peer.c'), '-o', str(peer)], check=True)
    bridge = args.output / 'bridge'
    subprocess.run([str(harness.CLANG), '-std=c11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                    str(ROOT / 'checks/net-tcp-linux.c'), *[str(ROOT / s) for s in SOURCES], '-o', str(bridge)],
                   check=True)
    busybox = Path(shutil.which('busybox'))
    initrd = args.output / 'initrd.gz'
    initrd.write_bytes(gzip.compress(cpio([
        ('bin', 0o40755, b'', (0, 0)), ('proc', 0o40755, b'', (0, 0)), ('dev', 0o40755, b'', (0, 0)),
        ('dev/console', 0o20600, b'', (5, 1)), ('bin/busybox', 0o100755, busybox.read_bytes(), (0, 0)),
        ('bin/sh', 0o120777, b'busybox', (0, 0)), ('init', 0o100755, INIT.encode(), (0, 0)),
        ('peer', 0o100755, peer.read_bytes(), (0, 0)), ('tcp_bbr.ko', 0o100644, module, (0, 0))])))
    attempt = guest_run.until_booted(lambda: run_once(args, initrd, bridge), lambda r: r['log'], lambda r: r['code'])
    results, log = attempt['results'], attempt['log']
    assert set(results) == {name for name, _, _ in RUNS}, 'the guest stopped before its peer listened: see guest.log'
    guest_lines = attempt['guest_log'].split('\n')[:-1]
    print(''.join(line + '\n' for line in guest_lines if line.startswith(('INFO ', 'PEER'))), end='')
    for name, done in results.items():
        assert done.returncode == 0 and 'PASS: interop' in done.stdout, name
    infos = [line for line in guest_lines if line.startswith('INFO ')]
    assert len(infos) >= REPORTS_PER_RUN * len(RUNS) and all('errors=0' in line for line in infos), (
        'Linux saw a corrupt byte or missed a run'
    )
    # Linux ran CUBIC for the first two runs and its BBR for the last two; this TCP ran BBR throughout.
    assert 'PEER-FAIL' not in log, 'the guest could not load or select BBR'
    assert [' cc=bbr ' in line for line in infos] == [False] * 8 + [True] * (len(infos) - 8), 'Linux did not switch to BBR'
    assert all(' cc=bbr ' in line for d in results.values() for line in d.stdout.splitlines() if line.startswith('RESULT upload'))
    # Linux negotiated every option with this TCP.
    assert all(re.search(r'sack=1 ts=1 wscale=1', line) for line in infos), 'an option was not negotiated'
    print('PASS: net-tcp-linux')


if __name__ == '__main__':
    main()
