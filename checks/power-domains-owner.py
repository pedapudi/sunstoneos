#!/usr/bin/env python3
"""Run the power-domain owner's host models, compare its domain-2 programming with the pinned vendor row, and refuse its mutants.

checks/power-domains-pck.c composes drivers/power/a733_power_domains.c with the actual PMIC provider, rail ledger and
supply verification over modeled PCK600, CCU and R_CCU registers (checks/power-domains-model.h). This check runs:

- the whole model, which covers domains 1, 4 and 5;
- its domain-2 cases (--domain2): no master-gate read, the delay row
  and ON command, adoption, refusals that set only bit 14, timeout retention, no power-off, the transition record
  and the back-to-back measurement mode;
- its domain-0 and domain-10 cases (--domains-0-10), the camera's VI and the HDMI output's VO1: no master-gate read,
  the delay row and ON command in their own blocks, adoption, no power-off, refusal while the row's token does not
  hold DCDC2, and refusals and timeouts that set only bit 16 or 17. Their delay rows and ON commands must equal the
  vendor's SUN60IW2_PCK_VI and SUN60IW2_PCK_VO1 rows, as domain 2's must equal VE_DEC's;
- its access traces of domains 1, 4 and 5 (--domain-traces), which must equal checks/data/power-domains-traces.txt.
  That file is the same output from the owner at bringup 3ab4c296d, before domain 2 was added, so adding domain 2
  changes no access of the other domains;
- checks/power-domains-service.c, the service task's PMIC and step bounds;
- verified_at, the DCDC2 supply-verification time: written once, at the step that first publishes DCDC2 as verified,
  both with a settled supply (DCDC2 alone, at its own result) and without (with the done bit);
- the two row deadlines that the video decoder, G2D and the NPU startup wait on (--row-deadlines): for domains 0, 1, 2,
  4, 5 and 10, verification by the supply deadline and the ON answer by the row deadline, also after one busy-ledger
  retry. checks/os-g2d-open-wait.py checks a consumer's use of the two deadlines.

The five delay words and the policy nibble that the owner writes to domain 2 must equal the SUN60IW2_PCK_VE_DEC row
of the hash-pinned vendor pck600_domains.c, written at the offsets of its sun60iw2 PMU table (sunxi_pd_init, then
sunxi_do_pmu_set_power_domain with COMMAND_ON). Each mutant changes one text in the owner; a model run must fail.
A mutant's verdict follows from this check's own files and the owner's text, so it is recorded under their content
(checks/result_cache.py control) and runs again only when one of them changes; --all-mutants runs every one. The units are
compiled once; a mutant recompiles only the owner and relinks.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

from harness import CACHE, CLANG, SANITIZE, environment
import result_cache

sys.dont_write_bytecode = True
GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
VENDOR = CACHE / 'sources/gpu-power/drivers/pm_domain/pck600_domains.c'
VENDOR_SHA256 = '2d9c2b60b3b264d1732538815d12570e45386d30b280a1d0b4f5b9780bdc49ee'
BINDING = CACHE / 'sources/gpu-power/include/dt-bindings/power/sun60iw2-power.h'
BINDING_SHA256 = 'f5da443de3a15290511f60c5a8697bc01ec714985eb876108e1da9db76fadbe7'
UNITS = ['drivers/power/a733_pmic.c', 'drivers/power/a733_rail_leases.c', 'drivers/clock/a733_clock_leases.c',
         'drivers/gpu/a733_gpu_resources.c', 'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
         'drivers/power/a733_pmic_consumer.c', 'drivers/gpu/a733_gpu_power.c']
CHECK_INPUTS = ['drivers/power/a733_power_domains.c', 'include/a733_power_domains.h', 'include/a733_power_domain_row.h',
                'drivers/power/a733_pmic.c', 'drivers/power/a733_rail_leases.c', 'drivers/clock/a733_clock_leases.c',
                'drivers/gpu/a733_gpu_resources.c', 'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
                'drivers/power/a733_pmic_consumer.c', 'drivers/gpu/a733_gpu_power.c', 'checks/power-domains-pck.c',
                'checks/power-domains-service.c', 'checks/power-domains-model.h', 'checks/a733-pmic.c',
                'checks/data/power-domains-traces.txt', 'checks/result_cache.py']
TRACES = ROOT / 'checks/data/power-domains-traces.txt'
OWNER_SOURCE = 'drivers/power/a733_power_domains.c'
MUTANTS = [
    ('{2,0,0,A733_RAIL_DCDC2', '{2,BIT(0),BIT(14),A733_RAIL_DCDC2', 'domain 2 requires the critical VE gates'),
    ('A733_POWER_DOMAIN5_FAULT,1}', 'A733_POWER_DOMAIN5_FAULT,0}', 'domain 5 gates required before ON'),
    ('{2,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN2_FAULT',
     '{2,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN5_FAULT', 'domain 2 fault on bit 13'),
    ('m->state=ppu ? A733_POWER_DOMAIN_ON : A733_POWER_DOMAIN_OFF;', 'm->state=A733_POWER_DOMAIN_OFF;',
     'adoption commands an ON domain'),
    ('    if((*policy&15)!=(status&15))return -1;\n', '', 'policy different from status admitted'),
    ('return (status&15)==0 ? 0 : (status&15)==8 ? 8 : -1;', 'return (status&0x10f)==0 ? 0 : (status&0x10f)==8 ? 8 : -1;',
     'refusal on status bit 8'),
    ('t->spin_reads+=spin!=0;', 't->spin_reads+=1;', 'per-step reads counted as spin reads'),
    ('else {t->pending_at=now;t->pending_word=v;}', 'else {t->pending_word=v;}', 'last pending read untimed'),
    ('(!d->measure_transitions && now-m->command_at>=A733_POWER_PCK_SPIN_US)', '(now-m->command_at>=A733_POWER_PCK_SPIN_US)',
     'measurement mode ignored'),
    ('id==5 ? 2 : id==2 ? 3 : id==3 ? 4 :', 'id==5 ? 2 : id==3 ? 4 :', 'domain 2 without a slot'),
    ('    {3,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN3_FAULT,0},',
     '    {3,BIT(1),BIT(12),A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN3_FAULT,0},', 'domain 3 requires the VE gates'),
    ('    {3,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN3_FAULT,0},',
     '    {3,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN2_FAULT,0},', 'domain 3 fault on bit 14'),
    ('if(!rail4)d->verified_at=now;', 'd->verified_at=now;', 'settled DCDC4 result rewrites verified_at'),
    ('if(!rail4)d->verified_at=now;', '', 'settled supply leaves verified_at unwritten'),
    ('if(!d->settled_supply && (d->supply_verified&A733_POWER_DCDC2_VERIFIED))d->verified_at=now;',
     'if(d->supply_verified&A733_POWER_DCDC2_VERIFIED)d->verified_at=now;', 'done bit rewrites a settled verified_at'),
    ('if(!d->settled_supply && (d->supply_verified&A733_POWER_DCDC2_VERIFIED))d->verified_at=now;',
     'if(!d->settled_supply)d->verified_at=now;', 'verified_at written with DCDC2 unverified'),
    ('if(!d->settled_supply && (d->supply_verified&A733_POWER_DCDC2_VERIFIED))d->verified_at=now;', '',
     'boot verification leaves verified_at unwritten'),
    ('    if(k>=0)r->transition=r->domains->transition[k];\n', '', 'row answered without its transition record'),
    ('d->running=1;d->started_at=now;', 'd->running=1;', 'first step not stamped'),
    ('id==0 ? 5 : id==10 ? 6 : -1;}', 'id==10 ? 6 : -1;}', 'domain 0 without a slot'),
    ('    {0,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN0_FAULT,0},',
     '    {0,BIT(2),BIT(24),A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN0_FAULT,0},', 'domain 0 requires the VI gates'),
    ('    {10,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN10_FAULT,0},',
     '    {10,0,0,A733_RAIL_DCDC4,A733_POWER_DCDC4_VERIFIED,A733_POWER_DOMAIN10_FAULT,0},', 'domain 10 on DCDC4'),
    ('    {10,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN10_FAULT,0},',
     '    {10,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN0_FAULT,0},', 'domain 10 fault on bit 16'),
]

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--all-mutants', action='store_true', help='run every mutant, recorded verdicts included')
args = parser.parse_args()
verdicts = None if args.all_mutants else CACHE / 'gate-results/power-domains-owner'
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=False)
runtime = {**environment(), 'UBSAN_OPTIONS': 'halt_on_error=1', 'ASAN_OPTIONS': 'detect_leaks=0', 'TMPDIR': str(out)}
flags = ['-std=c11', '-Wall', '-Wextra', '-O1', '-g', *SANITIZE]


def compile_unit(source, obj, strict=True):
    """Compile one unit to an object; a mutant is compiled without -Werror (it may leave a variable unused)."""
    obj.parent.mkdir(parents=True, exist_ok=True)
    command = [CLANG, *flags, *(['-Werror'] if strict else []), '-I', ROOT / 'include', '-I', ROOT / 'checks', '-c', source, '-o', obj]
    result = subprocess.run(list(map(str, command)), capture_output=True, text=True, env=runtime)
    obj.with_suffix('.build.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0, result.stdout[-2000:] + result.stderr[-2000:]
    return obj


def link(objects, binary):
    result = subprocess.run(list(map(str, [CLANG, *flags, *objects, '-o', binary])), capture_output=True, text=True, env=runtime)
    assert result.returncode == 0, result.stdout[-2000:] + result.stderr[-2000:]


def run(binary, *extra):
    result = subprocess.run([str(binary), *extra], capture_output=True, text=True, env=runtime, timeout=600)
    binary.with_name(binary.name + ''.join(extra).replace('-', '_') + '.log').write_text(result.stdout + result.stderr)
    return result


def vendor_row():
    """The VE_DEC delay row and the sun60iw2 PMU offsets from the pinned source."""
    assert hashlib.sha256(VENDOR.read_bytes()).hexdigest() == VENDOR_SHA256, 'pinned pck600_domains.c differs'
    assert hashlib.sha256(BINDING.read_bytes()).hexdigest() == BINDING_SHA256, 'pinned sun60iw2-power.h differs'
    assert re.search(r'#define SUN60IW2_PCK_VE_DEC\s+2\b', BINDING.read_text())
    text = VENDOR.read_text()
    row = re.search(r'\[SUN60IW2_PCK_VE_DEC\]\s*=\s*DOMAIN\(SUN60IW2_PCK_VE_DEC,([^)]*)\)', text)
    ctrl0, ctrl1, logic0, logic1, off2on, smask = (int(v, 16) for v in row[1].split(','))
    # VE_ENC, domain 3, takes the same delay row, which the owner writes for it too.
    assert re.search(r'#define SUN60IW2_PCK_VE_ENC\s+3\b', BINDING.read_text())
    enc = re.search(r'\[SUN60IW2_PCK_VE_ENC\]\s*=\s*DOMAIN\(SUN60IW2_PCK_VE_ENC,([^)]*)\)', text)
    assert [int(v, 16) for v in enc[1].split(',')] == [ctrl0, ctrl1, logic0, logic1, off2on, smask]
    pmu = re.search(r'sun60iw2_pck600_pmu = \{(.*?)\};', text, re.S)[1]
    offset = {k: int(v, 16) for k, v in re.findall(r'\.(\w+_offset) = (0x[0-9a-f]+)', pmu)}
    # sunxi_pd_init writes the five words in this order (pck600_domains.c lines 126-142).
    words = [(offset['device_ctrl0_delay_offset'], ctrl0), (offset['device_ctrl1_delay_offset'], ctrl1),
             (offset['logic_power_switch0_delay_offset'], logic0), (offset['logic_power_switch1_delay_offset'], logic1),
             (offset['off2on_delay_offset'], off2on)]
    command_on = int(re.search(r'#define COMMAND_ON\s+(0x[0-9a-f]+)', text)[1], 16)
    # VI (0) and VO1 (10) take their own rows, which the owner writes for them.
    rows = {}
    for name, number in (('VI', 0), ('VO1', 10)):
        assert re.search(rf'#define SUN60IW2_PCK_{name}\s+{number}\b', BINDING.read_text())
        row = re.search(rf'\[SUN60IW2_PCK_{name}\]\s*=\s*DOMAIN\(SUN60IW2_PCK_{name},([^)]*)\)', text)
        c0, c1, l0, l1, o2o, mask = (int(v, 16) for v in row[1].split(','))
        rows[number] = ([(offset['device_ctrl0_delay_offset'], c0), (offset['device_ctrl1_delay_offset'], c1),
                         (offset['logic_power_switch0_delay_offset'], l0), (offset['logic_power_switch1_delay_offset'], l1),
                         (offset['off2on_delay_offset'], o2o)], mask)
    return words, offset['pwr_offset'], smask, command_on, rows


words, power_offset, status_mask, command_on, vendor_rows = vendor_row()
objects = {unit: compile_unit(ROOT / unit, out / 'objects' / (unit.replace('/', '_') + '.o')) for unit in [*UNITS, OWNER_SOURCE]}
models = {name: compile_unit(ROOT / 'checks' / name, out / 'objects' / (name + '.o')) for name in ('power-domains-pck.c', 'power-domains-service.c')}
binary = out / 'pck'
link([models['power-domains-pck.c'], *objects.values()], binary)
whole = run(binary)
assert whole.returncode == 0, whole.stdout[-2000:] + whole.stderr[-2000:]
assert whole.stdout.splitlines()[-1].startswith('PASS power-domain owner')
domain3 = run(binary, '--domain3')
assert domain3.returncode == 0 and 'PASS domain 3' in domain3.stdout, domain3.stdout[-2000:] + domain3.stderr[-2000:]
new_domains = run(binary, '--domains-0-10')
assert new_domains.returncode == 0, new_domains.stdout[-2000:] + new_domains.stderr[-2000:]
assert new_domains.stdout.splitlines()[-1].startswith('PASS domains 0 and 10')
for number, (row_words, row_mask) in vendor_rows.items():
    got = [(int(a, 16), int(v, 16)) for a, v in (line.split()[1:] for line in new_domains.stdout.splitlines()
                                                 if line.startswith(f'domain{number}-delay '))]
    assert got == row_words, (number, got, row_words)
    on = [int(line.split()[1], 16) for line in new_domains.stdout.splitlines() if line.startswith(f'domain{number}-policy ')]
    assert len(on) == 1 and on[0] & row_mask == command_on and on[0] & ~row_mask == 0xa5a50000, (number, on)
domain2 = run(binary, '--domain2')
assert domain2.returncode == 0, domain2.stdout[-2000:] + domain2.stderr[-2000:]
lines = domain2.stdout.splitlines()
assert lines[-1].startswith('PASS domain 2')
written = [(int(a, 16), int(v, 16)) for a, v in (line.split()[1:] for line in lines if line.startswith('domain2-delay '))]
assert written == words, (written, words)
policy = [int(line.split()[1], 16) for line in lines if line.startswith('domain2-policy ')]
assert power_offset == 0 and len(policy) == 1 and policy[0] & status_mask == command_on
assert policy[0] & ~status_mask == 0xa5a50100, 'the ON command must keep the policy bits outside the status mask'
record = json.loads(next(line for line in lines if line.startswith('domain2-record ')).split(' ', 1)[1])
measured = json.loads(next(line for line in lines if line.startswith('domain2-measured ')).split(' ', 1)[1])

# The other domains' accesses against the committed traces from the owner before domain 2.
traces = run(binary, '--domain-traces')
assert traces.returncode == 0, traces.stderr[-2000:]
assert traces.stdout == TRACES.read_text(), 'domain 1, 4 or 5 accesses differ from checks/data/power-domains-traces.txt'
trace_lines = len(traces.stdout.splitlines())
assert trace_lines > 100

deadlines = run(binary, '--row-deadlines')
assert deadlines.returncode == 0, deadlines.stdout[-2000:] + deadlines.stderr[-2000:]
assert deadlines.stdout.splitlines()[-1].startswith('PASS row deadlines')

service = out / 'service'
link([models['power-domains-service.c'], *objects.values()], service)
result = run(service)
assert result.returncode == 0, result.stdout[-2000:] + result.stderr[-2000:]
assert result.stdout.splitlines()[-1].startswith('PASS PMIC service task')

refused = []
text = (ROOT / OWNER_SOURCE).read_text()
checker = result_cache.checker(Path(__file__), ROOT / 'checks/harness.py',
                               *(ROOT / name for name in CHECK_INPUTS if name.startswith('checks/')),
                               extra=(result_cache.compiler(CLANG, flags), VENDOR_SHA256, BINDING_SHA256))
for i, (old, new, name) in enumerate(MUTANTS):
    assert text.count(old) == 1, (name, old)
    mutated = text.replace(old, new)

    def control():
        root = out / 'mutants' / str(i)
        (root / OWNER_SOURCE).parent.mkdir(parents=True)
        (root / OWNER_SOURCE).write_text(mutated)
        mutant = root / 'pck'
        owner = compile_unit(root / OWNER_SOURCE, root / 'owner.o', strict=False)
        link([models['power-domains-pck.c'], *(owner if unit == OWNER_SOURCE else obj for unit, obj in objects.items())], mutant)
        failed = [mode for mode in ([], ['--domain2'], ['--domain3'], ['--domains-0-10'])
                  if run(mutant, *mode).returncode != 0]
        assert failed, ('mutant survived', name)
        return dict(mutant=name, failed=[' '.join(m) or 'whole model' for m in failed])

    verdict, reused = result_cache.control(verdicts, result_cache.key(checker, old, new, mutated), control)
    refused.append(dict(verdict, recorded=reused))

summary = dict(vendor_sha256=VENDOR_SHA256, domain2_delay_row=[f'{a:#x}={v:#x}' for a, v in written],
               domain2_policy=f'{policy[0]:#010x}', slow_record=record, measured_record=measured,
               unchanged_trace_lines=trace_lines, mutants_refused=refused,
               inputs={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS})
(out / 'result.json').write_text(json.dumps(summary, indent=1) + '\n')
print(f'PASS power-domain owner models: domains 1, 4 and 5 with {trace_lines} accesses as committed, '
      f'domain 2 programmed as the vendor VE_DEC row, domains 0 and 10 as its VI and VO1 rows, the service task, {len(refused)} mutants refused ({sum(r["recorded"] for r in refused)} by their recorded verdicts)')
