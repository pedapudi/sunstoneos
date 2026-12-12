"""Store small, content-addressed host-check results."""
import hashlib
import json
import os
from pathlib import Path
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
