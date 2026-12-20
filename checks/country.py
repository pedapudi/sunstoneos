#!/usr/bin/env python3
"""The board's country and the regulatory table (apps/os/country.c, apps/os/regdomain-table.h), and, where the database it
came from is on this host, that the table is the one the database gives (tools/regdomain_table.py)."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
from harness import CLANG, SANITIZE, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/country.c', 'apps/os/country.h', 'apps/os/regdomain-table.h', 'apps/os/storage.h', 'checks/country.c',
                'tools/regdomain_table.py', 'tools/radio_scan_prepare.py']
DATABASE = Path('/lib/firmware/regulatory.db')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    exe = out / 'country'
    subprocess.run([CLANG, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-O1', *SANITIZE, '-Iinclude', '-Inetwork/ssh',
                    '-Iapps/os', 'checks/country.c', '-o', exe], cwd=ROOT, check=True, env=environment())
    subprocess.run([exe], check=True, env=environment())
    header = ROOT / 'apps/os/regdomain-table.h'
    version = re.search(r'wireless-regdb (\S+),', header.read_text()).group(1)
    if not DATABASE.exists():
        print('SKIP regeneration of the table: %s is not on this host' % DATABASE)
        return
    subprocess.run([sys.executable, str(ROOT / 'tools/regdomain_table.py'), '--db', str(DATABASE), '--package-version',
                    version, '--check', str(header)], check=True)


if __name__ == '__main__':
    main()
