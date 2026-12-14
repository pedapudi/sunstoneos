#!/usr/bin/env python3
"""Refuse stale plan and launch-bundle destinations without redirection."""
import argparse
import importlib.util
import json
from pathlib import Path
from types import SimpleNamespace

import harness

ROOT = Path(__file__).resolve().parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    cases = {}
    slots = module('artifact_boot_slots', 'tools/boot-slots.py')

    def refuses(name, action):
        destination = args.output / name
        destination.mkdir(mode=0o700)
        old = destination / 'grant.bin'
        old.write_bytes(b'version one: granted card range and image')
        before = {p.name: p.read_bytes() for p in destination.iterdir()}
        try:
            action(destination)
        except FileExistsError:
            assert {p.name: p.read_bytes() for p in destination.iterdir()} == before
            cases[name] = {'passed': True}
        except Exception as error:
            cases[name] = {'passed': False, 'failure': str(error)}
        else:
            cases[name] = {'passed': False, 'failure': 'Existing artifact destination was accepted.'}

    refuses('slot-plan', slots.new_directory)
    memory = module('artifact_memory', 'apps/memtest/check.py')
    refuses('memory-test', lambda destination: memory.prepare(SimpleNamespace(output=destination)))
    (args.output / 'results.json').write_text(json.dumps(cases, indent=2) + '\n')
    assert all(row['passed'] for row in cases.values()), cases
    print(f'PASS: {len(cases)} artifact producers refuse stale outputs and preserve version one without redirection.')


if __name__ == '__main__':
    main()
