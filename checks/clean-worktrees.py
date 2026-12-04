#!/usr/bin/env python3
"""Exercise Git-aware cleanup without touching real worktrees or board files."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import save

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/clean-generated.py']
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    spec = importlib.util.spec_from_file_location('worktree_cleaner', ROOT / 'tools/clean-generated.py')
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    tool.CACHE = out / 'cache'
    root = out / 'worktrees'
    main_tree = root / 'bringup'
    main_tree.mkdir(parents=True)

    def git(*args, cwd=main_tree):
        return subprocess.run(['git', '-C', str(cwd), *map(str, args)], check=True,
                              text=True, capture_output=True).stdout

    git('init', '-b', 'bringup')
    git('config', 'user.name', 'Cleanup fixture')
    git('config', 'user.email', 'cleanup@example.invalid')
    (main_tree / 'README').write_text('tracked\n')
    (main_tree / '.gitignore').write_text('__pycache__/\n*.bin\n')
    git('add', '.'); git('commit', '-m', 'Baseline')
    names = ('done', 'unique', 'dirty', 'untracked', 'ignored', 'referenced', 'queued', 'locked', 'active', 'masked', 'skipped')
    trees = {}
    for name in names:
        trees[name] = root / name
        git('worktree', 'add', '-b', 'work/' + name, trees[name])
    cache = trees['done'] / '__pycache__'
    cache.mkdir(); (cache / 'module.pyc').write_bytes(b'bytecode')
    (trees['unique'] / 'feature').write_text('unique committed work\n')
    git('add', '.', cwd=trees['unique']); git('commit', '-m', 'Unique work', cwd=trees['unique'])
    (trees['dirty'] / 'README').write_text('uncommitted changes\n')
    (trees['untracked'] / 'notes').write_text('untracked work\n')
    (trees['ignored'] / 'valuable.bin').write_bytes(b'preserve ignored data')
    git('update-index', '--assume-unchanged', 'README', cwd=trees['masked'])
    (trees['masked'] / 'README').write_text('hidden uncommitted changes\n')
    git('update-index', '--skip-worktree', 'README', cwd=trees['skipped'])
    (trees['skipped'] / 'README').write_text('hidden skipped changes\n')
    git('worktree', 'lock', trees['locked'])
    evidence = main_tree / 'docs/evidence'
    evidence.mkdir(parents=True)
    (evidence / 'record.json').write_text(json.dumps({'input': str(trees['referenced'] / 'README')}))
    queue = tool.CACHE / 'board-queue'
    queue.mkdir(parents=True)
    (queue / 'state.json').write_text(json.dumps({'jobs': [
        {'id': 'queued-fixture', 'state': 'queued', 'options': {'host_tree': str(trees['queued'])}}
    ]}))
    git('add', '.'); git('commit', '-m', 'Evidence reference')
    child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], cwd=trees['active'])
    cases = []
    try:
        tool.RECENT_OK = False
        rows = tool.worktree_plan(main_tree, root)['worktrees']
        assert any('six hours' in reason for row in rows if row['path'] == str(trees['done']) for reason in row['reasons'])
        cases.append('recent worktree protected')
        tool.RECENT_OK = True
        plan = tool.clean_worktrees(main_tree, root, report=out / 'dry-run.json')
        by_name = {Path(row['path']).name: row for row in plan['worktrees']}
        assert [name for name, row in by_name.items() if not row['reasons']] == ['done']
        assert all(path.exists() for path in trees.values())
        cases.append('dry run preserves all files and protects unique, dirty, ignored, referenced, queued, locked and active work')
        previous_cwd = Path.cwd()
        try:
            os.chdir(trees['done'])
            current = tool.worktree_plan(main_tree, root)
            assert next(r for r in current['worktrees'] if r['path'] == str(trees['done']))['reasons']
        finally:
            os.chdir(previous_cwd)
        cases.append('caller current worktree protected even with cleaner in another checkout')
        assert any('index flags' in s for s in by_name['masked']['reasons'])
        assert any('index flags' in s for s in by_name['skipped']['reasons'])
        cases.append('assume-unchanged and skip-worktree cannot hide unique data')
        original_plan = tool.worktree_plan
        original_queue = (queue / 'state.json').read_text()
        def late_reference(*args, **kwargs):
            value = original_plan(*args, **kwargs)
            state = json.loads(original_queue)
            state['jobs'].append({'id': 'late-job', 'state': 'queued', 'options': {'host_tree': str(trees['done'])}})
            (queue / 'state.json').write_text(json.dumps(state))
            return value
        try:
            tool.worktree_plan = late_reference
            late = tool.clean_worktrees(main_tree, root, apply=True)
            assert not late['removed'] and trees['done'].exists()
        finally:
            tool.worktree_plan = original_plan
            (queue / 'state.json').write_text(original_queue)
        cases.append('queue reference created after planning prevents removal')
        refs = git('for-each-ref', '--format=%(refname) %(objectname)')
        result = tool.clean_worktrees(main_tree, root, apply=True, report=out / 'applied.json')
        assert result['removed'] == [str(trees['done'])]
        assert not trees['done'].exists()
        assert refs == git('for-each-ref', '--format=%(refname) %(objectname)')
        assert 'worktree ' + str(trees['done']) + '\n' not in git('worktree', 'list', '--porcelain')
        assert all(trees[name].exists() for name in names if name != 'done')
        assert (trees['dirty'] / 'README').read_text() == 'uncommitted changes\n'
        assert (trees['ignored'] / 'valuable.bin').read_bytes() == b'preserve ignored data'
        assert (trees['masked'] / 'README').read_text() == 'hidden uncommitted changes\n'
        assert (trees['skipped'] / 'README').read_text() == 'hidden skipped changes\n'
        cases.append('Git removal preserves branches, unique work and protected files')
        again = tool.clean_worktrees(main_tree, root, apply=True)
        assert not again['removed']
        cases.append('second cleanup removes nothing')
    finally:
        child.terminate(); child.wait(timeout=5)
    save(out / 'result.json', {'cases': cases, 'physical_access': False})
    print('PASS', len(cases), 'worktree cleanup cases')


if __name__ == '__main__':
    main()
