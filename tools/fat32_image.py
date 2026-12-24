"""A disk image with one FAT32 volume, built in memory: the bench volume of an OS run (docs/board-runner.md, "The bench
volume"). Nothing here touches the disk; the caller decides what to write or upload.

The image is a disk as the OS finds one on the card: a master boot record whose one partition entry (type 0x0c) holds a
FAT32 volume. The OS mounts it with the code it mounts the card with (drivers/storage/fat32_rw.c fwr_probe and
mount_transaction, drivers/storage/fat32_ro.c fat32_mount), which requires:
- 512-byte sectors, and an MBR with exactly one FAT32 partition entry (type 0x0b or 0x0c);
- sectors per cluster a power of two up to 128, at least 2 reserved sectors, one or two FATs, the FAT12/16 fields and
  the filesystem version zero;
- at least 65,525 clusters: a volume with fewer is FAT12 or FAT16 by its cluster count (Microsoft FAT specification,
  "FAT type determination"), and both drivers refuse it;
- FAT entry 0 carrying the media byte and entry 1 an end-of-chain mark with the clean bit (bit 27) set; without that
  bit the writer runs its recovery first;
- an FSInfo sector with its three signatures: the file-create path needs its free count and next-free hint.

Layout choices, each for a stated reason:
- The partition starts at sector 1. Nothing addresses this disk but the OS's RAM block backend, so no alignment is
  needed, and the bytes to upload then form one range from byte 0.
- One FAT. A second copy guards against a bad sector on a medium; DRAM has none, and the copy would double the FAT
  bytes, which are uploaded in full (below).
- The cluster count stays near the FAT32 floor. Every FAT byte must reach the board (free entries must read zero),
  while free clusters need not be uploaded at all. The FAT has 4 bytes per cluster, so the upload is smallest with the
  fewest clusters: the largest cluster size (a power of two up to 32 KiB, which keeps the OS's one-cluster buffer
  small) that leaves at least FLOOR clusters. A volume up to 2 GiB therefore has a FAT of about 256 KiB.
- The data area starts on a multiple of the cluster size from the start of the disk, so that the writer's
  allocation-unit alignment (fat32_rw.c align_ok) holds.
"""
import struct

SECTOR = 512
# The FAT32 floor (65,525 clusters), plus the 16-cluster margin that Microsoft's specification advises against
# implementations that compute the type a few clusters off.
FLOOR = 65525 + 16
MAX_SECTORS_PER_CLUSTER = 64
PARTITION_START = 1
RESERVED = 8                 # boot sector, FSInfo, backup boot sector at 6 and its FSInfo copy at 7
BACKUP_BOOT = 6
MEDIA = 0xf8
# End of chain. As FAT entry 1 it also sets the clean-shutdown bit (27) and the no-hard-error bit (26).
END = 0x0fffffff
DATE = (0 << 9) | (1 << 5) | 1   # 1980-01-01, the FAT epoch: the image carries no host time
ATTR_DIRECTORY, ATTR_ARCHIVE, ATTR_LONG = 0x10, 0x20, 0x0f
SHORT_CHARS = set(b'ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&\'()-@^_`{}~')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def check_name(name):
    """A file or directory name as a long-name entry stores it: 1 to 255 UTF-16 units, none of the characters FAT
    forbids, not '.' or '..'."""
    require(isinstance(name, str) and 0 < len(name.encode('utf-16-le')) // 2 <= 255 and name not in ('.', '..') and
            not any(c in name for c in '/\\:*?"<>|') and all(ord(c) >= 32 for c in name) and
            name == name.rstrip(' .'), 'Invalid FAT name %r.' % name)
    return name


def short_form(name):
    """The 11-byte short name when NAME is exactly an upper-case 8.3 name, else None."""
    stem, dot, ext = name.partition('.')
    raw_stem, raw_ext = stem.encode('ascii', 'replace'), ext.encode('ascii', 'replace')
    if (0 < len(raw_stem) <= 8 and len(raw_ext) <= 3 and '.' not in ext and (ext or not dot) and
            set(raw_stem + raw_ext) <= SHORT_CHARS):
        return raw_stem.ljust(8) + raw_ext.ljust(3)
    return None


def alias(name, taken):
    """A unique numbered short name (STEM~N.EXT) for a name that needs a long-name entry."""
    stem, _, ext = name.rpartition('.') if '.' in name.lstrip('.') else (name, '', '')
    clean = lambda text, size: bytes(c if c in SHORT_CHARS else ord('_') for c in text.upper().encode('ascii', 'replace')
                                     if c not in b' .')[:size]
    stem, ext = clean(stem, 6) or b'_', clean(ext, 3)
    for n in range(1, 1000000):
        tail = b'~%d' % n
        candidate = stem[:8 - len(tail)] + tail
        short = candidate.ljust(8) + ext.ljust(3)
        if short not in taken:
            return short
    raise ValueError('No short name left for %r.' % name)


def checksum(short):
    total = 0
    for c in short:
        total = (((total & 1) << 7) + (total >> 1) + c) & 0xff
    return total


def entries(name, short, attributes, cluster, size):
    """The directory entries of one name: its long-name entries (last part first) when it needs them, then the short
    entry."""
    out = []
    if short_form(name) != short:
        units = list(struct.unpack('<%dH' % (len(name.encode('utf-16-le')) // 2), name.encode('utf-16-le')))
        units += [0] if len(units) % 13 else []
        units += [0xffff] * (-len(units) % 13)
        parts = [units[i:i + 13] for i in range(0, len(units), 13)]
        for number in range(len(parts), 0, -1):
            part = parts[number - 1]
            out.append(struct.pack('<B5HBBB6HH2H', number | (0x40 if number == len(parts) else 0), *part[:5],
                                   ATTR_LONG, 0, checksum(short), *part[5:11], 0, *part[11:13]))
    out.append(struct.pack('<11sBBBHHHHHHHI', short, attributes, 0, 0, 0, DATE, DATE, cluster >> 16, 0, DATE,
                           cluster & 0xffff, size))
    return out


class Volume:
    """The disk: `size` bytes in all; `image` the bytes from byte 0 to the end of the last used cluster, which is all that
    has to reach the board; `files` maps each file's path to (offset, bytes) within the disk."""

    def __init__(self, size, image, files, geometry):
        self.size, self.image, self.files, self.geometry = size, image, files, geometry


def geometry(size):
    """The volume layout for a disk of SIZE bytes: sectors per cluster, reserved sectors, FAT sectors and clusters."""
    require(size % SECTOR == 0, 'The disk size must be a whole number of sectors.')
    total = size // SECTOR - PARTITION_START
    spc = MAX_SECTORS_PER_CLUSTER
    while True:
        fat = -(-((total - RESERVED) // spc + 2) * 4 // SECTOR)
        reserved = RESERVED + (-(PARTITION_START + RESERVED + fat) % spc)
        clusters = (total - reserved - fat) // spc
        if clusters >= FLOOR or spc == 1:
            break
        spc //= 2
    require(clusters >= FLOOR, 'A disk of %d bytes holds %d clusters; FAT32 needs at least %d (minimum_size()).' % (
        size, clusters, FLOOR))
    require(fat * SECTOR // 4 >= clusters + 2, 'FAT too small.')
    return {'sectors_per_cluster': spc, 'reserved': reserved, 'fat_sectors': fat, 'clusters': clusters,
            'partition_sectors': total}


def minimum_size():
    """The smallest disk this module builds, in bytes: FLOOR clusters of one sector."""
    size = (PARTITION_START + RESERVED + FLOOR + 1 + -(-(FLOOR + 2) * 4 // SECTOR)) * SECTOR
    while True:
        try:
            geometry(size)
            return size
        except ValueError:
            size += SECTOR


def build(size, files, directories=(), volume_id=0x53535631):
    """A disk of SIZE bytes whose volume holds DIRECTORIES (absolute paths, created even when empty) and FILES, a list of
    (absolute path, content) in which content is bytes, or an int to reserve that many zero bytes for content the caller
    writes into the uploaded disk later (Volume.files gives where)."""
    g = geometry(size)
    spc, cluster_bytes = g['sectors_per_cluster'], g['sectors_per_cluster'] * SECTOR
    data_offset = (PARTITION_START + g['reserved'] + g['fat_sectors']) * SECTOR
    tree = {(): {}}                   # directory path -> {name: ('dir', path) or ('file', content)}
    def directory(parts):
        # fat32_rw.c recover() saves one parent per level below the root.
        require(len(parts) <= 256, 'Directory exceeds the FAT recovery depth of 256.')
        for i in range(len(parts)):
            parent = tree[tuple(parts[:i])]
            kind = parent.setdefault(check_name(parts[i]), ('dir', tuple(parts[:i + 1])))
            require(kind[0] == 'dir', 'Path %r is a file.' % '/'.join(parts[:i + 1]))
            tree.setdefault(tuple(parts[:i + 1]), {})
    def split(path):
        require(isinstance(path, str) and path.startswith('/'), 'Volume paths are absolute: %r.' % (path,))
        return [p for p in path.split('/') if p]
    for path in directories:
        directory(split(path))
    for path, content in files:
        parts = split(path)
        require(parts, 'A file needs a name.')
        directory(parts[:-1])
        parent = tree[tuple(parts[:-1])]
        require(check_name(parts[-1]) not in parent, 'Duplicate path %r.' % path)
        require(isinstance(content, (bytes, bytearray)) or (type(content) is int and content >= 0),
                'File content is bytes or a reserved size: %r.' % path)
        parent[parts[-1]] = ('file', content)
    # Allocate clusters in path order: each directory, then its files. Directory entry counts decide its clusters.
    first, chains, next_cluster = {}, [], 2
    def allocate(key, size_bytes, minimum):
        nonlocal next_cluster
        count = max(minimum, -(-size_bytes // cluster_bytes))
        first[key] = next_cluster if count else 0
        chains.append((next_cluster, count))
        next_cluster += count
        return first[key]
    directory_entries = {}
    for path in sorted(tree):
        # The reader matches both long and short names, folding ASCII case.
        # Reserve real 8.3 spellings before any generated alias can hide one.
        names = sorted(tree[path])
        require(len({n.encode().upper() for n in names}) == len(names),
                'Names differ only by case under /%s.' % '/'.join(path))
        listing = [(n, short_form(n.upper()) if n.isascii() else None) for n in names]
        taken = {short for _, short in listing if short}
        for i, (name, short) in enumerate(listing):
            if short:
                continue
            short = alias(name, taken)
            taken.add(short)
            listing[i] = (name, short)
        dots = 2 if path else 0
        slots = dots + sum(len(entries(name, short, 0, 0, 0)) for name, short in listing) + 1
        directory_entries[path] = listing
        allocate(('dir', path), slots * 32, 1)
    for path in sorted(tree):
        for name, _ in directory_entries[path]:
            kind, content = tree[path][name]
            if kind == 'file':
                allocate(('file', path + (name,)), content if type(content) is int else len(content), 0)
    require(next_cluster - 2 <= g['clusters'], 'The volume of %d bytes is too small for its files.' % size)
    used_end = data_offset + (next_cluster - 2) * cluster_bytes
    disk = bytearray(used_end)
    # The MBR: one primary partition of type 0x0c (FAT32, LBA) from PARTITION_START to the end of the disk; the CHS
    # fields hold the "beyond CHS" value that LBA partitions use.
    struct.pack_into('<B3sB3sII', disk, 446, 0, b'\xfe\xff\xff', 0x0c, b'\xfe\xff\xff', PARTITION_START,
                     g['partition_sectors'])
    disk[510:512] = b'\x55\xaa'
    boot = bytearray(SECTOR)
    struct.pack_into('<3s8sHBHBHHBHHHII', boot, 0, b'\xeb\x58\x90', b'SUNSTONE', SECTOR, spc, g['reserved'], 1, 0, 0,
                     MEDIA, 0, 63, 255, PARTITION_START, g['partition_sectors'])
    struct.pack_into('<IHHIHH12sBBBI11s8s', boot, 36, g['fat_sectors'], 0, 0, 2, 1, BACKUP_BOOT, bytes(12), 0x80, 0,
                     0x29, volume_id, b'NO NAME    ', b'FAT32   ')
    boot[510:512] = b'\x55\xaa'
    info = bytearray(SECTOR)
    free = g['clusters'] - (next_cluster - 2)
    struct.pack_into('<I', info, 0, 0x41615252)
    struct.pack_into('<IIII', info, 484, 0x61417272, free, next_cluster if free else 0xffffffff, 0)
    struct.pack_into('<I', info, 508, 0xaa550000)
    base = PARTITION_START * SECTOR
    for sector, data in ((0, boot), (1, info), (BACKUP_BOOT, boot), (BACKUP_BOOT + 1, info)):
        disk[base + sector * SECTOR:base + (sector + 1) * SECTOR] = data
    fat = base + g['reserved'] * SECTOR
    struct.pack_into('<II', disk, fat, 0x0fffff00 | MEDIA, END)
    for start, count in chains:
        for c in range(start, start + count):
            struct.pack_into('<I', disk, fat + 4 * c, END if c == start + count - 1 else c + 1)
    offset = lambda cluster: data_offset + (cluster - 2) * cluster_bytes
    placed = {}
    for path in sorted(tree):
        here = first[('dir', path)]
        rows = []
        if path:
            parent = first[('dir', path[:-1])] if len(path) > 1 else 0
            rows += [entries('.', b'.'.ljust(11), ATTR_DIRECTORY, here, 0)[-1],
                     entries('..', b'..'.ljust(11), ATTR_DIRECTORY, parent, 0)[-1]]
        for name, short in directory_entries[path]:
            kind, content = tree[path][name]
            if kind == 'dir':
                rows += entries(name, short, ATTR_DIRECTORY, first[('dir', path + (name,))], 0)
            else:
                count = content if type(content) is int else len(content)
                cluster = first[('file', path + (name,))]
                rows += entries(name, short, ATTR_ARCHIVE, cluster, count)
                where = offset(cluster) if cluster else 0
                if type(content) is not int:
                    disk[where:where + count] = content
                placed['/' + '/'.join(path + (name,))] = (where, count)
        start = offset(here)
        disk[start:start + 32 * len(rows)] = b''.join(rows)
    return Volume(size, bytes(disk), placed, dict(g, used_bytes=used_end, data_offset=data_offset,
                                                  cluster_bytes=cluster_bytes, free_clusters=free))
