#!/usr/bin/env python3
"""Preserve selected evidence and inputs before another build overwrites them."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
import shlex
import stat
from pathlib import Path
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_evidence import unique_directory


def git(root, *arguments):
    return subprocess.check_output(["git", "-C", str(root), *arguments], text=True)


def copy_file(source, destination):
    """Hash the copied bytes; refuse a source that changes during the copy."""
    destination.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    with source.open("rb") as incoming, destination.open("xb") as outgoing:
        before = os.fstat(incoming.fileno())
        while block := incoming.read(1024 * 1024):
            outgoing.write(block)
            digest.update(block)
        os.fchmod(outgoing.fileno(), 0o444)
        after = os.fstat(incoming.fileno())
    identity = lambda s: (s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns, s.st_ctime_ns)
    if identity(before) != identity(after) or identity(after) != identity(source.stat()):
        raise RuntimeError(f"Source changed during snapshot: {source}")
    return {"original": str(source), "bytes": before.st_size,
            "sha256": digest.hexdigest()}


def file_digest(path):
    """Hash a file; refuse one that changes while it is read."""
    digest = hashlib.sha256()
    with path.open("rb") as incoming:
        before = os.fstat(incoming.fileno())
        while block := incoming.read(1024 * 1024):
            digest.update(block)
        after = os.fstat(incoming.fileno())
    identity = lambda s: (s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns, s.st_ctime_ns)
    if identity(before) != identity(after) or identity(after) != identity(path.stat()):
        raise RuntimeError(f"File changed while hashed: {path}")
    return digest.hexdigest(), before.st_size


def reusable_files(snapshots):
    """Map SHA-256 to a file recorded by one of the earlier snapshot directories."""
    found = {}
    for snapshot in snapshots:
        manifest = json.loads((snapshot / "manifest.json").read_text())
        if manifest["schema"] != 1:
            raise ValueError(f"Unknown snapshot format in {snapshot}")
        for row in list(manifest["sources"].values()) + manifest["artifacts"] + manifest["tools"]:
            candidate = snapshot / row["snapshot"]
            if candidate.is_relative_to(snapshot) and candidate.resolve() == candidate:
                found.setdefault(row["sha256"], candidate)
    return found


def preserve(source, destination, reusable):
    """Copy source to destination, or hard-link an identical earlier snapshot file.

    A recorded file is linked only when its current bytes still have the
    source's digest and it lies on the same file system. Linked files share
    their bytes, so a snapshot file must never be edited in place.
    """
    candidate = None
    if reusable:
        digest, size = file_digest(source)
        candidate = reusable.get(digest)
    if not candidate or not candidate.is_file():
        return copy_file(source, destination)
    before = candidate.lstat()
    if (stat.S_ISREG(before.st_mode) and not before.st_mode & 0o222
            and file_digest(candidate) == (digest, size)):
        destination.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.link(candidate, destination, follow_symlinks=False)
        except OSError:
            pass
        else:
            linked = destination.lstat()
            if (not os.path.samestat(before, linked) or before.st_mtime_ns != linked.st_mtime_ns
                    or before.st_size != linked.st_size or before.st_mode != linked.st_mode):
                raise RuntimeError(f"Snapshot changed during reuse: {candidate}")
            if file_digest(source) != (digest, size):
                raise RuntimeError(f"Source changed during snapshot: {source}")
            return {"original": str(source), "bytes": size, "sha256": digest, "linked_from": str(candidate)}
    return copy_file(source, destination)


# Ordinary driver and linker flags. Their values remain bound by the hashed
# link.txt itself; any other token type stops collection.
LINK_FLAGS=('--target=','--ld-path=','-Wl,--gc-sections','-nostdlib','-static',
            '-Wl,--defsym=','-Wl,--wrap=','-Wl,--undefined=','-Wl,-Map,')


def collect_dependencies(build,target):
    """Recover every object actually linked into this image, including ASM.

    In-tree CMake archives expand to the objects their own link.txt archived.
    External archives, linker scripts and every link.txt are opaque hashed inputs.
    """
    import re
    build=Path(build).resolve()
    cmake_root=next((p for p in (build,*build.parents) if (p/'CMakeCache.txt').is_file()),build)
    hashes={}
    def sha(path):
        if path not in hashes:hashes[path]=hashlib.sha256(path.read_bytes()).hexdigest()
        return hashes[path]
    errors=[];objects=[];opaque=[];pending=[(build/f'CMakeFiles/{target}.dir/link.txt',build)]
    while pending:
        link,directory=pending.pop()
        if link in opaque:continue
        opaque.append(link)
        lines=[line for line in link.read_text().splitlines() if line.strip()]
        tokens=shlex.split(lines[0])
        archive=Path(tokens[0]).name.startswith('llvm-ar') or Path(tokens[0]).name=='ar'
        # An executable links in one command; an archive may add only ranlib.
        if len(lines)!=1 and not (archive and len(lines)==2 and shlex.split(lines[1])[1:]==tokens[2:3]):
            errors.append('Unhandled link record commands: '+str(link))
        index=1+(2 if archive else 0)  # Archive records are: ar qc <library> <members>.
        while index<len(tokens):
            token=tokens[index];index+=1
            if token.endswith(('.obj','.o')):objects.append((directory/token).resolve())
            elif token=='-o' and not archive:index+=1
            elif token.startswith('-Wl,-T,') and not archive:opaque.append((directory/token[len('-Wl,-T,'):]).resolve())
            elif token.startswith(LINK_FLAGS) and not archive:pass
            elif token.endswith('.a') and not archive:
                library=(directory/token).resolve()
                record=library.parent/'CMakeFiles'/(library.name.removeprefix('lib').removesuffix('.a')+'.dir')/'link.txt'
                if record.is_file():pending.append((record,library.parent))
                elif not Path(token).is_absolute():errors.append('In-tree archive has no CMake record: '+token)
                opaque.append(library)
            else:errors.append('Unhandled link token in '+str(link)+': '+token)
    objects=list(dict.fromkeys(objects))
    commands=json.loads((cmake_root/'compile_commands.json').read_text())
    # CMake's output field can be top-build-relative even when directory is a
    # subdirectory. The actual compiler -o argument uses the recorded cwd.
    by_object={}
    for command in commands:
        args=command.get('arguments') or shlex.split(command['command'])
        output=args[args.index('-o')+1] if '-o' in args else command['output']
        by_object[(Path(command['directory'])/output).resolve()]=command
    commands=by_object
    dependencies={};actual=[];records={};asm={}
    def internal_record(obj):
        directory=next(p for p in obj.parents if p.name.endswith('.dir') and p.parent.name=='CMakeFiles')
        return directory/'depend.internal'
    for obj in objects:
        record=internal_record(obj)
        if record in asm:continue
        entries={};current=None
        if record.is_file():
            for line in record.read_text().splitlines():
                if not line or line.startswith('#'):continue
                if not line.startswith(' '):current=(cmake_root/line).resolve();entries[current]=[]
                elif current is not None:entries[current].append((cmake_root/line.strip()).resolve())
        asm[record]=entries
    for obj in objects:
        command=commands.get(obj)
        if not obj.is_file() or command is None:
            errors.append('Missing linked object/command: '+str(obj));continue
        actual.append(command);cwd=Path(command['directory'])
        source=(cwd/command['file']).resolve();dep=Path(str(obj)+'.d')
        if dep.is_file():
            names=shlex.split(dep.read_text().replace('\\\n',' ').split(':',1)[1]);paths=[(cwd/n).resolve() for n in names]
        else:
            dep=internal_record(obj)
            paths=asm[dep].get(obj,[])
            if source.suffix!='.S' or not paths:
                errors.append('Missing compiler dependency record: '+str(obj));continue
        if source not in paths:errors.append('Dependency record omits source: '+str(source))
        # The generated fixed assembly embeds two immutable binary inputs.
        if source.suffix=='.S':
            paths+= [(cwd/name).resolve() for name in re.findall(r'^\s*\.incbin\s+"([^"]+)"',source.read_text(),re.M)]
        for path in paths:
            if not path.is_file():errors.append('Missing dependency: '+str(path))
            else:dependencies[str(path)]=sha(path)
        records[str(obj)]={'record':str(dep),'record_sha256':sha(dep),'source':str(source)}
    for path in opaque:
        if not path.is_file():errors.append('Missing link input: '+str(path))
        else:dependencies[str(path)]=sha(path)
    if not objects or not dependencies:errors.append('Empty linked-object/dependency discovery')
    if len(records)!=len(objects):errors.append('Incomplete linked-object dependency coverage')
    if errors:raise RuntimeError(target+' dependency setup failed:\n'+'\n'.join(errors))
    return dependencies,actual,records

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", type=Path, default=Path.cwd())
    parser.add_argument("--output", type=Path, required=True,
                        help="Directory outside the repository; existing evidence receives a unique child")
    parser.add_argument("--source", action="append", default=[],
                        help="Repository-relative source/configuration/fixture file; repeat as needed")
    parser.add_argument("--artifact", type=Path, action="append", default=[],
                        help="Executable, image, log or result file to preserve; repeat as needed")
    parser.add_argument("--tool", type=Path, action="append", default=[],
                        help="Tool executable to preserve and hash; does not execute it")
    parser.add_argument("--note", default="",
                        help="Describe the recorded check and any evidence limitations")
    parser.add_argument("--reuse", type=Path, action="append", default=[],
                        help="Earlier snapshot directory whose identical files are hard-linked instead of copied")
    args = parser.parse_args()
    root = Path(git(args.repository.resolve(), "rev-parse", "--show-toplevel").strip()).resolve()
    output = args.output.resolve()
    if output == root or root in output.parents:
        parser.error("Evidence output must be outside the repository")
    if not args.source or not args.artifact:
        parser.error("Supply at least one --source and one --artifact")

    sources = []
    for name in args.source:
        path = (root / name).resolve()
        if root not in path.parents or not path.is_file():
            parser.error(f"Source must resolve to a file inside the repository: {name}")
        sources.append(path)
    artifacts = [p.resolve() for p in args.artifact]
    tools = [p.resolve() for p in args.tool]
    for path in artifacts + tools:
        if not path.is_file():
            parser.error(f"Not a file: {path}")
        if path == output or output in path.parents:
            parser.error("Snapshot inputs cannot be inside its output directory")

    reuse = [p.resolve() for p in args.reuse]
    for snapshot in reuse:
        if not (snapshot / "manifest.json").is_file():
            parser.error(f"Not a snapshot directory: {snapshot}")
    reusable = reusable_files(reuse)
    # Repeating an output label creates a unique child. Reuse its parent's
    # frozen inputs only when the parent is itself a complete snapshot.
    if not reuse and (output / "manifest.json").is_file():
        try:
            reusable = reusable_files([output])
        except (OSError, KeyError, ValueError, TypeError, AttributeError):
            pass  # An unrelated output manifest cannot prevent a new capture.

    revision = git(root, "rev-parse", "HEAD").strip()
    status = git(root, "status", "--porcelain=v1", "--untracked-files=all")
    output = unique_directory(output)
    records = {"sources": {}, "artifacts": [], "tools": []}
    for path in dict.fromkeys(sources):
        relative = path.relative_to(root)
        destination = output / "sources" / relative
        row = preserve(path, destination, reusable)
        row["snapshot"] = str(destination.relative_to(output))
        records["sources"][str(relative)] = row
    for category, paths in [("artifacts", artifacts), ("tools", tools)]:
        for index, path in enumerate(dict.fromkeys(paths)):
            destination = output / category / str(index) / path.name
            row = preserve(path, destination, reusable)
            row["snapshot"] = str(destination.relative_to(output))
            records[category].append(row)
    if git(root, "rev-parse", "HEAD").strip() != revision:
        raise RuntimeError("Repository revision changed during snapshot; no manifest published")
    manifest = {
        "schema": 1,
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "repository": str(root), "revision": revision,
        "worktree_status_before_copy": status,
        "note": args.note,
        "scope": "Selected file preservation only; does not establish execution, passing checks, or complete dependency coverage",
        **records,
    }
    with (output / "manifest.json").open("x") as stream:
        json.dump(manifest, stream, indent=2)
        stream.write("\n")
    print(output / "manifest.json")


if __name__ == "__main__":
    main()
