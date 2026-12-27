"""Create strict artifact destinations and distinct evidence directories."""
from datetime import datetime, timezone
import os
from pathlib import Path
import subprocess
import tempfile


def remove_file(directory_fd, name):
    """Remove one entry in an already opened directory. Never recurse into a replacement."""
    if not name or name in ('.', '..') or os.path.basename(name) != name:
        raise ValueError('Expected a single filename')
    os.unlink(name, dir_fd=directory_fd)


def copy_evidence(source, destination, *, pass_fds=()):
    """Copy sparse files, links and metadata, merging into an existing directory."""
    result = subprocess.run(['cp', '-a', '--sparse=always', '-T', '--', source, destination],
                            capture_output=True, text=True, errors='replace', pass_fds=pass_fds)
    if result.returncode:
        raise OSError(result.stderr.strip() or f'cp exited with status {result.returncode}: {source} -> {destination}')


def new_directory(requested):
    """Create the exact artifact path, refusing any existing file or directory."""
    requested = Path(requested)
    requested.mkdir(parents=True)
    return requested


def unique_directory(requested):
    """Use the requested directory, or a unique child when it already exists."""
    requested = Path(requested)
    try:
        requested.mkdir(parents=True)
        return requested
    except FileExistsError:
        if not requested.is_dir():
            raise
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ-")
    return Path(tempfile.mkdtemp(prefix=stamp, dir=requested))


def gate_runs(directory, marker):
    """Gate outputs keep their marker at the root or in a timestamped child for a repeated label."""
    if not directory.name.startswith("gate-") or directory.is_symlink() or not directory.is_dir():
        return
    if (directory / marker).is_file():
        yield directory
    # Match host_evidence.unique_directory without traversing build or evidence trees.
    for child in directory.glob("????????T??????.??????Z-*"):
        if not child.is_symlink() and child.is_dir() and (child / marker).is_file():
            yield child


def gate_records(root, marker):
    """Yield (mtime, path) for each accessible gate marker, including repeated labels."""
    for directory in Path(root).glob('gate-*'):
        for run in gate_runs(directory, marker):
            path = run / marker
            try:
                yield path.stat().st_mtime, path
            except OSError:
                continue


def evidence_directory(requested):
    """Create evidence and report its exact path before the runner starts."""
    path = unique_directory(requested)
    print(f'Evidence: {path}', flush=True)
    return path
