#!/usr/bin/env python3
"""Exercise tools/sunstone_card.py with an isolated Wi-Fi profile and synthetic card."""
import argparse
import base64
import importlib
import os
from pathlib import Path
import secrets
import shutil
import struct
import subprocess
import sys
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import sunstone_card as card

CHECK_INPUTS = ['tools/sunstone_card.py', 'tools/wifi-credential.py', 'tools/storage_bounds.py']
GATE_RUNS = [['--output', '{output}']]


def public_line():
    blob = b'\0\0\0\x0bssh-ed25519\0\0\0\x20' + secrets.token_bytes(32)
    return b'ssh-ed25519 ' + base64.b64encode(blob) + b'\n'


def exercise(work):
    wifi = importlib.import_module('wifi-credential')
    config = work / 'config'
    os.environ[wifi.CONFIG_ENVIRONMENT] = str(config)
    profile = 'network'
    wifi.store(profile, secrets.token_hex(8), secrets.token_hex(12), True, config)
    expected = wifi.board_record(wifi.load(profile, config)) + struct.pack('<i', 0)
    pub = work / 'test.pub'
    line = public_line()
    pub.write_bytes(line.rstrip() + b' user comment\n')
    mounted = work / 'card'
    mounted.mkdir()
    command = argparse.ArgumentParser()
    card.add_parser(command.add_subparsers(required=True))

    def initialize(target, *extra):
        args = command.parse_args(['card', 'init', str(target), '--key', str(pub), *extra])
        args.action(args)

    try:
        initialize(mounted, '--name', 'x/y')
    except ValueError:
        pass
    else:
        raise AssertionError('Invalid board name accepted')
    assert not list(mounted.iterdir())
    try:
        initialize(mounted, '--wifi', '')
    except wifi.CredentialError:
        pass
    else:
        raise AssertionError('Empty Wi-Fi profile accepted')
    assert not list(mounted.iterdir())
    saved = public_line()
    ssh = mounted / 'sunstone' / 'ssh'
    ssh.mkdir(parents=True)
    (ssh / 'authorized_keys').write_bytes(saved.rstrip())
    (ssh / 'host_key').write_bytes(b'existing')
    initialize(mounted, '--name', 'lab-board')
    assert not list((mounted / 'sunstone' / 'wifi').iterdir())
    assert (mounted / 'sunstone' / 'name').read_bytes() == b'lab-board\n'
    assert (ssh / 'authorized_keys').read_bytes() == saved + line
    initialize(mounted, '--wifi', profile)
    network = mounted / 'sunstone' / 'wifi' / profile
    assert network.read_bytes() == expected
    # A later key-only setup must preserve the priority set by the board.
    prioritized = expected[:-4] + struct.pack('<i', 7)
    network.write_bytes(prioritized)
    initialize(mounted)
    assert network.read_bytes() == prioritized
    assert (ssh / 'authorized_keys').read_bytes() == saved + line
    assert (ssh / 'host_key').read_bytes() == b'existing'
    with patch.object(os, 'replace', side_effect=OSError('injected')):
        try:
            card.MountedCard(mounted).publish('wifi/' + profile, b'partial')
        except OSError:
            pass
        else:
            raise AssertionError('Expected failed publication')
    assert list(network.parent.iterdir()) == [network]
    assert network.read_bytes() == prioritized
    (ssh / 'authorized_keys').rename(ssh / 'old')
    (ssh / 'authorized_keys').symlink_to(pub)
    try:
        initialize(mounted)
    except OSError:
        pass
    else:
        raise AssertionError('Followed a symbolic link in the card directory')
    pub.write_bytes(b'invalid')
    try:
        initialize(mounted)
    except ValueError:
        pass
    else:
        raise AssertionError('Invalid SSH key accepted')
    pub.write_bytes(line)
    print('PASS mounted card init, record layout, key merge, retries and failed publication')
    if not (shutil.which('mcopy') and shutil.which('mkfs.fat')):
        print('Image case requires mtools and mkfs.fat.')
        return

    # One MBR partition at sector 2048, sufficiently large for FAT32 with one sector per cluster.
    start, sectors = 2048, 81920
    img = work / 'disk.img'
    mbr = bytearray(512)
    mbr[450] = 0x0c
    struct.pack_into('<II', mbr, 454, start, sectors)
    mbr[510:] = b'\x55\xaa'
    with img.open('wb') as disk:
        disk.write(mbr)
        disk.seek((start + sectors) * 512 - 1)
        disk.write(b'\0')
    subprocess.run(['mkfs.fat', '-F32', '--offset', str(start), str(img)], check=True, stdout=subprocess.DEVNULL)
    initialize(img, '--name', 'bench', '--wifi', profile)
    initialize(img)
    with img.open('rb') as disk:
        assert disk.read(512) == mbr
    address = str(img) + '@@' + str(start * 512)
    for path, data in [('name', b'bench\n'), ('ssh/authorized_keys', line), ('wifi/' + profile, expected)]:
        read = subprocess.check_output(['mtype', '-i', address, '::/sunstone/' + path])
        if read != data:
            raise AssertionError('File in the card image differs')
    print('PASS partitioned FAT32 card image and repeat initialization')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    output = parser.parse_args().output
    output.mkdir(parents=True, exist_ok=True)
    exercise(output)
