#!/usr/bin/env python3
"""A card's boot bundle and its files, from ordinary files (docs/boot-slots.md, docs/designs/card-boot.md).

A card boots the image in its newest valid slot, and the image reads its configuration, firmware and inputs as files
from the card's FAT32 partition. `prepare` freezes the boot side for one card: the runtime and application area extents of
an OS image, the stage-2 monitor package, the slot plan, checked against the card's full backup (tools/card-boot.py).
`files` writes the file side into a mounted partition directory or a card image. `install` packs a slot plan and the card's
files into the one input of apps/card-install, which installs them on a card that stays in a board from a bench run. No
command opens a block device.
"""
import importlib.util
import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import sys
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
BUNDLE = 'sunstone-card-boot-bundle-v2'
# The radio's files on the volume (apps/os reads them at radio start): the profile, and the firmware images under the
# names of the image's catalogue (drivers/net/aic8800_firmware.c).
FIRMWARE_DIRECTORY = 'sunstone/firmware'
RADIO_PROFILE = FIRMWARE_DIRECTORY + '/radio-profile.bin'


def require(ok, message):
    if not ok:
        raise ValueError(message)


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


memory_layout = module('card_memory_layout', 'tools/memory_layout.py')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def metadata(raw):
    """Reject ambiguous JSON before binding its exact bytes."""
    def unique(items):
        result = {}
        for key, value in items:
            require(key not in result, 'Duplicate metadata field: ' + key)
            result[key] = value
        return result
    return json.loads(raw, object_pairs_hook=unique)


def monitor_check(elf_bytes, binary, package):
    """Bind a flat stage-2 monitor to its initialized ELF sections."""
    from elftools.elf.elffile import ELFFile
    import io
    elf = ELFFile(io.BytesIO(elf_bytes))
    require(elf['e_type'] == 'ET_EXEC' and elf['e_machine'] == 'EM_AARCH64' and elf['e_entry'] == 0x47000000,
            'Stage 2 must be an AArch64 executable ELF.')
    symbols = elf.get_section_by_name('.symtab')
    names = {s.name for s in symbols.iter_symbols() if s['st_shndx'] != 'SHN_UNDEF'} if symbols else set()
    require({'a733_cold_image', 'a733_stage2_main', 'a733_stage2_report'} <= names,
            'Expected the cold stage-2 monitor.')
    entry = [s for s in symbols.iter_symbols() if s.name == 'a733_cold_image' and s['st_shndx'] != 'SHN_UNDEF']
    require(len(entry) == 1 and entry[0]['st_value'] == 0x47000000, 'Stage-2 entry symbol differs from its load address.')
    flat = bytearray()
    occupied = []
    for section in elf.iter_sections():
        address, size = int(section['sh_addr']), int(section['sh_size'])
        if not section['sh_flags'] & 2 or not size:
            continue
        require(0x47000000 <= address < address + size <= 0x47400000,
                'Stage-2 allocation leaves its reservation.')
        require(all(address + size <= low or high <= address for low, high in occupied),
                'Stage-2 allocations overlap.')
        occupied.append((address, address + size))
        if section['sh_type'] == 'SHT_NOBITS':
            continue
        require(section['sh_type'] == 'SHT_PROGBITS' and address + size <= 0x47008000,
                'Stage-2 initialized section exceeds its boundary.')
        end = address + size - 0x47000000
        flat.extend(bytes(max(0, end - len(flat))))
        data = section.data()
        require(len(data) == size, 'Truncated stage-2 section.')
        flat[address - 0x47000000:end] = data
    require(bytes(flat) == binary, 'Stage-2 flat binary differs from its ELF.')
    package.validate_monitor(binary)


def runtime_elf(image):
    """The ELF file, its load segments below the application image area and those inside it."""
    import io
    from elftools.elf.elffile import ELFFile
    raw = Path(image).read_bytes() if isinstance(image, (str, Path)) else bytes(image)
    elf = ELFFile(io.BytesIO(raw))
    require(elf['e_type'] == 'ET_EXEC' and elf['e_machine'] == 'EM_AARCH64' and elf['e_entry'] == 0x41000000,
            'Runtime must be an AArch64 executable at the slot entry.')
    try:
        memory_layout.app_extents(raw)
    except ValueError as error:
        require(False, str(error))
    area = memory_layout.record()['app_area']
    segments = [p for p in elf.iter_segments() if p['p_type'] == 'PT_LOAD']
    inside = [p for p in segments if area[0] <= p['p_paddr']]
    require(all(p['p_vaddr'] == p['p_paddr'] for p in inside), 'Application area segments must be identity mapped.')
    return elf, [p for p in segments if p not in inside], inside


def runtime_segments(image):
    """Validate allocated sections and return the load segments below the application image area that hold file bytes.

    Load segments can span linker gaps. The named monitor reservations have no file bytes to upload. The area's
    segments are the slot's area extents (slot_extents).
    """
    elf, loads, inside = runtime_elf(image)
    area = memory_layout.record()['app_area']
    require(any(p['p_flags'] & 1 and p['p_vaddr'] <= 0x41000000 and
                0x41000004 <= p['p_vaddr'] + p['p_filesz'] for p in loads),
            'Runtime entry has no initialized executable instruction.')
    allocated = [s for s in elf.iter_sections() if s['sh_flags'] & 2 and s['sh_size']]
    reservations = {'.result': (0x42000000, 0x42004000),
                    '.contract': (0x42004000, 0x42005000),
                    '.monitor_bss': (0x42005000, 0x421f0000),
                    '.boot_stack': (0x42005000, 0x421f0000),
                    '.os_el1_stacks': (0x42005000, 0x421f0000),
                    '.tables': (0x421f0000, 0x42200000)}
    occupied = []
    for section in allocated:
        low, high = int(section['sh_addr']), int(section['sh_addr'] + section['sh_size'])
        if section.name in reservations:
            start, end = reservations[section.name]
            valid = (section['sh_type'] == 'SHT_NOBITS' and section['sh_flags'] & 3 == 3 and
                     not section['sh_flags'] & 4 and start <= low < high <= end)
            if section.name in ('.result', '.contract'):
                valid = valid and (low, high) == (start, end)
            elif section.name == '.monitor_bss':
                valid = valid and low == start
            elif section.name == '.boot_stack':
                valid = valid and low % 4096 == 0 and high - low == 16384
            elif section.name == '.os_el1_stacks':
                valid = valid and low % 4096 == 0 and high % 4096 == 0
            elif section.name == '.tables':
                valid = valid and low == start
            require(valid, 'Invalid fixed runtime reservation: ' + section.name)
        elif any(p['p_vaddr'] <= low and high <= p['p_vaddr'] + p['p_memsz'] for p in inside):
            require(area[0] <= low < high <= area[1], 'Allocated section leaves the application image area: ' + section.name)
            continue
        else:
            require(0x41000000 <= low < high <= 0x41f00000,
                    'Allocated section overlaps reserved memory: ' + section.name)
        require(all(high <= start or end <= low for start, end in occupied),
                'Overlapping allocated runtime sections.')
        occupied.append((low, high))
        require(any(p['p_vaddr'] <= low and high <= p['p_vaddr'] + p['p_memsz'] for p in loads),
                'Allocated runtime section has no load segment: ' + section.name)
        if section['sh_type'] != 'SHT_NOBITS':
            require(any(p['p_vaddr'] <= low and high <= p['p_vaddr'] + p['p_filesz'] and
                        section['sh_offset'] - p['p_offset'] == low - p['p_vaddr'] for p in loads),
                    'Initialized runtime section has no file backing: ' + section.name)
    occupied = []
    require(loads, 'Runtime has no load segment.')
    for p in loads:
        low, high = int(p['p_vaddr']), int(p['p_vaddr'] + p['p_memsz'])
        require(0 <= p['p_filesz'] <= p['p_memsz'], 'Invalid runtime load size.')
        if high == low:
            continue
        require((0x41000000 <= low < high <= 0x41f00000) or
                (not p['p_filesz'] and 0x42000000 <= low < high <= 0x42200000),
                'Runtime load overlaps reserved memory.')
        require(not p['p_filesz'] or low + p['p_filesz'] <= 0x41f00000,
                'Initialized runtime bytes overlap reserved memory.')
        require(all(high <= start or end <= low for start, end in occupied), 'Overlapping load memory.')
        occupied.append((low, high))
    segments = [p for p in loads if p['p_filesz']]
    require(segments, 'Runtime has no initialized load segment.')
    return segments


def runs(segments):
    """Sorted (low, high) spans of the segments' file bytes, adjacent or overlapping segments joined."""
    result = []
    for low, high in sorted((int(p['p_vaddr']), int(p['p_vaddr'] + p['p_filesz'])) for p in segments):
        if result and low <= result[-1][1]:
            result[-1][1] = max(result[-1][1], high)
        else:
            result.append([low, high])
    return result


def pieces(segments, spans):
    """[(load address, bytes)] for each span, holding the file bytes of the segments in it; the gaps inside are zero."""
    result = []
    for low, high in spans:
        data = bytearray(high - low)
        for p in segments:
            start = int(p['p_vaddr'])
            if low <= start < high:
                chunk = p.data()
                require(len(chunk) == p['p_filesz'], 'Truncated load bytes.')
                data[start - low:start - low + len(chunk)] = chunk
        result.append((low, bytes(data)))
    return result


def slot_extents(image):
    """The extents a slot carries for an OS image, in header order: [{'kind', 'load', 'data'}].

    The first is the image (kind 1) from 0x41000000, which holds the entry; the other runs of runtime segments are kind 2
    and the runs of application image area segments kind 3. Only file bytes are carried: the gaps between extents and
    the bss are never written by stage 2 (the image's start-up zeroes its bss, platform/a733-smp-cached/start.S, and
    nothing else reads a gap: the one section there, .os_boot, is written by EL3 admission before it is read). Stage 2
    reads and hashes every byte of an extent, so each run is its own extent; when the runs outnumber the header's
    slots.EXTENTS, the two closest runs of one group are joined, the gap between them stored as zeros, until they fit.
    """
    slots = module('card_slots', 'tools/boot-slots.py')
    _, _, inside = runtime_elf(image)
    runtime, area = runtime_segments(image), [p for p in inside if p['p_filesz']]
    groups = [runs(runtime), runs(area)]
    while sum(map(len, groups)) > slots.EXTENTS:
        _, g, i = min((grp[i + 1][0] - grp[i][1], g, i) for g, grp in enumerate(groups) for i in range(len(grp) - 1))
        groups[g][i][1] = groups[g][i + 1][1]
        del groups[g][i + 1]
    require(len(groups[1]) <= slots.AREA_EXTENTS, 'The application area needs more extents than stage 2 admits.')
    runtime, area = pieces(runtime, groups[0]), pieces(area, groups[1])
    require(runtime[0][0] <= 0x41000000 < runtime[0][0] + len(runtime[0][1]),
            'The first runtime extent does not hold the entry.')
    return ([{'kind': slots.IMAGE if i == 0 else slots.ASSET, 'load': load, 'data': data}
             for i, (load, data) in enumerate(runtime)] +
            [{'kind': slots.AREA, 'load': load, 'data': data} for load, data in area])


def extents_sha256(extents):
    """The identity of an extent set, as the runner's boot-once record carries it: SHA-256 over each extent's kind, load
    address, length and own SHA-256, in header order. It equals no flat image's hash; compare extent sets only through it
    or extent by extent."""
    digest = hashlib.sha256()
    for e in extents:
        data = e['data'] if 'data' in e else None
        digest.update(struct.pack('<IQQ', e['kind'], e['load'], len(data) if data is not None else e['bytes']))
        digest.update(bytes.fromhex(sha(data) if data is not None else e['sha256']))
    return digest.hexdigest()


class OrdinaryCard:
    """Stream a held ordinary source and detect mutation during helper reuse."""
    def __init__(self, path, package):
        self.path = Path(os.path.abspath(path))
        self.package = package
        self.fd = self.open()
        try:
            self.before = os.fstat(self.fd)
            require(stat.S_ISREG(self.before.st_mode) and self.before.st_size > 0 and self.before.st_size % 512 == 0,
                    'Card source must be a nonempty ordinary file of whole sectors.')
            self.bytes = self.before.st_size
            self.sectors = self.bytes // 512
            self.sha256 = self.hash()
        except BaseException:
            os.close(self.fd)
            raise

    def open(self):
        directory = self.package.directory(self.path.parent)
        try:
            return os.open(self.path.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
        finally:
            os.close(directory)

    @staticmethod
    def identity(info):
        return (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns)

    def hash(self):
        digest = hashlib.sha256()
        for offset in range(0, self.bytes, 1 << 20):
            count = min(1 << 20, self.bytes - offset)
            data = os.pread(self.fd, count, offset)
            require(len(data) == count, 'Card source produced a short read.')
            digest.update(data)
        self.check()
        return digest.hexdigest()

    def check(self):
        require(self.identity(os.fstat(self.fd)) == self.identity(self.before), 'Card source changed while planning.')
        current = self.open()
        try:
            require(self.identity(os.fstat(current)) == self.identity(self.before), 'Card source path changed while planning.')
        finally:
            os.close(current)

    def read(self, first, blocks):
        require(0 <= first and 0 < blocks <= self.sectors - first, 'Card read leaves source bounds.')
        data = os.pread(self.fd, blocks * 512, first * 512)
        require(len(data) == blocks * 512, 'Card range produced a short read.')
        return data

    def close(self):
        os.close(self.fd)


def publish(staging, output):
    """Publish one complete directory without replacing any existing destination."""
    import ctypes
    for path in [p for p in staging.rglob('*') if p.is_dir()] + [staging]:
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    library = ctypes.CDLL(None, use_errno=True)
    rename = library.renameat2
    rename.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
    rename.restype = ctypes.c_int
    if rename(-100, os.fsencode(staging), -100, os.fsencode(output), 1):  # RENAME_NOREPLACE
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error), str(output))
    fd = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def card_record(card, sectors):
    """An identified SD card on SDC0 and the board target that holds it."""
    words = card.get('cid')
    target = card.get('target')
    require(set(card) == {'kind', 'host', 'cid', 'sectors', 'target'} and card['kind'] == 1 and card['host'] == 0 and
            isinstance(words, list) and len(words) == 4 and
            all(isinstance(w, int) and 0 <= w <= 0xffffffff for w in words) and card['sectors'] == sectors and
            isinstance(target, dict) and set(target) == {'port', 'sysfs'} and
            all(isinstance(v, str) and v for v in target.values()),
            'Card record must name one SD card on SDC0 with this image capacity and a board target.')
    return card


def prepare(args):
    """Freeze a verified offline bundle: the stage-2 package and the standby slot's plan; never open a device. The card
    takes the plan through apps/card-install (`card.py install`)."""
    import contextlib
    import tempfile
    package = module('card_package', 'tools/prepare-microsd-boot.py')
    slots = module('card_slots', 'tools/boot-slots.py')
    checker = module('card_link', 'tools/sunstone-image-link.py')
    # These inputs are snapshotted once. Helpers consume only the frozen copies.
    read = lambda path: package.read_regular(path, slots.LOAD_LIMIT - slots.LOAD_BASE)
    inputs = {name: read(getattr(args, name)) for name in
              ('image', 'link_check', 'stage2', 'stage2_elf', 'allocation', 'card', 'boot0')}
    boot0 = inputs['boot0']
    require(len(boot0) == package.BOOT0_BYTES and sha(boot0) == package.BOOT0_HASH, 'Pinned boot0 identity differs.')
    packer = read(args.packer) if getattr(args, 'packer', None) else None
    if packer is not None:
        require(len(packer) == package.PACKER_BYTES and sha(packer) == package.PACKER_HASH, 'Pinned packer identity differs.')
    # Failed work remains in a private hidden sibling. Only a complete bundle gets the requested name.
    output = Path(os.path.abspath(args.output))
    parent = package.directory(output.parent)
    os.close(parent)
    require(not os.path.lexists(output), 'Bundle destination already exists.')
    out = Path(tempfile.mkdtemp(prefix='.' + output.name + '.partial-', dir=output.parent))
    slots.write_new(out / 'image.elf', inputs['image'])
    linked = checker.check(out / 'image.elf')
    report = metadata(inputs['link_check'])
    require(report.get('passed') is True and all(report.get(k) == v for k, v in linked.items()),
            'Link report differs from the actual ELF checker result.')
    monitor_check(inputs['stage2_elf'], inputs['stage2'], package)
    extents = slot_extents(inputs['image'])
    counts = {}
    names = []
    for e in extents:  # runtime0.bin (the image), runtime1.bin ..., area0.bin ...
        group = 'area' if e['kind'] == slots.AREA else 'runtime'
        names.append('%s%d.bin' % (group, counts.setdefault(group, 0)))
        counts[group] += 1
    allocation, card = metadata(inputs['allocation']), metadata(inputs['card'])
    with contextlib.ExitStack() as stack:
        original = OrdinaryCard(args.backup, package)
        stack.callback(original.close)
        current = OrdinaryCard(args.card_image, package)
        stack.callback(current.close)
        slots.check_allocation(allocation, original.sectors, original.read(0, 1))
        slots.check_allocation(allocation, current.sectors, current.read(0, 1))
        card_record(card, current.sectors)
        require(allocation.get('backup') == {'bytes': original.bytes, 'sha256': original.sha256},
                'Original full backup differs from the allocation.')
        require(original.bytes == current.bytes, 'Original backup and current card capacity differ.')
        frozen = {'stage2.bin': inputs['stage2'], 'stage2.elf': inputs['stage2_elf'],
                  'link-check.json': inputs['link_check'], 'allocation.json': inputs['allocation'],
                  'card.json': inputs['card'], 'boot0.bin': boot0}
        frozen.update({name: e['data'] for name, e in zip(names, extents)})
        if packer is not None:
            frozen['packer.bin'] = packer
        for name, data in frozen.items():
            slots.write_new(out / name, data)
        monitor = {'schema': 1, 'kind': package.INPUT_KIND,
                   'monitor': {'format': package.MONITOR_FORMAT, 'path': 'stage2.bin',
                               'bytes': len(inputs['stage2']), 'sha256': sha(inputs['stage2'])}}
        slots.write_new(out / 'monitor-input.json', (json.dumps(monitor, indent=2) + '\n').encode())
        package.prepare(SimpleNamespace(input=out / 'monitor-input.json', boot0=out / 'boot0.bin',
                                        packer=out / 'packer.bin' if packer is not None else None,
                                        restore_variant=None, output=out / 'boot'))
        original.check(); current.check()
        # The slot header names the image's build ID, which stage 2 copies into the OS contract: the bytes of the
        # runtime extents at the ELF's a733_smp_build_id, which must be the ID the link check read.
        at = lambda name, e: '%s@%#x' % (out / name, e['load'])
        by = lambda kind: [at(n, e) for n, e in zip(names, extents) if e['kind'] == kind]
        slot = slots.plan(SimpleNamespace(allocation=out / 'allocation.json', card_image=current.path,
                         image=by(slots.IMAGE)[0], entry=0x41000000,
                         elf=out / 'image.elf', build_id=None, asset=by(slots.ASSET), area=by(slots.AREA),
                         container=out / 'boot.manifest.json', output=out / 'slot'))
        require(slot['build_id'] == linked['build_id'], 'The runtime extents do not hold the linked build ID.')
        original.check(); current.check()
        result = {'schema': BUNDLE, 'target': card['target'], 'card_cid': card['cid'],
                  'original_backup': {'bytes': original.bytes, 'sha256': original.sha256},
                  'current_card_image': {'bytes': current.bytes, 'sha256': current.sha256},
                  'allocation_sha256': sha(inputs['allocation']), 'image_sha256': sha(inputs['image']),
                  'stage2_sha256': sha(inputs['stage2']), 'build_id': slot['build_id'],
                  'slot': slot['slot'], 'generation': slot['generation'], 'extents': slot['extents'],
                  'files': {str(path.relative_to(out)): {'bytes': path.stat().st_size, 'sha256': sha(read(path))}
                            for path in sorted(out.rglob('*')) if path.is_file()}}
        slots.write_new(out / 'bundle.json', (json.dumps(result, indent=2) + '\n').encode())
        for path in out.rglob('*'):
            if path.is_file():
                path.chmod(0o400)
        publish(out, output)
    return result


def firmware_files(image):
    """The radio firmware of an OS image as card files, {path: bytes}: the four images of the set whose hashes the
    image's catalogue carries, each checked against that catalogue (tools/radio_scan_prepare.py firmware_files) and
    stored under its catalogue name in FIRMWARE_DIRECTORY."""
    scan = module('card_radio', 'tools/radio_scan_prepare.py')
    return {FIRMWARE_DIRECTORY + '/' + name: data for _, name, data in scan.firmware_files(image=image)}


def card_files(image=None, radio_profile=None, files=()):
    """The files of a card, {path relative to the volume root: bytes}.

    image: the OS image's bytes; adds its radio firmware. radio_profile: the radio profile's bytes; adds RADIO_PROFILE.
    files: (card path, bytes) pairs for everything else, such as an application's inputs under its own directory. Two
    sources may not name one path; FAT names compare without case."""
    result = {}
    def add(path, data):
        require(path.lower() not in {name.lower() for name in result}, 'Two card files name ' + path)
        result[path] = data
    for path, data in (firmware_files(image) if image is not None else {}).items():
        add(path, data)
    if radio_profile is not None:
        add(RADIO_PROFILE, radio_profile)
    for path, data in files:
        add(path, data)
    require(result, 'No card file was named.')
    return result


def write_files(target, files):
    """Write card_files() output to a mounted partition directory or a card image file (tools/sunstone_card.py, which
    also writes the Wi-Fi credential and SSH key files of `sunstone.py card init`)."""
    sys.path.insert(0, str(ROOT / 'tools'))
    try:
        import sunstone_card
    finally:
        sys.path.pop(0)
    sunstone_card.write_files(Path(target), files)


# apps/card-install's input (its main.c gives the format): records of a 512-byte header and sector-padded data.
INSTALL_MAGIC = b'SSINST02'  # Earlier installers ignore the boot allocation unit.
INSTALL_BOOT, INSTALL_FILE, INSTALL_TRIAL = 1, 2, 4  # 3 reports the separately supplied Wi-Fi network.
# The boot targets and their header sectors (include/a733_card_layout.h).
SLOT_TARGETS = {'A': 0, 'B': 1}
MONITOR_TARGET = 2
MONITOR_HEADER = 32800
# The board's private settings: Wi-Fi credentials, Bluetooth bonds and the SSH identity. They never pass through a file on
# the host (`tools/sunstone.py card init` and the board's own commands write them), so no install input carries them.
PRIVATE = ('sunstone/wifi', 'sunstone/bt', 'sunstone/ssh')


def pad(data):
    return data + bytes(-len(data) % 512)


def install_input(files=None, plan=None, card_image=None):
    """apps/card-install's input and a summary [(what, bytes, sha256)].

    files: {card path: bytes} (card_files). plan: a tools/boot-slots.py plan directory; card_image: the card image it was
    planned against, which gives what the plan found at each target's header and payload sectors. The plan's slot payload
    and header become one slot record, and its monitor package one monitor record (its first sector, the TOC1 header,
    written last). The plan's boot0 write is not carried: sector 16 holds the first stage with the gate that returns a
    failed card boot to FEL, which only an approved storage_boot_area run replaces (tools/storage_bounds.py)."""
    out, summary = bytearray(), []
    for path, data in sorted((files or {}).items()):
        name = '/' + path.strip('/')
        require(not any(name.lower().startswith('/' + p + '/') or name.lower() == '/' + p for p in PRIVATE),
                name + ' is a private setting of the board; it is not installed from a host file.')
        encoded = name.encode()
        require(len(encoded) <= 255 and b'\0' not in encoded and '//' not in name and not name.endswith('/'), 'Invalid card path ' + name)
        head = INSTALL_MAGIC + struct.pack('<IIQI4x', INSTALL_FILE, 0, len(data), len(encoded)) + hashlib.sha256(data).digest() + encoded
        out += head.ljust(512, b'\0') + pad(data)
        summary.append((name, len(data), sha(data)))
    if plan is not None:
        require(card_image is not None, 'A plan is installed against the card image it was planned on (--card-image).')
        plan = Path(plan)
        record = metadata((plan / 'plan.json').read_bytes())
        unit = record.get('allocation_unit_sectors')
        slots = module('install_slots', 'tools/boot-slots.py')
        headers = slots.header_sectors(unit)
        target_headers = (headers['A'], headers['B'], MONITOR_HEADER)
        writes, previous = {}, {}
        with open(card_image, 'rb') as card:
            def found(first, count):
                card.seek(first * 512)
                data = card.read(count * 512)
                return data + bytes(count * 512 - len(data))
            for w in record['writes']:
                data = (plan / w['file']).read_bytes()
                require(len(data) == w['sectors'] * 512 and sha(data) == w['sha256'], 'Plan file %s differs from its plan.' % w['file'])
                before = found(w['first_sector'], w['sectors'])
                require(sha(before) == w['previous_sha256'],
                        'The card image is not the one the plan was made on (%s).' % w['name'])
                require(w['name'] not in writes, 'The plan writes %s twice.' % w['name'])
                # Bind every record to the bytes just checked, even if the working image changes later.
                if w['name'] == 'monitor-package':
                    previous['monitor'] = hashlib.sha256(memoryview(before)[512:]).digest(), hashlib.sha256(before[:512]).digest()
                else:
                    previous[w['name']] = bytes.fromhex(w['previous_sha256'])
                writes[w['name']] = (w['first_sector'], data)
            require(set(writes) <= {'payload', 'header', 'boot0', 'monitor-package'}, 'Unknown plan writes: %s' % sorted(writes))
            boot = []
            fallback = b''
            if 'fallback' in record:
                require(not files and set(writes) == {'payload', 'header'}, 'Stage a trial slot alone.')
            if 'payload' in writes or 'header' in writes:
                require('payload' in writes and 'header' in writes, 'A slot plan writes its payload and its header.')
                target = SLOT_TARGETS[record['slot']]
                (first, payload), (at, header) = writes['payload'], writes['header']
                require(at == target_headers[target] and len(header) == 512, 'The slot header is not at slot %s\'s header sector.' % record['slot'])
                count = record['card_sectors']
                state, candidate = slots.check_header(header, record['slot'], count, unit=unit, trials=True)
                if 'fallback' in record:
                    require(state == 'pending' and candidate['generation'] == record['generation'],
                            'A trial requires a pending slot of the planned generation.')
                    require(os.fstat(card.fileno()).st_size == count * 512, 'Card image size differs from the trial plan.')
                    peer = slots.fallback_binding(card.fileno(), count, unit, 'AB'[target ^ 1])
                    require(peer == record['fallback'] and peer['generation'] < candidate['generation'],
                            'The trial requires the older fallback from the plan.')
                    fallback = bytes.fromhex(peer['header_sha256'])
                    for e in candidate['extents']:
                        start = (e['first_sector'] - first) * 512
                        end = start + e['bytes']
                        require(0 <= start < end <= len(payload) and sha(memoryview(payload)[start:end]) == e['sha256'],
                                'Trial payload differs from its slot header.')
                else:
                    require(state == 'valid', 'An ordinary install requires a valid, non-pending slot.')
                boot.append((('trial ' if fallback else 'slot ') + record['slot'], target, first, payload, header))
            if 'monitor-package' in writes:
                at, package = writes['monitor-package']
                require(at == MONITOR_HEADER and len(package) >= 1024, 'The monitor package does not start at sector 32800.')
                slots.check_monitor(package, unit)
                boot.append(('monitor', MONITOR_TARGET, at + 1, package[512:], package[:512]))
            elif unit == slots.WIDE_UNIT:
                slots.check_monitor(found(MONITOR_HEADER, 3), unit)
            for what, target, first, payload, header in boot:
                sectors = len(payload) // 512
                old_payload, old_header = (previous['monitor'] if target == MONITOR_TARGET
                                           else (previous['payload'], previous['header']))
                kind = INSTALL_TRIAL if fallback else INSTALL_BOOT
                head = (INSTALL_MAGIC + struct.pack('<IIQQQ', kind, target, len(payload) + 512, first, sectors) +
                        hashlib.sha256(payload).digest() + old_payload +
                        hashlib.sha256(header).digest() + old_header +
                        struct.pack('<I', unit) + fallback)
                out += head.ljust(512, b'\0') + payload + header
                summary.append((what, len(payload) + 512, sha(payload + header)))
    require(out, 'Nothing to install.')
    # MAX_RECORDS in apps/card-install/main.c excludes the separate Wi-Fi record.
    require(len(summary) <= 16, 'The installer accepts up to 16 records including the slot and monitor.')
    return bytes(out), summary


def main(argv=None):
    import argparse
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    files = sub.add_parser('files', help='write firmware, configuration and input files into a card\'s FAT32 partition')
    files.add_argument('target', type=Path, help='the mounted partition directory, or a card image file (needs mtools)')
    install = sub.add_parser('install', help='pack a slot plan and card files into the input of apps/card-install')
    install.add_argument('--output', type=Path, required=True, help='the input file to write (the run\'s --input install=FILE)')
    install.add_argument('--plan', type=Path, help='a tools/boot-slots.py plan directory (a card bundle\'s slot/)')
    install.add_argument('--card-image', type=Path, help='the card image the plan was made on')
    for each in (files, install):
        each.add_argument('--firmware-for', type=Path, metavar='ELF',
                          help='the radio firmware that this OS image\'s catalogue names, to /' + FIRMWARE_DIRECTORY)
        each.add_argument('--radio-profile', type=Path, metavar='FILE', help='this radio profile, to /' + RADIO_PROFILE)
        each.add_argument('--file', action='append', default=[], metavar='CARD_PATH=FILE',
                          help='FILE to CARD_PATH, relative to the volume root (for example all-services/config.bin)')
    args = parser.parse_args(argv)
    try:
        named = []
        for value in args.file:
            path, separator, source = value.partition('=')
            require(separator and path and source, '--file takes CARD_PATH=FILE: ' + value)
            named.append((path.strip('/'), Path(source).read_bytes()))
        named_any = args.firmware_for or args.radio_profile or named
        result = card_files(args.firmware_for.read_bytes() if args.firmware_for else None,
                            args.radio_profile.read_bytes() if args.radio_profile else None, named) \
            if args.command == 'files' or named_any else {}
        if args.command == 'files':
            write_files(args.target, result)
            summary = [('/' + path, len(data), sha(data)) for path, data in sorted(result.items())]
        else:
            data, summary = install_input(result, args.plan, args.card_image)
            require(not os.path.lexists(args.output), 'The output exists: %s' % args.output)
            args.output.write_bytes(data)
    except (ValueError, OSError, KeyError) as error:
        parser.exit(1, 'card: %s\n' % error)
    # Sizes and digests only: a file's contents, such as a peer's address, are not printed.
    for what, size, digest in summary:
        print('%s  %9d  %s' % (digest, size, what))
    return 0


if __name__ == '__main__':
    sys.exit(main())
