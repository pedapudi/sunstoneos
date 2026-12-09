#!/usr/bin/env python3
"""Run the encoder cold-start model on the actual power-domain owner, with PLL_VE1 at 624 MHz, and refuse its mutants.

checks/a733-video-encode-cold.c composes the actual encoder binding (a733_video_encoder_open and
a733_video_encoder_close), the real clock and PCK ownership managers and the actual PMIC provider, rail ledger and
power-domain owner (checks/power-domains-model.h, with PCK domain 3 in the owner model's PPU words) with a register model
of the CCU, the published nonsecure boot ROM, the GIC and the encoder window. The model starts from the port 3-3 FEL words
(gates 0x5c0 0x110103ff, 0x5e0 0xf1055803, 0x5e4 0x4; PLL_VE1 0x41205600) and asserts the exact write sequence that the
vendor order and the PLL layout give, with every read through the native read allowlist and every CCU write through the
native write rule. Further cases: domain 3 adopted ON, PLL_VE1 adopted running or left enabled with its output closed,
refusals before any write, a PLL that never locks closed by the fault close, a LOCK drop, and the write rule's consumer
table. Each mutant changes one text in one driver source; the model must fail with it.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from harness import CLANG, SANITIZE, environment

sys.dont_write_bytecode = True
GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
ROM = Path.home() / '.cache/sunstoneos/sources/brom/ns-brom.bin'
ROM_SHA256 = '95be69c916846a8259578565f3193a6b9ab0625294d5374f3dc6c2f667fc6169'
SOURCES = ['drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c',
           'drivers/video/a733_video_encode_platform.c', 'drivers/video/a733_video_unit.c',
           'drivers/gpu/a733_gpu_resources.c', 'drivers/clock/a733_clock_leases.c', 'drivers/power/a733_pmic.c',
           'drivers/power/a733_rail_leases.c', 'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
           'drivers/power/a733_pmic_consumer.c', 'drivers/gpu/a733_gpu_power.c', 'drivers/power/a733_power_domains.c']
CHECK_INPUTS = ['drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c',
                'drivers/video/a733_video_encode_platform.c', 'drivers/video/a733_video_unit.c',
                'drivers/gpu/a733_gpu_resources.c', 'drivers/clock/a733_clock_leases.c', 'drivers/power/a733_pmic.c',
                'drivers/power/a733_rail_leases.c', 'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
                'drivers/power/a733_pmic_consumer.c', 'drivers/gpu/a733_gpu_power.c', 'drivers/power/a733_power_domains.c',
                'checks/a733-video-encode-cold.c', 'checks/power-domains-model.h', 'checks/a733-pmic.c',
                'include/a733_pll_lock.h', 'include/a733_video_jpeg_encode.h', 'include/a733_video_encode_platform.h', 'include/a733_video_unit.h',
                'include/a733_power_domains.h', 'include/a733_power_domain_row.h', 'include/a733_power_domains_native.h']
ENC = 'drivers/video/a733_video_encode_platform.c'
UNIT = 'drivers/video/a733_video_unit.c'
MUTANTS = [
    (ENC, '    return update(u,CCU+0xa8c,RESET,RESET)&&update(u,CCU+0xa8c,BUS,BUS)&&a733_video_unit_pll_start(u);',
     '    return update(u,CCU+0xa8c,BUS,BUS)&&update(u,CCU+0xa8c,RESET,RESET)&&a733_video_unit_pll_start(u);',
     'bus gate before the reset release'),
    (ENC, '    if(!open_mclk(p))return 0;\n    for(unsigned i=0;i<3;++i)if(rd(u,CCU+gate[i],&p->cold.gates[i])!=1)return 0;',
     '    for(unsigned i=0;i<3;++i)if(rd(u,CCU+gate[i],&p->cold.gates[i])!=1)return 0;', 'no 0x5e4 open'),
    (ENC, '    p->cold.mclk_written=old|MCLK_KEY;', '    p->cold.mclk_written=old|BIT(1);', '0x5e4 opened without the key value'),
    (ENC, '    for(unsigned i=0;i<3;++i)if(!(p->cold.gates[i]&u->desc->mbus[i]))return 0;\n', '', 'critical gates not required'),
    (ENC, 'return a733_video_unit_pll_open(u)&&update(u,CCU+0xa80,BIT(31),BIT(31))',
     'return update(u,CCU+0xa80,BIT(31),BIT(31))&&a733_video_unit_pll_open(u)', 'module gate before the PLL output gate'),
    (ENC, '            if(s==A733_POWER_ROW_PENDING)return 0;\n            if(s!=A733_POWER_ROW_ON)return fail(u);',
     '            if(s==A733_POWER_ROW_PENDING&&0)return 0;\n            if(s!=A733_POWER_ROW_ON&&s!=A733_POWER_ROW_PENDING)return fail(u);', 'writes before the ON answer'),
    (ENC, '            if(!p->rom_checked){if(!a733_video_unit_rom_matches(u))return fail(u);p->rom_checked=1;}',
     '            p->rom_checked=1;', 'no ROM identity check'),
    (ENC, "    return update(u,CCU+0xa80,BIT(31),0)&&update(u,CCU+0xa8c,BUS,0)&&update(u,CCU+0xa8c,RESET,0)&&\n        a733_video_unit_pll_stop(u);",
     "    return a733_video_unit_pll_stop(u)&&update(u,CCU+0xa80,BIT(31),0)&&update(u,CCU+0xa8c,BUS,0)&&\n        update(u,CCU+0xa8c,RESET,0);", 'PLL stopped before the module gate closes'),
    (ENC, "    return update(u,CCU+0xa80,BIT(31),0)&&update(u,CCU+0xa8c,BUS,0)&&update(u,CCU+0xa8c,RESET,0)&&",
     "    return update(u,CCU+0xa80,BIT(31),0)&&update(u,CCU+0xa8c,RESET,0)&&update(u,CCU+0xa8c,BUS,0)&&", 'reset asserted before the bus gate closes'),
    (ENC, '        a733_video_unit_rmw(u,VE+0x804,0x11,0x11,&p->cold.vcu[0])&&a733_video_unit_rmw(u,VE+0x804,0x11,0,&p->cold.vcu[1]);',
     '        a733_video_unit_rmw(u,VE+0x804,0x11,0x11,&p->cold.vcu[0]);', 'VCU pulse not cleared'),
    (ENC, '        check(u,CCU+0xa8c,RESET|BUS,0)&&a733_video_unit_irq_quiet(u);', '        a733_video_unit_irq_quiet(u);',
     'entry does not require reset asserted'),
    (ENC, '    if(a==CCU+0xa8c)mask=BIT(16)|BIT(0);', '    if(a==CCU+0xa8c)mask=BIT(18)|BIT(2);', 'reset and bus gate mask is the decoder\'s'),
    (ENC, '{{0xa80,1},{0xa88,0},{0xb00,5}}', '{{0xa80,1},{0xa88,0}}', 'NPU consumer of PLL_VE1 ignored'),
    (ENC, '{{0xa80,1},{0xa88,0},{0xb00,5}}', '{{0xa88,0},{0xb00,5}}', 'encoder consumer of PLL_VE1 ignored'),
    (ENC, '    if(a==CCU+0x5e4&&(value&MCLK_KEY)==MCLK_KEY)mask=MCLK_KEY;', '    if(a==CCU+0x5e4)mask=MCLK_KEY;', '0x5e4 written without the key value'),
    (ENC, '    if(a==CCU+0xa80)mask=BIT(31);', '    if(a==CCU+0xa80)mask=0xffffffffu;', 'module word fully owned'),
    (ENC, "      CCU,CCU+0x220,CCU+0x228,CCU+0x22c,CCU+0x240,CCU+0x248,CCU+0x24c,", "      CCU,CCU+0x220,CCU+0x228,CCU+0x22c,CCU+0x248,CCU+0x24c,", 'PLL_VE1 not readable'),
    (UNIT, 'static uintptr_t pll_address(const struct a733_video_unit *u)\n{return CCU+(ve0(u->desc,u->config.module)?0x220:0x240);}',
     'static uintptr_t pll_address(const struct a733_video_unit *u)\n{(void)u;return CCU+0x220;}', 'PLL_VE0 programmed for the encoder'),
    (UNIT, '    if(u->pll_state==PLL_ADOPTED){u->pll_done=1;return 1;}', '    if(u->pll_state==PLL_ADOPTED){u->pll_done=1;}', 'adopted PLL rewritten'),
    ('include/a733_power_domains_native.h', 'block!=1 && block!=2 && block!=3 && block!=4', 'block!=1 && block!=2 && block!=4',
     'domain 3 outside the owner\'s native allowlist'),
    ('drivers/video/a733_video_jpeg_encode.c', 'if(wr(s,0xb1c,s->status&15)!=1)return -1;s->state=A733_JPEG_ENCODE_ACKED;break;',
     'if(wr(s,0xb1c,0)!=1)return -1;s->state=A733_JPEG_ENCODE_ACKED;break;', 'acknowledgment writes zero'),
    ('drivers/video/a733_video_jpeg_encode.c', 'if((s->status&15)!=1)return fail(s);s->state=A733_JPEG_ENCODE_ACK;break;',
     'if((s->status&15)!=1)return fail(s);s->state=A733_JPEG_ENCODE_COUNT;break;', 'no acknowledgment before the bit count'),
    ('drivers/power/a733_power_domains.c', '    {3,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN3_FAULT,0},\n',
     '    {3,BIT(1),BIT(12),A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN3_FAULT,0},\n', 'domain 3 requires gates the encoder opens'),
    (ENC, '    if(!u->initialized||u->failed||p->quiesced||p->config.start!=A733_VIDEO_COLD_NS_ROM||!d||(u->deadline&&u->deadline!=d))',
     '    if(!u->initialized||u->failed||p->config.start!=A733_VIDEO_COLD_NS_ROM||!d||(u->deadline&&u->deadline!=d))', 'reopen after the close'),
]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output
out.mkdir(parents=True, exist_ok=False)
assert hashlib.sha256(ROM.read_bytes()).hexdigest() == ROM_SHA256, 'published nonsecure ROM differs'
flags = ['-std=c11', '-Wall', '-Wextra', '-O1', '-g', *SANITIZE]
runtime = {**environment(), 'UBSAN_OPTIONS': 'halt_on_error=1', 'ASAN_OPTIONS': 'detect_leaks=0', 'TMPDIR': str(out)}


def build(root, binary, log):
    include = ['-I', root / 'include'] if root != ROOT else []
    units = [root / s if (root / s).exists() else ROOT / s for s in SOURCES]
    strict = ['-Werror'] if root == ROOT else []  # a mutant may leave a variable unused
    result = subprocess.run(list(map(str, [CLANG, *flags, *strict, *include, '-I', ROOT / 'include', '-I', ROOT / 'checks', *units,
                                           ROOT / 'checks/a733-video-encode-cold.c', '-o', binary])),
                            capture_output=True, text=True, env=runtime)
    log.write_text(result.stdout + result.stderr)
    assert result.returncode == 0, log.read_text()[-2000:]


def model(binary):
    return subprocess.run(list(map(str, [binary, ROM])), capture_output=True, text=True, env=runtime)


binary = out / 'cold'
build(ROOT, binary, out / 'build.log')
result = model(binary)
(out / 'cold.log').write_text(result.stdout + result.stderr)
assert result.returncode == 0, result.stderr[-2000:]
lines = result.stdout.splitlines()
assert lines[-1].startswith('PASS: encoder cold start on the actual power-domain owner'), lines[-1]
refused = []
for i, (path, old, new, name) in enumerate(MUTANTS):
    text = (ROOT / path).read_text()
    assert text.count(old) == 1, (name, old)
    root = out / 'mutants' / str(i)
    (root / Path(path).parent).mkdir(parents=True)
    (root / path).write_text(text.replace(old, new))
    mutant = root / 'cold'
    build(root, mutant, root / 'build.log')
    run = model(mutant)
    (root / 'run.log').write_text(run.stdout + run.stderr)
    assert run.returncode != 0, ('mutant survived', name)
    refused.append(dict(source=path, mutant=name))
record = dict(rom_sha256=ROM_SHA256, cases=lines[:-1], mutants_refused=refused,
              inputs={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS})
(out / 'result.json').write_text(json.dumps(record, indent=1) + '\n')
print(f'PASS video encoder cold start on the power-domain owner: PLL_VE1, domain 3, vendor order, {len(refused)} mutants refused')
