#!/usr/bin/env python3
"""Check the network task on the host (docs/network-task.md): unit tests of reordering, the shared-ring protocol and
the task with a scripted device, under AddressSanitizer and ThreadSanitizer; then the simulation of the task with lwIP
on a model of the Wi-Fi chip.

The simulation's claims: setup by DHCP, DNS and ARP works and an idle task does not wake; every byte arrives intact;
at Q = 16 the cap is what leaves the chip's releases short, and at Q = 64 it is not; and the driver's reordering
removes the SACKs that frames resent on the air would otherwise cause. lwIP is built from its pinned source."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--sources', '{cache}/sources', '--output', '{output}']]
CHECK_INPUTS = ['network/net.c', 'network/net.h', 'network/net_internal.h', 'network/net_lwip.c', 'network/lwip',
                'network/sntp.c', 'network/sntp.h', 'runtime/wallclock.c', 'include/wallclock.h', 'include/sunstone_time.h',
                'network/sockring.c', 'network/sockring.h', 'network/reorder.c', 'network/reorder.h', 'network/tcp',
                'checks/net-task.c', 'checks/net-task-sim.c', 'patches/lwip-ip4.c.patch', 'patches/lwip-ip4_frag.c.patch',
                'patches/lwip-dns.c.patch', 'patches/lwip-dhcp.c.patch', 'patches/lwip-ethernet.c.patch',
                'patches/lwip-netif.c.patch', 'patches/lwip-pbuf.c.patch', 'patches/lwip-raw.c.patch',
                'patches/lwip-udp.c.patch', 'patches/lwip-igmp.c.patch', 'patches/lwip-mdns.c.patch',
                'patches/lwip-mdns_domain.c.patch', 'patches/lwip-mdns_out.c.patch', 'patches/lwip-mdns_priv.h.patch', 'include/sunstone_stack_callbacks.h', 'sources.lock.json', 'apps/os/ssh-control.c',
                'apps/os/ssh-control.h', 'checks/ssh-control.c', 'include/sunstone_net.h']
SOURCES = ['network/net.c', 'network/net_lwip.c', 'network/sntp.c', 'runtime/wallclock.c', 'network/sockring.c', 'network/reorder.c', 'network/tcp/tcp.c',
           'network/tcp/tcp_in.c', 'network/tcp/tcp_out.c', 'network/tcp/tcp_loss.c', 'network/tcp/tcp_cc.c',
           'network/tcp/tcp_rate.c', 'network/tcp/tcp_bbr.c']
LWIP = ['core/init.c', 'core/def.c', 'core/dns.c', 'core/inet_chksum.c', 'core/ip.c', 'core/mem.c', 'core/memp.c',
        'core/netif.c', 'core/pbuf.c', 'core/raw.c', 'core/udp.c', 'core/ipv4/dhcp.c', 'core/ipv4/etharp.c',
        'core/ipv4/icmp.c', 'core/ipv4/ip4.c', 'core/ipv4/ip4_addr.c', 'core/ipv4/ip4_frag.c', 'core/ipv4/igmp.c', 'netif/ethernet.c',
        'apps/mdns/mdns.c', 'apps/mdns/mdns_out.c', 'apps/mdns/mdns_domain.c']


def run(command, log):
    result = subprocess.run(command, capture_output=True, text=True, env={**harness.environment(), **harness.SANITIZER_ENV})
    log.write_text(result.stdout + result.stderr)
    print(result.stdout + result.stderr, end='')
    result.check_returncode()
    return result.stdout


def shares(out):
    """The unused release capacity by cause, in percent."""
    line = re.search(r'release capacity unused, by cause:(.*)', out).group(1)
    return {name.strip(): float(value) for name, value in re.findall(r"([A-Za-z' ]+) ([\d.]+)%;", line)}


def sack_per_resend(out):
    return float(re.search(r'ACKs with SACK blocks \(([\d.]+) per resend\)', out).group(1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sources', type=Path, required=True, help='the fetched sources (tools/fetch-sources.py)')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    lock = json.loads((ROOT / 'sources.lock.json').read_text())['lwip']
    lwip = args.sources / lock['directory'] / 'src'
    assert (lwip / 'core/init.c').exists(), f'lwIP is not fetched: python3 tools/fetch-sources.py lwip ({lwip})'
    port_headers = args.output / 'lwip-port'
    mdns_header = Path('lwip/apps/mdns_priv.h')
    (port_headers / mdns_header).parent.mkdir(parents=True, exist_ok=True)
    run(['patch', '--fuzz=0', '--reject-file=-', '--output', str(port_headers / mdns_header),
         str(lwip / 'include' / mdns_header), str(ROOT / 'patches/lwip-mdns_priv.h.patch')],
        args.output / 'patch-mdns_priv.h.log')
    include = ['-I', str(port_headers), '-I', str(ROOT / 'include'), '-I', str(ROOT / 'network/lwip'), '-I', str(lwip / 'include')]
    sources = [str(ROOT / s) for s in SOURCES]
    for name in LWIP:
        source = lwip / name
        patch = ROOT / 'patches' / ('lwip-' + source.name + '.patch')
        if patch.exists():
            generated = args.output / ('lwip-' + source.name)
            run(['patch', '--fuzz=0', '--reject-file=-', '--output', str(generated), str(source), str(patch)],
                args.output / ('patch-' + source.name + '.log'))
            source = generated
        sources.append(str(source))
    # The wall clock reads a modeled counter (runtime/wallclock.c); without servers the time client never reads it.
    flags = ['-std=c11', '-g', '-Wall', '-Wextra', '-Werror', '-DSUNSTONE_WALLCLOCK_MODEL', *include]
    lwip_flags = ['-Wno-error']  # lwIP's own warnings are not this repository's.

    def build(name, source, extra):
        binary = args.output / name
        run([str(harness.CLANG), *flags, *extra, str(ROOT / source), *sources, *lwip_flags, '-lpthread', '-o',
             str(binary)], args.output / f'build-{name}.log')
        return str(binary)

    control = args.output / 'ssh-control'
    run([str(harness.CLANG), '-std=c11', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
         '-I', str(ROOT / 'checks/deadline-host'), '-I', str(ROOT / 'include'), '-I', str(ROOT / 'network/ssh'),
         str(ROOT / 'apps/os/ssh-control.c'), str(ROOT / 'checks/ssh-control.c'), '-o', str(control)],
        args.output / 'build-ssh-control.log')
    run([str(control)], args.output / 'ssh-control.log')

    for name, extra in (('net-task-asan', ['-O1', *harness.SANITIZE]), ('net-task-tsan', ['-O1', '-fsanitize=thread'])):
        out = run([build(name, 'checks/net-task.c', extra)], args.output / f'{name}.log')
        assert 'PASS: all' in out and 'FAIL' not in out, name

    asan = build('net-task-sim-asan', 'checks/net-task-sim.c', ['-O1', *harness.SANITIZE])
    for name, extra in (('asan-upload', ['--q', '16']), ('asan-download', ['--download', '--resend', '0.05'])):
        out = run([asan, '--seconds', '2', *extra], args.output / f'sim-{name}.log')
        assert 'verified' in out, name

    sim = build('net-task-sim', 'checks/net-task-sim.c', ['-O2'])
    results = {}
    for name, extra in (('upload-q16', ['--q', '16']), ('upload-q64', ['--q', '64']), ('upload-no-cap', ['--q', '125']),
                        ('upload-q64-no-confirm', ['--q', '64', '--no-confirm']),
                        ('download', ['--download']), ('download-resend', ['--download', '--resend', '0.01']),
                        ('download-resend-no-reorder', ['--download', '--resend', '0.01', '--no-reorder'])):
        out = run([sim, *extra], args.output / f'sim-{name}.log')
        assert 'verified' in out, name
        assert ', 0 passes in 2 s idle' in out, (name, 'the idle task woke')
        results[name] = out
    q16, q64 = shares(results['upload-q16']), shares(results['upload-q64'])
    assert max(q16, key=q16.get) == 'at Q', ('at Q = 16 the cap does not bind', q16)
    assert 'at Q' not in q64, ('at Q = 64 the cap still binds', q64)
    held, plain = sack_per_resend(results['download-resend']), sack_per_resend(results['download-resend-no-reorder'])
    assert held * 10 < plain, ('reordering did not remove the SACKs of resent frames', held, plain)
    print('PASS: net-task')


if __name__ == '__main__':
    main()
