#!/usr/bin/env python3
"""Run EDID parsing and DisplayPort AUX acquisition with a modeled sink."""
import argparse
from pathlib import Path
import subprocess

from harness import CLANG, SANITIZE, environment

GATE_RUNS = [['--output', '{output}']]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
binary = args.output / 'display-edid'
root = Path(__file__).resolve().parents[1]
sources = ['checks/display-edid.c', 'drivers/display/sunstone_edid.c',
           'drivers/display/sunstone_connector.c', 'drivers/display/a733_hdmi.c',
           'drivers/display/a733_display_modes.c', 'drivers/display/a733_hdmi_phy.c',
           'drivers/display/a733_tcon_tv.c']
env = environment()
env['TMPDIR'] = str(args.output.resolve())
subprocess.run([str(CLANG), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                '-Wno-misleading-indentation', *SANITIZE, '-ffunction-sections',
                '-fdata-sections', '-Iinclude', *sources, '-Wl,--gc-sections',
                '-o', str(binary)], check=True, cwd=root, env=env)
subprocess.run([str(binary)], check=True, env=env)
