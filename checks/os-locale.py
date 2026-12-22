#!/usr/bin/env python3
"""The board's locale and the regulatory table (apps/os/os-locale.c, apps/os/regdomain-table.h), and that the table is the one the pinned
database gives (tools/regdomain_table.py)."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys
from harness import CLANG, SANITIZE, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/os-locale.c', 'apps/os/os-locale.h', 'apps/os/regdomain-table.h', 'apps/os/storage.h',
                'include/sunstone_file_request.h', 'include/sunstone_storage.h', 'checks/os-locale.c', 'sources.lock.json',
                'tools/regdomain_table.py', 'tools/radio_scan_prepare.py']
# The pinned input (sources.lock.json, wireless-regdb): tools/fetch-sources.py wireless-regdb puts it here.
DATABASE = Path.home() / '.cache/sunstoneos/sources/wireless-regdb-2026.05.30/regulatory.db'
PINNED = '2fb33ca0074db573e05ef7dd50bb45b63c0ff98b7e852e1105ebad536fae8e6b'
RELEASE = '2026.05.30'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    exe = out / 'os-locale'
    subprocess.run([CLANG, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-O1', *SANITIZE, '-Iinclude',
                    '-Iapps/os', 'checks/os-locale.c', '-o', exe], cwd=ROOT, check=True, env=environment())
    subprocess.run([exe], check=True, env=environment())
    header = ROOT / 'apps/os/regdomain-table.h'
    # The table is the one the pinned database gives; a missing or different database fails, it is not skipped.
    if not DATABASE.is_file():
        sys.exit('%s is missing: run tools/fetch-sources.py wireless-regdb' % DATABASE)
    if hashlib.sha256(DATABASE.read_bytes()).hexdigest() != PINNED:
        sys.exit('%s differs from the pin in sources.lock.json' % DATABASE)
    subprocess.run([sys.executable, str(ROOT / 'tools/regdomain_table.py'), '--db', str(DATABASE), '--release', RELEASE,
                    '--check', str(header)], check=True)


if __name__ == '__main__':
    main()
