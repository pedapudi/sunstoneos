#!/usr/bin/env python3
"""Fetch pinned source archives into the local development cache."""
import argparse
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
manifest = json.loads((ROOT / "sources.lock.json").read_text())
bluetooth = {
    "bluetooth-security": ("security-source.json", "bluetooth-security-zephyr-v4.2.1"),
    "bluetooth-msbc": ("msbc-source.json", "bluetooth-msbc"),
}
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("names", nargs="+", choices=[*manifest, *bluetooth])
parser.add_argument("--cache", type=Path, default=Path.home() / ".cache/sunstoneos/sources")
parser.add_argument("--verify", type=Path, metavar="DIRECTORY",
                    help="only check the pinned files of one source in an existing directory")
args = parser.parse_args()


def digest(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def require_files(name, directory):
    """Refuse an extracted tree whose pinned files are missing or different."""
    changed = [path for path, value in manifest[name].get("files", {}).items()
               if not (directory / path).is_file() or digest(directory / path) != value]
    if changed:
        raise SystemExit(f"{directory} differs from the {name} pin: {', '.join(changed)}")


def extract(source, archive, directory, stamp):
    """Extract into a sibling directory, then move the complete tree into place."""
    staging = Path(tempfile.mkdtemp(prefix=f".{directory.name}.", dir=directory.parent))
    try:
        with tarfile.open(archive) as bundle:
            bundle.extractall(staging, filter="data")
        if [x.name for x in staging.iterdir()] != [directory.name]:
            raise SystemExit(f"{archive} does not hold exactly {directory.name}")
        # Another fetch may have finished meanwhile; a stamp alone is not a tree.
        if (directory.is_dir() and stamp.is_file()
                and stamp.read_text().strip() == source["sha256"]):
            return
        if directory.exists():
            # A tree without a stamp may be partial; keep it for inspection.
            kept = directory.with_name(f"{directory.name}.unverified-{os.getpid()}")
            directory.rename(kept)
            print(f"Moved unverified earlier tree to {kept}", file=sys.stderr)
        (staging / directory.name).rename(directory)
        stamp.write_text(source["sha256"] + "\n")
    finally:
        shutil.rmtree(staging, ignore_errors=True)


def deb_members(archive):
    """The members of a Debian package, an ar archive: name to bytes."""
    data = Path(archive).read_bytes()
    if data[:8] != b"!<arch>\n":
        raise SystemExit(f"{archive} is not an ar archive")
    members, offset = {}, 8
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        name, size = header[:16].decode().strip().rstrip("/"), int(header[48:58])
        members[name] = data[offset + 60:offset + 60 + size]
        offset += 60 + size + (size & 1)
    return members


def extract_artifacts(name, source, archive):
    """Write each pinned file of a Debian package's data archive under the entry's extract directory."""
    directory = args.cache / source["extract"]
    pending = {k: v for k, v in source["artifacts"].items()
               if not (directory / v["path"]).is_file() or digest(directory / v["path"]) != v["sha256"]}
    if pending:
        payload = next(v for k, v in deb_members(archive).items() if k.startswith("data.tar"))
        with tarfile.open(fileobj=io.BytesIO(payload)) as bundle:
            for item in pending.values():
                content = bundle.extractfile("./" + item["path"]).read()
                if hashlib.sha256(content).hexdigest() != item["sha256"]:
                    raise SystemExit(f"Hash mismatch: {name} {item['path']}")
                target = directory / item["path"]
                target.parent.mkdir(parents=True, exist_ok=True)
                temporary = target.with_name(f"{target.name}.{os.getpid()}.extract")
                temporary.write_bytes(content)
                temporary.replace(target)
    for item in source["artifacts"].values():
        print(directory / item["path"])


def download(name, source, archive, *, encoded=False):
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        # Archive names such as x.c and x.h share a stem; keep downloads apart.
        temporary = archive.with_name(f"{archive.name}.{os.getpid()}.download")
        try:
            urllib.request.urlretrieve(source["url"], temporary)
            # Gitiles serves the BlueZ source files as base64 text.
            if encoded:
                temporary.write_bytes(base64.b64decode(temporary.read_bytes()))
            if digest(temporary) != source["sha256"]:
                raise SystemExit(f"Hash mismatch: {name}")
            temporary.replace(archive)
        finally:
            temporary.unlink(missing_ok=True)
    elif digest(archive) != source["sha256"]:
        raise SystemExit(f"Cached archive hash mismatch: {archive}")


def fetch_bluetooth(name):
    record, directory = bluetooth[name]
    sources = json.loads((ROOT / "drivers/bluetooth" / record).read_text())["sources"]
    if isinstance(sources, list):
        sources = {entry["path"]: entry for entry in sources}
    for path, source in sources.items():
        download(path, source, args.cache / directory / path, encoded=name == "bluetooth-msbc")
    print(args.cache / directory)


if args.verify:
    if len(args.names) != 1 or "files" not in manifest.get(args.names[0], {}):
        parser.error("--verify takes one source name whose lock entry pins files")
    require_files(args.names[0], args.verify)
    # Callers such as CMake re-run the check when one of these files changes.
    for path in manifest[args.names[0]]["files"]:
        print(args.verify / path)
    sys.exit()
args.cache.mkdir(parents=True, exist_ok=True)
for name in args.names:
    if name in bluetooth:
        fetch_bluetooth(name)
        continue
    source = manifest[name]
    archive = args.cache / source["archive"]
    download(name, source, archive)
    if "extract" in source:
        extract_artifacts(name, source, archive)
    elif "directory" in source:
        directory = args.cache / source["directory"]
        stamp = directory.with_name(directory.name + ".sha256")
        if not (directory.is_dir() and stamp.is_file()
                and stamp.read_text().strip() == source["sha256"]):
            extract(source, archive, directory, stamp)
        require_files(name, directory)
        print(directory)
    else:
        print(archive)
