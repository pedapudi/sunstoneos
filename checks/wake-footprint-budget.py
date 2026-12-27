#!/usr/bin/env python3
"""Hold the partitioned scheduler wake path's cache-line footprint to its budget.

The eight-core latency-local-model runs under QEMU with tools/qemu-tick-footprint.c
and tools/wake-footprint.py on one TCG thread with a fixed icount. For each wake
path (timer_expiry on CPU 4, cross_core SGI on CPU 5, idle_exit from WFI on CPU 1),
the check traces every distinct 64-byte instruction and data cache line touched
from IRQ vector entry to the ERET into the woken task, excludes diagnostic hooks,
and compares the maximum per-path counts with checks/wake-footprint-budget.json.

Growth in production data lines (total or per structure), any unbudgeted data
structure, or growth in function-relative production code lines fails the check.
A built-in planted mutation appends one extra shared data line and one extra
production code line to the traced timer_expiry window and verifies both fail.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import guest_run

ROOT = Path(__file__).resolve().parents[1]
CACHE = Path.home() / '.cache/sunstoneos'
BUDGET = ROOT / 'checks/wake-footprint-budget.json'
CHECK_INPUTS = [
    'tools/qemu-tick-footprint.c',
    'tools/tick-footprint.py',
    'tools/wake-footprint.py',
    'tools/qemu-plugin-glib',
    'checks/wake-footprint-budget.json',
]
GATE_RUNS = [['--build', '{build:latency-local-model}', '--output', '{output}']]
WINDOWS = 32
MINIMUM_MATCHING = 8
_LIMIT = json.loads((ROOT / 'tools/gate-slots.json').read_text())['tick_footprint']
QEMU_KILL_SECONDS = _LIMIT['kill_multiplier'] * _LIMIT['slowest_run_seconds']


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def summarize_path(res):
    return {
        'code_lines_prod': res['code_lines']['prod_max'],
        'code_lines_rel_prod': res['code_lines']['prod_rel_max'],
        'data_lines_prod': res['data_lines']['prod_max'],
        'insns_prod': res['insns']['prod'],
        'data_by_struct': dict(sorted(res['data_lines']['by_struct_prod_max'].items())),
    }


def evaluate_budget(measured, budget):
    over = []
    notes = []
    under = []
    for path, rows in sorted(measured.items()):
        limit = budget.get(path)
        if limit is None:
            over.append({'path': path, 'metric': 'path', 'measured': rows['data_lines_prod'], 'budget': None})
            continue
        if rows['data_lines_prod'] > limit['data_lines_prod']:
            over.append({
                'path': path, 'metric': 'data_lines_prod',
                'measured': rows['data_lines_prod'], 'budget': limit['data_lines_prod'],
            })
        elif rows['data_lines_prod'] < limit['data_lines_prod']:
            under.append({
                'path': path, 'metric': 'data_lines_prod',
                'measured': rows['data_lines_prod'], 'budget': limit['data_lines_prod'],
            })
        if rows['code_lines_rel_prod'] > limit['code_lines_rel_prod']:
            over.append({
                'path': path, 'metric': 'code_lines_rel_prod',
                'measured': rows['code_lines_rel_prod'], 'budget': limit['code_lines_rel_prod'],
            })
        elif rows['code_lines_rel_prod'] < limit['code_lines_rel_prod']:
            under.append({
                'path': path, 'metric': 'code_lines_rel_prod',
                'measured': rows['code_lines_rel_prod'], 'budget': limit['code_lines_rel_prod'],
            })
        if rows['code_lines_prod'] > limit['code_lines_prod']:
            notes.append({
                'path': path, 'metric': 'code_lines_prod',
                'measured': rows['code_lines_prod'], 'budget': limit['code_lines_prod'],
            })
        struct_limits = limit.get('data_by_struct', {})
        for struct, count in sorted(rows['data_by_struct'].items()):
            s_limit = struct_limits.get(struct)
            if s_limit is None or count > s_limit:
                over.append({
                    'path': path, 'metric': f'data {struct}',
                    'measured': count, 'budget': s_limit,
                })
            elif count < s_limit:
                under.append({
                    'path': path, 'metric': f'data {struct}',
                    'measured': count, 'budget': s_limit,
                })
    return over, notes, under


def planted_mutation_case(wf, tf, elf, trace, out, budget):
    """Append one extra shared data line and one extra code line to a real trace window and prove both fail."""
    found = wf.elf_symbols(elf)
    ctrl_addr = wf.one_sym(found, 'ssKernelControl')[0]
    switch_addr = wf.one_sym(found, 'ssKernelSwitch')[0]
    # Pick a cold production function never touched in timer_expiry so its relative code line is strictly new.
    cold_fn = 'ssKernelControlDrainSlow' if 'ssKernelControlDrainSlow' in found else 'ss_owner_publish'
    cold_pc = wf.one_sym(found, cold_fn)[0]

    irq_handler = (wf.one_sym(found, '__real_vApplicationIRQHandler')[0]
                   if '__real_vApplicationIRQHandler' in found
                   else wf.one_sym(found, 'vApplicationIRQHandler')[0])
    cfg = wf.PATHS['timer_expiry']
    mark_prefixes = tuple(f'M {irq_handler:x} {i:x}' for i in cfg['expected_intids'])

    lines = trace.read_text().splitlines()
    # Extract the first complete matching window (starts with 'W ', ends with 'E') for fast re-analysis.
    first_win = []
    cur = []
    inside = False
    for line in lines:
        if line.startswith('W ') and len(line.split()) == 2:
            inside = True
            cur = [line]
            continue
        if inside:
            cur.append(line)
            if line == 'E':
                inside = False
                if any(l in mark_prefixes for l in cur):
                    first_win = cur
                    break
    assert len(first_win) > 10 and first_win[-1] == 'E', 'could not extract matching timer_expiry window for mutation test'

    # Evaluate the +1-line mutations against the tighter of the stored budget and
    # the unmutated window, so an improvement below budget still exercises the gate.
    base_path = out / 'mutation-base.txt'
    base_path.write_text('\n'.join(first_win) + '\n')
    base_summary = summarize_path(wf.analyze_wake_trace(tf, elf, base_path, cfg['core'], cfg['expected_intids']))
    mut_limit = dict(budget['timer_expiry'])
    mut_limit['data_lines_prod'] = min(mut_limit['data_lines_prod'], base_summary['data_lines_prod'])
    mut_limit['code_lines_rel_prod'] = min(mut_limit['code_lines_rel_prod'], base_summary['code_lines_rel_prod'])
    mut_budget = dict(budget, timer_expiry=mut_limit)

    # Mutation 1: one extra read of ssKernelControl on an existing production PC.
    data_mut = out / 'mutation-extra-data.txt'
    mut_lines = first_win[:-1] + [f'R {switch_addr:x} {ctrl_addr:x} 8', 'E']
    data_mut.write_text('\n'.join(mut_lines) + '\n')
    res_data = wf.analyze_wake_trace(tf, elf, data_mut, cfg['core'], cfg['expected_intids'])
    over_data, _, _ = evaluate_budget({'timer_expiry': summarize_path(res_data)}, mut_budget)
    metrics_data = {r['metric'] for r in over_data}
    assert 'data ssKernelControl' in metrics_data and 'data_lines_prod' in metrics_data, (
        f'data mutation did not trigger expected budget failure: {over_data}'
    )

    # Mutation 2: one extra instruction in an untouched cold production function.
    code_mut = out / 'mutation-extra-code.txt'
    mut_lines = first_win[:-1] + [f'I {cold_pc:x}', 'E']
    code_mut.write_text('\n'.join(mut_lines) + '\n')
    res_code = wf.analyze_wake_trace(tf, elf, code_mut, cfg['core'], cfg['expected_intids'])
    over_code, _, _ = evaluate_budget({'timer_expiry': summarize_path(res_code)}, mut_budget)
    metrics_code = {r['metric'] for r in over_code}
    assert 'code_lines_rel_prod' in metrics_code, (
        f'code mutation did not trigger expected budget failure: {over_code}'
    )
    print(
        f"PASS planted mutation: extra data line (ssKernelControl, "
        f"{res_data['data_lines']['prod_max']}>{mut_limit['data_lines_prod']}) and "
        f"extra code line ({cold_fn}, "
        f"{res_code['code_lines']['prod_rel_max']}>{mut_limit['code_lines_rel_prod']}) both failed budget"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--qemu', type=Path, default=CACHE / 'host/usr/bin/qemu-system-aarch64')
    parser.add_argument('--windows', type=int, default=WINDOWS)
    parser.add_argument('--record', action='store_true',
                        help='write the measured counts as the new budget instead of checking them')
    args = parser.parse_args()

    out = args.output
    out.mkdir(parents=True, exist_ok=True)
    elf = args.build / 'latency-partitioned-pmu-model.elf'
    wf = load_module('wake_footprint', ROOT / 'tools/wake-footprint.py')
    tf = load_module('tick_footprint', ROOT / 'tools/tick-footprint.py')
    plugin = wf.build_plugin(out)

    measured = {}
    traces = {}
    details = {}
    for name in ('timer_expiry', 'cross_core', 'idle_exit'):
        cfg = wf.PATHS[name]
        trace_holder = {}

        def launch():
            trace_holder['path'] = wf.run_trace(
                elf, plugin, args.qemu, out, name,
                cfg['core'], cfg['phase'], args.windows, timeout_s=QEMU_KILL_SECONDS,
            )

        guest_run.until_booted(launch, lambda _: (out / f'qemu-{name}.log').read_text())
        trace = trace_holder['path']
        traces[name] = trace
        res = wf.analyze_wake_trace(tf, elf, trace, cfg['core'], cfg['expected_intids'])
        if res['windows'] < MINIMUM_MATCHING:
            raise SystemExit(
                f'{name}: traced only {res["windows"]} matching wake windows (minimum {MINIMUM_MATCHING}); see qemu-{name}.log'
            )
        measured[name] = summarize_path(res)
        details[name] = {
            'windows': res['windows'],
            'intid': res['intid'],
            'insns': res['insns'],
            'code_lines': res['code_lines'],
            'data_lines': res['data_lines'],
        }

    result = {'measured': measured, 'details': details}
    if args.record:
        BUDGET.write_text(json.dumps(measured, indent=1, sort_keys=True) + '\n')
        result['recorded'] = str(BUDGET)
        (out / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
        summary = ', '.join(
            f"{k} D={v['data_lines_prod']} I_rel={v['code_lines_rel_prod']}"
            for k, v in sorted(measured.items())
        )
        print(f'RECORDED wake footprint: {summary}')
        return

    budget = json.loads(BUDGET.read_text())
    planted_mutation_case(wf, tf, elf, traces['timer_expiry'], out, budget)
    over, notes, under = evaluate_budget(measured, budget)
    result['over_budget'] = over
    result['notes'] = notes
    result['under_budget'] = under
    result['passed'] = not over
    (out / 'result.json').write_text(json.dumps(result, indent=1) + '\n')

    for row in notes:
        print(f"NOTE {row['path']} {row['metric']}: {row['measured']} lines, budget {row['budget']}")
    if over:
        for row in over:
            print(f"FAIL {row['path']} {row['metric']}: {row['measured']} lines, budget {row['budget']}")
        sys.exit(1)
    summary = ', '.join(
        f"{k} D={v['data_lines_prod']}/{budget[k]['data_lines_prod']} "
        f"I_rel={v['code_lines_rel_prod']}/{budget[k]['code_lines_rel_prod']}"
        for k, v in sorted(measured.items())
    )
    print(f'PASS wake footprint: {summary}')


if __name__ == '__main__':
    main()
