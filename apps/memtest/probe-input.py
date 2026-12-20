#!/usr/bin/env python3
"""Create a CPU-only memtest input; establishes no physical authority.

Without --march the input selects the data-line, address-line and page-signature
tests with an 18 s budget. With --march it adds March C- over the whole tested
map (0x4400_0000-0x3_4000_0000, no exclusions) in one run, with a 150 s budget.
That budget is a ceiling, not a length: the run ends when the march ends. It is
2.1 times the 71 s the cost model gives for the whole map (136,000 ticks per MiB
of the 24 MHz counter, 12,224 MiB, plus 1.5 s measured for the scan, signature,
data-line and address-line tests), and it leaves 30 s of the runner's default
180 s limit (--run-seconds) for the image to return. The board watchdog does not
bound the run: the image renews it every 200 ms or sooner."""
import argparse
import importlib.util
from pathlib import Path
spec=importlib.util.spec_from_file_location('memtest_probe_input',Path(__file__).with_name('check.py'))
host=importlib.util.module_from_spec(spec);spec.loader.exec_module(host)
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--output',type=Path,required=True)
p.add_argument('--sequence',type=int,default=1)
p.add_argument('--march',action='store_true',help='add March C- over the whole tested map')
p.add_argument('--budget',type=int,help='seconds; default 18, or 150 with --march')
p.add_argument('--seed',type=lambda v:int(v,0),default=0x1234567812345678)
a=p.parse_args()
if a.budget is None:a.budget=150 if a.march else 18
if not 1<=a.budget or not 0<a.sequence<2**64:p.error('Use a positive sequence and a budget of at least 1 second.')
mask=7|(host.MASK['march'] if a.march else 0)
contract=host.make_contract(a.sequence,mask,a.seed,a.budget*host.COUNTER_HZ,
                            (host.FIRST_BLOCK,host.END_BLOCK) if a.march else (0,0),[])
a.output.parent.mkdir(parents=True,exist_ok=True)
with a.output.open('xb') as f:f.write(bytes(contract))
print(a.output)
