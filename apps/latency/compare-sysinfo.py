#!/usr/bin/env python3
"""Compare all busy wakes in the matched sysinfo accounting and top board runs."""
import argparse
import json
from pathlib import Path


def load(path, group):
    run = json.loads(path.read_text())
    if (run['outcome'] != 'returned' or not run['normal_return'] or run['first_failure']
            or not run['native_retirement_validated'] or not run['rails_restored']):
        raise ValueError(f'{path}: board did not complete and restore the returning session')
    result = run['decoded']
    top = result.get('sysinfo_top')
    control = group in ('base', 'top_base')
    if control and top is not None:
        raise ValueError(f'{path}: baseline contains the candidate reader')
    if not control and (not top or (top['period_us'] != 0) != (group == 'top')):
        raise ValueError(f'{path}: candidate used the wrong reader setting')
    values = {}
    for core in result['cores']:
        wakes = [w['running'] - w['ready'] for w in core['raw_wakes'] if w['metric'] == 'wake_busy']
        if len(wakes) != 128 or max(wakes) != core['metrics']['wake_busy']['max_ticks']:
            raise ValueError(f'{path}: busy wake count or maximum disagrees with the raw samples')
        values[core['core']] = max(wakes)
    if set(values) != set(range(8)):
        raise ValueError(f'{path}: incomplete set of CPU wake probes')
    common = (run['port'], tuple(run['sid']), run['dram_mode'], result['frequency'],
              result['stream_mask'], result['wake_segments']['release_mask'], result['timer_irq_core_mask'])
    return {'id': Path(run['evidence_path']).parent.name, 'common': common,
            'image': run['image_sha256'], 'maxima': values, 'reader': top}


def comparison(base, new, *, qualify):
    frequency = base[0]['common'][3]
    rows = []
    for core in range(8):
        refs = [r['maxima'][core] for r in base]
        candidates = [r['maxima'][core] for r in new]
        low, high = min(refs), max(refs)
        spread = high - low
        delta = max(candidates) - high
        row = dict(core=core, reference_ticks=refs, candidate_ticks=candidates,
                   reference_min_ticks=low, reference_max_ticks=high,
                   reference_spread_us=spread * 1_000_000 / frequency,
                   increase_exceeds_reference_spread=delta > spread,
                   delta_us=delta * 1_000_000 / frequency)
        if qualify and core:
            row['met'] = delta * 1_000_000 <= frequency
        rows.append(row)
    result = {'cores': rows}
    if qualify:
        result['passes'] = all(row['met'] for row in rows[1:])
    return result


def compare(groups):
    all_runs = sum(groups.values(), [])
    if len({r['id'] for r in all_runs}) != len(all_runs):
        raise ValueError('the comparison requires distinct physical runs')
    if len({r['common'] for r in all_runs}) != 1:
        raise ValueError('board, counter frequency or fixture conditions differ between runs')
    for name, runs in groups.items():
        if len(runs) != 3 or len({r['image'] for r in runs}) != 1:
            raise ValueError(f'{name}: each cohort needs three runs of the same image')
    top_base = groups.get('top_base', groups['base'])
    if 'top_base' in groups and ('top' not in groups or top_base[0]['image'] != groups['base'][0]['image']):
        raise ValueError('the second control cohort requires an active reader cohort and the same base image')
    result = {'frequency_hz': all_runs[0]['common'][3], 'runs': {k: [r['id'] for r in v] for k, v in groups.items()},
              'accounting': comparison(groups['base'], groups['new'], qualify=True)}
    if 'top' in groups:
        if (groups['top'][0]['image'] != groups['new'][0]['image']
                or len({r['reader']['period_us'] for r in groups['top']}) != 1):
            raise ValueError('top runs require the accounting image and one reader interval')
        result['top_vs_base'] = comparison(top_base, groups['top'], qualify=True)
        result['top_vs_accounting'] = comparison(groups['new'], groups['top'], qualify=False)
        result['reader'] = [r['reader'] for r in groups['top']]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for group in ('base', 'new', 'top'):
        parser.add_argument('--' + group, type=Path, nargs=3, required=group != 'top', metavar='RESULT.JSON')
    parser.add_argument('--top-base', type=Path, nargs=3, metavar='RESULT.JSON',
                        help='controls interleaved with the three active-reader trials')
    args = parser.parse_args()
    groups = {name: [load(p, name) for p in paths] for name, paths in vars(args).items() if paths}
    result = compare(groups)
    print(json.dumps(result, indent=2))
    passed = result['accounting']['passes'] and ('top_vs_base' not in result or result['top_vs_base']['passes'])
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
