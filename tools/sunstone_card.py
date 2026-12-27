"""Write files to a card's FAT32 data partition, mounted or in a card image; `card init` writes /sunstone."""
import base64
import fcntl
import importlib
import os
from pathlib import Path
import re
import secrets
import stat
import subprocess

from storage_bounds import partition_extent


SSH_KEYS = 'ssh/authorized_keys'


def public_configuration(public_key_path, name=None):
    """The optional board name and public key to add to authorized_keys."""
    files = {}
    if name is not None:
        if not re.fullmatch(r'[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?', name):
            raise ValueError('The board name must be a DNS host label of 1 to 63 characters.')
        files['name'] = name.encode('ascii') + b'\n'

    lines = Path(public_key_path).read_bytes().strip().splitlines()
    fields = lines[0].split() if len(lines) == 1 else []
    header = b'\0\0\0\x0bssh-ed25519\0\0\0\x20'
    if len(fields) < 2 or fields[0] != b'ssh-ed25519':
        raise ValueError('Expected one OpenSSH Ed25519 public key.')
    blob = base64.b64decode(fields[1], validate=True)
    if len(blob) != len(header) + 32 or not blob.startswith(header):
        raise ValueError('Invalid OpenSSH Ed25519 public key.')
    files[SSH_KEYS] = b'ssh-ed25519 ' + base64.b64encode(blob) + b'\n'
    return files


def configuration(profile, public_key_path, name=None):
    files = public_configuration(public_key_path, name)
    if profile is None:
        return files
    wifi = importlib.import_module('wifi-credential')
    wifi.check_name(profile)
    if profile.endswith('.'):
        raise ValueError('A FAT filename cannot end with a dot.')
    files['wifi/' + profile] = wifi.card_file(wifi.load(profile))
    return files


def add_key(existing, key):
    fields = key.split()
    if any(line.split()[:2] == fields for line in existing.splitlines()):
        return existing
    return existing + (b'\n' if existing and not existing.endswith(b'\n') else b'') + key


def fsync_directory(path):
    fd = os.open(path, os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


CONFIGURATION = ('sunstone', 'sunstone/wifi', 'sunstone/ssh', 'sunstone/bt')


def components(path):
    """The directory names and the file name of a path relative to the volume root."""
    parts = path.split('/')
    if not path or any(part in ('', '.', '..') or '\\' in part or ':' in part for part in parts):
        raise ValueError('A card file path is relative to the volume root, with plain names: ' + path)
    return parts


class MountedCard:
    """A mounted partition directory. Paths are relative to `root` under it, the volume root unless named."""
    def __init__(self, target, root='sunstone'):
        self.target, self.root = target, target / root

    def mkdirs(self, directories=CONFIGURATION):
        for relative in directories:
            directory = self.target
            for part in components(relative):
                directory = directory / part
                if directory.is_symlink():
                    raise ValueError('Card directory is a symbolic link.')
                directory.mkdir(exist_ok=True)
                fsync_directory(directory.parent)

    def keys(self):
        try:
            fd = os.open(self.root / SSH_KEYS, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        except FileNotFoundError:
            return b''
        with os.fdopen(fd, 'rb') as stream:
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                raise ValueError('authorized_keys must be a regular file.')
            return stream.read()

    def publish(self, relative, data):
        path = self.root / relative
        tmp = path.with_name('.init-' + secrets.token_hex(8))
        fd = os.open(tmp, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        try:
            with os.fdopen(fd, 'wb') as stream:
                stream.write(data)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(tmp, path)
            fsync_directory(path.parent)
        finally:
            tmp.unlink(missing_ok=True)


class ImageCard:
    """Let mtools edit the FAT directory and stream each file over a pipe. Paths are relative to `root`."""
    def __init__(self, target, root='sunstone'):
        self.prefix = '::/' + (root + '/' if root else '')
        with target.open('rb') as image:
            size = os.fstat(image.fileno()).st_size
            header = image.read(512)
            if len(header) != 512:
                raise ValueError('Card image is shorter than its boot sector.')
            start, end = 0, size // 512
            if header[82:90] != b'FAT32   ':
                start, end = partition_extent(header)
                image.seek(start * 512)
                header = image.read(512)
            if (len(header) != 512 or header[510:] != b'\x55\xaa' or
                    header[11:13] != b'\x00\x02' or header[17:19] != b'\x00\x00' or
                    header[22:24] != b'\x00\x00' or
                    not 0 < int.from_bytes(header[32:36], 'little') <= end - start or end * 512 > size):
                raise ValueError('Card image does not contain a bounded FAT32 data volume.')
        self.image = str(target.absolute()) + f'@@{start * 512}'

    def run(self, program, *args, data=b''):
        try:
            result = subprocess.run([program, '-i', self.image, *args], input=data,
                                    capture_output=True, check=False)
        except FileNotFoundError:
            raise ValueError('Install mtools to initialize a card image.') from None
        if result.returncode:
            raise ValueError(f'{program} could not update the FAT32 image.')
        return result.stdout

    def children(self, directory):
        rows = self.run('mdir', '-a', '-b', directory).splitlines()
        return {row.rstrip(b'/').rsplit(b'/', 1)[-1].lower(): row.endswith(b'/') for row in rows}

    def mkdirs(self, directories=CONFIGURATION):
        for relative in directories:
            parent = '::/'
            for part in components(relative):
                existing = self.children(parent)
                if part.lower().encode() not in existing:
                    self.run('mmd', parent + part)
                elif not existing[part.lower().encode()]:
                    raise ValueError('A regular file occupies a card directory.')
                parent += part + '/'

    def keys(self):
        if b'authorized_keys' not in self.children('::/sunstone/ssh/'):
            return b''
        return self.run('mcopy', '::/sunstone/' + SSH_KEYS, '-')

    def publish(self, relative, data):
        path = self.prefix + relative
        parent, name = path.rsplit('/', 1)
        if self.children(parent + '/').get(name.lower().encode()):
            raise ValueError('A directory occupies a card configuration file.')
        tmp = parent + '/.init-' + secrets.token_hex(8)
        try:
            self.run('mcopy', '-', tmp, data=data)
            self.run('mren', '-D', 'o', tmp, path)
        except ValueError:
            if tmp.rsplit('/', 1)[1].encode() in self.children(parent + '/'):
                self.run('mdel', tmp)
            raise


def open_card(target, root='sunstone'):
    if target.is_dir():
        return MountedCard(target, root)
    if target.is_file():
        return ImageCard(target, root)
    raise ValueError('Choose a mounted partition directory or a regular card image.')


def write_files(target, files):
    """Write files, {path relative to the volume root: bytes}, to a mounted partition directory or a card image,
    creating their directories. Each file replaces an earlier one of its name; nothing else on the volume changes."""
    for path in files:
        components(path)
    card = open_card(target, '')
    fd = os.open(target, os.O_RDONLY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        card.mkdirs(sorted({path.rsplit('/', 1)[0] for path in files if '/' in path}))
        for path, data in files.items():
            card.publish(path, data)
        if isinstance(card, ImageCard):
            os.fsync(fd)
    finally:
        os.close(fd)


def init(args):
    files = configuration(args.wifi, args.key, args.name)
    target = args.target
    card = open_card(target)
    # Serialize edits to the authorized_keys list across simultaneous card init commands.
    fd = os.open(target, os.O_RDONLY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        card.mkdirs()
        keys = card.keys()
        files[SSH_KEYS] = add_key(keys, files[SSH_KEYS])
        for path, data in files.items():
            if path != SSH_KEYS or data != keys:
                card.publish(path, data)
        if isinstance(card, ImageCard):
            os.fsync(fd)
    finally:
        os.close(fd)


def add_parser(commands):
    card = commands.add_parser('card', help='configure a SunstoneOS card')
    sub = card.add_subparsers(required=True)
    setup = sub.add_parser('init', help='write configuration to a mounted data partition or FAT32 image')
    setup.add_argument('target', type=Path, help='mounted data partition directory or regular card image')
    setup.add_argument('--wifi', metavar='NAME', help='add a saved Wi-Fi profile (default: leave profiles alone)')
    setup.add_argument('--key', required=True, type=Path, metavar='PUB', help='OpenSSH Ed25519 public key')
    setup.add_argument('--name', metavar='NAME', help='board DNS host label')
    setup.set_defaults(action=init)
