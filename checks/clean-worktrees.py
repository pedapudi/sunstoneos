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
# Complete inputs. All repository contents used for cleanup are synthetic.
CHECK_INPUTS = ('checks/harness.py', 'tools/clean-generated.py', 'tools/land.py', 'tools/check_output.py',
                'tools/host_evidence.py', 'tools/host_priority.py', 'tools/host_space.py')
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    spec = importlib.util.spec_from_file_location('worktree_cleaner', ROOT / 'tools/clean-generated.py')
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    sandbox = out / 'cache'
    tool.CACHE = sandbox
    tool.CODEX_WORKTREES = out / '.codex/worktrees'
    root = out / 'worktrees'
    main_tree = root / 'main'
    main_tree.mkdir(parents=True)

    def git(*args, cwd=main_tree):
        return subprocess.run(['git', '-C', str(cwd), *map(str, args)], check=True,
                              text=True, capture_output=True).stdout

    git('init', '-b', 'main')
    git('config', 'user.name', 'Cleanup fixture')
    git('config', 'user.email', 'cleanup@example.invalid')
    (main_tree / 'README').write_text('tracked\n')
    (main_tree / '.gitignore').write_text('__pycache__/\n*.bin\n')
    git('add', '.'); git('commit', '-m', 'Baseline')
    names = ('done', 'unique', 'dirty', 'untracked', 'ignored', 'referenced', 'queued', 'locked', 'active', 'masked', 'skipped')
    def nested(name):
        return tool.CODEX_WORKTREES / name / 'sunstoneos'

    trees = {}
    for name in names:
        trees[name] = nested(name) if name in ('active', 'queued', 'referenced') else root / name
        git('worktree', 'add', '-b', 'work/' + name, trees[name])
    done = nested('done')
    sibling = done.parent / 'other'
    git('worktree', 'add', '-b', 'codex/done', done)
    git('worktree', 'add', '-b', 'codex/sibling', sibling)
    link = nested('link')
    git('worktree', 'add', '-b', 'codex/link', link)
    link.parent.rename(out / 'moved')
    link.parent.symlink_to(out / 'moved')
    bytecode = trees['done'] / '__pycache__'
    bytecode.mkdir()
    (bytecode / 'module.pyc').write_bytes(b'bytecode')
    (trees['unique'] / 'feature').write_text('unique committed work\n')
    git('add', '.', cwd=trees['unique']); git('commit', '-m', 'Unique work', cwd=trees['unique'])
    git('worktree', 'add', '--detach', nested('unique'), 'work/unique')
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
    queue = sandbox / 'board-queue'
    queue.mkdir(parents=True)
    (queue / 'state.json').write_text(json.dumps({'jobs': [
        {'id': 'queued-fixture', 'state': 'queued', 'options': {'host_tree': str(trees['queued'])}}
    ]}))
    git('add', '.'); git('commit', '-m', 'Evidence reference')
    child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], cwd=trees['active'])
    cases = []
    try:
        # Only Git's per-worktree HEAD is recent after reusing an idle checkout.
        for path in [done, *done.rglob('*')]:
            os.utime(path, (0, 0))
        tool.RECENT_OK = False
        rows = tool.worktree_plan(main_tree, root)['worktrees']
        for path in (trees['done'], done):
            assert any('six hours' in reason for row in rows if row['path'] == str(path) for reason in row['reasons'])
        cases.append('recent worktree protected')
        tool.RECENT_OK = True
        pending = sandbox / 'land-queue/queue.json'
        pending.parent.mkdir()
        pending.write_text(json.dumps([dict(id=3, worktree=str(done), state='queued')]))
        held = tool.clean_worktrees(main_tree, root, names=['codex/done'], apply=True)
        assert not held['removed'] and 'pending landing 3' in held['worktrees'][0]['reasons'][0]
        pending.write_text('[]')
        plan = tool.clean_worktrees(main_tree, root, report=out / 'dry-run.json')
        by_name = {row['name']: row for row in plan['worktrees']}
        assert {name for name, row in by_name.items() if not row['reasons']} == {'done', 'codex/done'}
        assert not plan['unlink_from_chat']
        assert 'not merged' in str(by_name['codex/unique']['reasons'])
        assert 'symbolic link' in str(by_name['codex/link']['reasons'])
        assert 'visible processes' in str(by_name['codex/active']['reasons'])
        assert 'unfinished queue' in str(by_name['codex/queued']['reasons'])
        assert 'record.json' in str(by_name['codex/referenced']['reasons'])
        assert all(path.exists() for path in trees.values())
        cases.append('dry run preserves all files and protects unique, dirty, ignored, referenced, queued, locked and active work')
        previous_cwd = Path.cwd()
        try:
            os.chdir(done)
            current = tool.worktree_plan(main_tree, root)
            assert next(r for r in current['worktrees'] if r['path'] == str(done))['reasons']
        finally:
            os.chdir(previous_cwd)
        cases.append('caller current worktree protected even with cleaner in another checkout')
        assert any('index flags' in s for s in by_name['masked']['reasons'])
        assert any('index flags' in s for s in by_name['skipped']['reasons'])
        cases.append('assume-unchanged and skip-worktree cannot hide unique data')
        original_plan = tool.worktree_plan
        original_queue = (queue / 'state.json').read_text()
        def late_use(*args, **kwargs):
            value = original_plan(*args, **kwargs)
            git('switch', '-c', 'codex/reused', cwd=done)
            state = json.loads(original_queue)
            state['jobs'].append({'id': 'late-job', 'state': 'queued', 'options': {'host_tree': str(trees['done'])}})
            (queue / 'state.json').write_text(json.dumps(state))
            return value
        try:
            tool.worktree_plan = late_use
            late = tool.clean_worktrees(main_tree, root, names=['done', str(done)], apply=True)
            assert not late['removed'] and trees['done'].exists() and done.exists()
            assert any('branch changed' in str(r['reasons']) for r in late['worktrees'])
        finally:
            tool.worktree_plan = original_plan
            (queue / 'state.json').write_text(original_queue)
        cases.append('a new queue reference or branch at the same commit prevents removal after planning')
        refs = git('for-each-ref', '--format=%(refname) %(objectname)')
        for options in ({'names': ['sunstoneos']}, {'report': done / 'report.json'}):
            try:
                tool.clean_worktrees(main_tree, root, apply=True, **options)
            except SystemExit:
                pass
            else:
                raise AssertionError(options)
        result = tool.clean_worktrees(main_tree, root, names=['codex/done'], apply=True, report=out / 'nested.json')
        assert result['removed'] == [str(done)] == json.loads((out / 'nested.json').read_text())['unlink_from_chat']
        assert not done.exists() and trees['done'].exists() and sibling.exists()
        assert link.exists() and nested('unique').exists()
        cases.append('named Codex cleanup retains siblings and lists only removed checkouts to unlink')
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
