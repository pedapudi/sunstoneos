"""Store small, content-addressed host-check results."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


def key(*parts):
    digest = hashlib.sha256()
    for part in parts:
        if isinstance(part, str):
            part = part.encode()
        digest.update(len(part).to_bytes(8, 'big'))
        digest.update(part)
    return digest.hexdigest()


def file_digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def read(directory, identity):
    try:
        record = json.loads((directory / (identity + '.json')).read_text())
    except (FileNotFoundError, UnicodeError, ValueError):
        return None
    if isinstance(record, dict) and record.get('key') == identity and isinstance(record.get('result'), dict):
        return record['result']
    return None


def write(directory, identity, result):
    directory.mkdir(parents=True, exist_ok=True)
    # A reader can see either complete result when two gates finish the same work.
    encoded = json.dumps({'key': identity, 'result': result})
    with tempfile.TemporaryDirectory(dir=directory) as temporary:
        record = Path(temporary) / 'result.json'
        record.write_text(encoded)
        os.replace(record, directory / (identity + '.json'))


def checker(*paths, extra=()):
    """The identity of a check's own machinery: the content of each file in paths, then the extra strings."""
    return key(*(file_digest(path) for path in paths), *extra)


def compiler(path, flags=()):
    """The identity of a compiler and the flags it is given: its resolved path and its own --version text."""
    version = subprocess.run([str(path), '--version'], capture_output=True, text=True, check=True).stdout
    return key(str(Path(path).resolve()), version, *map(str, flags))


def control(directory, identity, run):
    """One mutation control's verdict, and whether it was reused.

    A mutation control shows that a check fails on one named fault: it tests the check, not the product. Its verdict follows
    from the check's own machinery, its fixture, the mutated source text and the toolchain (compiler()), and identity must
    cover them all: the mutated text in full, so any change to that file reruns the control. The caller asserts that the
    mutation site occurs exactly once before it looks a verdict up, so a site that moved fails the check rather than reusing one.
    run() raises when the mutant survives and otherwise returns the verdict as a dict, which is recorded under identity in
    directory. With directory None every control runs; the gate passes a directory, so a landing that changes none of the
    three reuses the verdict and still runs the check itself."""
    if directory is not None:
        saved = read(directory, identity)
        if saved is not None:
            return saved, True
    verdict = run()
    if directory is not None:
        write(directory, identity, verdict)
    return verdict, False
