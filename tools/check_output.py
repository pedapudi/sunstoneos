"""Retain records and discard build products from successful checks."""
import json
import os
from pathlib import Path
import re
import shutil
import stat

from host_evidence import remove_file


def remove(path):
    """Delete a file, link or directory tree. A read-only directory (a fixture copied with mode r-x), the one holding the path
    included, gets owner write permission first, so that its contents can go."""
    def writable(directory, bits):
        mode = os.stat(directory, follow_symlinks=False).st_mode
        if stat.S_ISDIR(mode) and mode & bits != bits:
            os.chmod(directory, mode | bits, follow_symlinks=False)

    writable(path.parent, 0o300)
    if path.is_dir() and not path.is_symlink():
        writable(path, 0o700)
        for root, dirs, _ in os.walk(path):
            for name in dirs:
                writable(os.path.join(root, name), 0o700)
        shutil.rmtree(path)
    else:
        fd = os.open(path.parent, os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            remove_file(fd, path.name)
        finally:
            os.close(fd)


SLIM_FILE_BYTES = 8 << 20
# What a passing step keeps of its evidence directory: its text records (results, logs, input lists with their hashes, reports).
# Everything else there is a product that the step built from the tree it gated: object files, linked executables and images,
# generated sources, firmware and tensor copies, fixture repositories and build trees. Nothing reads those after the step:
# tools/land.py reads summary.txt and gate-record.json, tools/host_space.py reads disk-peak.json, the evidence records cite
# summary.txt and commands.txt, and the board runner copies each image into its own queue entry.
RECORD_SUFFIXES = frozenset({"", ".json", ".jsonl", ".log", ".txt", ".md", ".csv", ".tsv", ".out", ".err", ".diff", ".patch",
                             ".yaml", ".yml", ".toml"})
RETENTION_FILE = "retention.json"
# A record over this size at the top of a passing step's directory is kept gzip-compressed (the largest are manifests of 1 to 3 MiB).
COMPRESS_BYTES = 1 << 20


def build_tree(directory, names):
    """A directory that a passing step drops as a whole: a CMake build tree, a Git repository (a fixture clone), or a fixture build
    tree or input copy (build, build-*, inputs)."""
    name = directory.name
    return ("CMakeCache.txt" in names or "CMakeFiles" in names or name.endswith(".git") or
            name in ("build", "inputs") or name.startswith("build-"))


def is_record(path):
    """A file that a passing step keeps: a text file of a record suffix, up to 8 MiB, that is no ELF file or archive."""
    if path.suffix.lower() not in RECORD_SUFFIXES:
        return False
    try:
        if path.lstat().st_size > SLIM_FILE_BYTES:
            return False
        with open(path, "rb") as stream:
            head = stream.read(4096)
    except OSError:
        return True                                    # what cannot be read is kept
    return not head.startswith((b"\x7fELF", b"!<arch>")) and b"\0" not in head


def retention_product(path):
    """A file that slim_directory wrote at the top of a step directory: retention.json, a records archive or a compressed record."""
    name = path.name
    return (name == RETENTION_FILE or re.fullmatch(r"records(-\d+)?\.tar\.gz", name) is not None or
            (name.endswith(".gz") and Path(name[:-3]).suffix.lower() in RECORD_SUFFIXES - {""}))


def linked_elf(path):
    """Whether path is a linked ELF executable or shared object (not an object file), by its header."""
    try:
        with open(path, "rb") as stream:
            head = stream.read(18)
    except OSError:
        return False
    if len(head) < 18 or not head.startswith(b"\x7fELF"):
        return False
    return int.from_bytes(head[16:18], "little" if head[5] == 1 else "big") in (2, 3)          # ET_EXEC, ET_DYN


def sha256(path):
    import hashlib
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def slim_directory(directory, apply=True):
    """Reduce a passing step's evidence directory to its records.

    Removes the build products (everything that is not a record, is_record, and the build trees, build_tree), keeps the records at
    the top of the directory as plain files (gzip-compressed in place, NAME.gz, when over COMPRESS_BYTES), and packs the records and
    symbolic links of its subdirectories into one records.tar.gz there. retention.json records what was removed: the count and
    bytes and, for every linked ELF, its size and SHA-256, so that a verdict still names the executables it covered.
    Returns the bytes on disk freed (or that would be)."""
    import gzip
    import tarfile
    doomed_trees, doomed_files, packed, compressed = [], [], [], []
    for root, dirs, names in os.walk(directory):
        here = Path(root)
        if here != directory and build_tree(here, dirs + names):
            doomed_trees.append(here)
            dirs.clear()
            continue
        for name in sorted(names):
            path = here / name
            if here == directory and retention_product(path):
                continue
            if path.is_symlink() or is_record(path):
                if here != directory:
                    packed.append(path)
                elif not path.is_symlink() and path.lstat().st_size > COMPRESS_BYTES:
                    compressed.append(path)
            else:
                doomed_files.append(path)
    tree_files = [Path(root) / name for tree in doomed_trees for root, _, names in os.walk(tree) for name in names]
    blocks = lambda paths: sum(p.lstat().st_blocks * 512 for p in paths)
    removed_bytes, removed_files = blocks(doomed_files) + blocks(tree_files), len(doomed_files) + len(tree_files)
    freed = removed_bytes + blocks(packed) + blocks(compressed)
    if not apply or not (doomed_files or doomed_trees or packed or compressed):
        return freed if not apply else 0
    linked = {str(path.relative_to(directory)): {"bytes": path.lstat().st_size, "sha256": sha256(path)}
              for path in [*doomed_files, *tree_files] if not path.is_symlink() and linked_elf(path)}
    for path in [*doomed_trees, *doomed_files]:
        try:
            remove(path)
        except OSError:
            pass
    archive = None
    if packed:
        number, archive = 1, directory / "records.tar.gz"
        while archive.exists():
            number += 1
            archive = directory / ("records-%d.tar.gz" % number)
        with tarfile.open(archive, "w:gz", compresslevel=6) as stream:
            for path in packed:
                stream.add(path, arcname=str(path.relative_to(directory)), recursive=False)
        freed -= blocks([archive])
        for path in packed:
            try:
                remove(path)
            except OSError:
                pass
    for path in compressed:
        target = path.with_name(path.name + ".gz")
        with open(path, "rb") as source, gzip.open(target, "wb", compresslevel=6) as sink:
            shutil.copyfileobj(source, sink)
        shutil.copystat(path, target)
        freed -= blocks([target])
        remove(path)
    for root, dirs, names in os.walk(directory, topdown=False):
        if Path(root) != directory and not os.listdir(root):
            try:
                os.chmod(Path(root).parent, os.stat(Path(root).parent).st_mode | 0o300)
                os.rmdir(root)
                freed += 4096
            except OSError:
                pass
    previous = {}
    try:
        previous = json.loads((directory / RETENTION_FILE).read_text())
    except (OSError, ValueError):
        pass
    record = {"removed_files": removed_files + previous.get("removed_files", 0),
              "removed_bytes": removed_bytes + previous.get("removed_bytes", 0),
              "linked_elf": {**previous.get("linked_elf", {}), **linked},
              "archives": sorted({*previous.get("archives", []), *([archive.name] if archive else [])}),
              "compressed": sorted({*previous.get("compressed", []), *(p.name for p in compressed)})}
    (directory / RETENTION_FILE).write_text(json.dumps(record, indent=1, sort_keys=True) + "\n")
    return freed
