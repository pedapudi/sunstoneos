#!/usr/bin/env python3
"""List checks affected by a Git range or repository paths, plus one OS baseline.

Dependency coverage comes from check-index.py, including literal CHECK_INPUTS declared
by checks. Git ranges use both endpoint inventories, retaining dependencies
removed by a deletion or rename; --changed with --from TREE does the same with
the inventory of that tree (tools/land.py compares a recorded gate's tree). Textual inference cannot find every dynamically
assembled path; the result is a selection aid, not proof of complete coverage.
Any deleted or renamed path also selects docs-links.py, because a document may link to it.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
SPEC = importlib.util.spec_from_file_location('check_index', Path(__file__).with_name('check-index.py'))
indexer = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(indexer)
ROOT = indexer.ROOT
BASELINE = 'sup'


def git(*args):
    return subprocess.check_output(['git', *args], cwd=ROOT).decode().strip()


def endpoints(value):
    separator = '...' if '...' in value else '..'
    if separator not in value or len(value.split(separator)) != 2:
        raise ValueError('range must be BASE..HEAD or BASE...HEAD')
    base, head = (git('rev-parse', '--verify', part + '^{commit}') for part in value.split(separator))
    if separator == '...':
        base = git('merge-base', base, head)
    return base, head


def inventory(revision):
    tree = indexer.Tree(revision)
    result = {}
    for name in sorted(tree.names):
        folder, base = name.rpartition('/')[::2]
        if folder != 'checks' or not base.endswith('.py') or base in ('harness.py', 'check-index.py', 'affected.py'):
            continue
        inputs = indexer.covered(name, tree)
        result[base] = {'inputs': sorted(inputs), 'input_directories': sorted(inputs & tree.directories)}
    # Release the batch reader and source texts before reading another historical tree.
    if tree.reader:
        tree.reader.stdin.close()
        tree.reader.wait()
        tree.reader.stdout.close()
    tree.texts.clear()
    return result


def needs(entry):
    if entry is None:
        return ['check absent from the current checkout']
    if entry['pure_host']:
        return []
    return (['helper module'] * entry['library'] + ['USB access'] * entry['usb'] +
            entry['required_arguments'] + ['cache/' + a for a in entry['cache_areas']
                                          if a not in indexer.NEUTRAL_AREAS] +
            ([entry['input_reason']] if entry.get('input_reason') else [])) or ['additional inputs']


def plan(value=None, changed=None, index=None, since=None):
    index = index if index is not None else indexer.generate()
    selected = set()
    revisions = None
    if value:
        revisions = endpoints(value)
        paths = subprocess.check_output(['git', 'diff', '--name-only', '-z', '--no-renames', *revisions], cwd=ROOT)
        changed = [p.decode() for p in paths.split(b'\0') if p]
        for revision in dict.fromkeys(revisions):
            selected.update(indexer.select(inventory(revision), changed))
    changed = changed or []
    if since:
        selected.update(indexer.select(inventory(since), changed))
    selected.update(indexer.select(index, changed))
    # A path that is gone from the checkout (deleted, or renamed away) may be one a document links to: the check of document
    # links costs under a second, so any deletion or rename selects it.
    if 'docs-links.py' in index and any(not (ROOT / p).exists() for p in changed):
        selected.add('docs-links.py')
    checks = []
    for name in sorted(selected):
        entry = index.get(name)
        required = needs(entry)
        checks.append({'check': name, 'status': 'pending' if required else 'runnable', 'needs': required,
                       'output': bool(entry and entry.get('output_option')),
                       'output_option': entry.get('output_option') if entry else None})
    return {'range': value, 'revisions': revisions, 'changed': changed, 'baseline': BASELINE,
            'checks': checks, 'coverage': 'declared and inferred repository inputs'}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    selection = parser.add_mutually_exclusive_group(required=True)
    selection.add_argument('range', nargs='?')
    selection.add_argument('--changed', nargs='+', metavar='PATH')
    selection.add_argument('--comparisons', action='store_true',
                           help='read JSON [tree, paths] pairs from stdin and return selected names per pair')
    parser.add_argument('--from', dest='since', metavar='TREE',
                        help='with --changed: also select by the inputs the checks had in TREE, a commit or tree')
    parser.add_argument('--json', action='store_true')
    args = parser.parse_args(argv)
    if args.since and not args.changed:
        parser.error('--from applies only to --changed')
    try:
        if args.comparisons:
            index = indexer.generate()
            comparisons = json.load(sys.stdin)
            print(json.dumps([[item['check'] for item in plan(changed=paths, index=index, since=tree)['checks']]
                              for tree, paths in comparisons]))
            return
        result = plan(args.range, args.changed, since=args.since)
    except (ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    if args.json:
        print(json.dumps(result, indent=2))
        return
    print('BUILD sunstone-a733-os --variant ' + result['baseline'])
    for check in result['checks']:
        detail = ': ' + ', '.join(check['needs']) if check['needs'] else ''
        print(('PENDING ' if check['needs'] else 'RUN ') + 'checks/' + check['check'] + detail)
    print(f"{len(result['checks'])} selected checks; coverage uses declared and inferred inputs")


if __name__ == '__main__':
    main()
