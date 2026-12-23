#!/usr/bin/env python3
"""Compare the rates that the I2S0 binding admits with the pinned vendor tables.

Usage: i2s-rates-reference.py --output DIR [--i2s DIR] [--platform DIR]

--i2s holds the vendor audio controller (snd_sunxi_i2s.c) and --platform the
A733 clock setup (snd_sun60iw2_i2s.c) and CCU (ccu-sun60iw2.c); they default
to the i2s and i2s-platform directories of the pinned vendor sources.

Compare the selected clock and exact divisors for both rate families.
"""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
VENDOR = Path.home() / '.cache/sunstoneos/sources'
CHECK_INPUTS = ['drivers/audio/a733_i2s.c', 'include/a733_i2s.h', 'apps/os/audio.c']

SOURCES = {'snd_sunxi_i2s.c': 'd3446ec1e11a3fd69d53161f5612a0155e43391ee14569f1fecf942d7daec3a3',
           'snd_sun60iw2_i2s.c': '0dc8d0c0912fced3dac450ffd98f5694bf0146e7608c922e6a562e6e7ed795d5',
           'ccu-sun60iw2.c': '1d32bb8555f8ff205d35210f638f9d42cc28aa9295c46963aa1c810d47b06d77'}


def read(directory, name):
    raw = (Path(directory) / name).read_bytes()
    assert hashlib.sha256(raw).hexdigest() == SOURCES[name], name
    return raw.decode()


def vendor_families(i2s, platform):
    """{module clock Hz: sorted rates} from the vendor rate switch, after
    checking which PLL serves each family."""
    families = {}
    body = re.search(r'switch \(dts->clk_mode_lrck_freq\) \{(.*?)default:', read(i2s, 'snd_sunxi_i2s.c'), re.S)[1]
    for cases, freq in re.findall(r'((?:\s*case \d+:)+)\s*freq2 = (\d+);', body):
        families[int(freq)] = sorted(int(c) for c in re.findall(r'case (\d+):', cases))
    assert sorted(families) == [22579200, 24576000], families
    clock = read(platform, 'snd_sun60iw2_i2s.c')
    assert re.search(r'if \(freq_in % 24576000 == 0\) \{\s*if \(clk_set_parent\(clk->clk_i2s, clk->clk_pll_audio1_div5\)', clock)
    assert re.search(r'\} else \{\s*if \(clk_set_parent\(clk->clk_i2s, clk->clk_pll_audio0_4x\)', clock)
    ccu = read(platform, 'ccu-sun60iw2.c')
    audio0 = re.search(r'pll_audio0_4x_sdm_table\[\] = \{(.*?)\};', ccu, re.S)[1]
    assert re.search(r'\.rate = 90316800,\s*\.pattern = 0x[0-9A-Fa-f]+', audio0), audio0
    assert 90316800 == 4 * 22579200
    return families


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--i2s', type=Path, default=VENDOR / 'i2s')
    parser.add_argument('--platform', type=Path, default=VENDOR / 'i2s-platform')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    families = vendor_families(args.i2s, args.platform)
    probe = args.output / 'i2s-rates-scan.c'
    binary = args.output / 'i2s-rates-scan'
    probe.write_text(r'''
#include <stdio.h>
#include "a733_i2s.h"
int main(void) {
    for (uint32_t r = 8000; r <= 192000; ++r) {
        struct a733_i2s_format f = {a733_i2s_module_hz(r), r, 0, 16u, 32u, 1u, 0};
        struct a733_i2s_plan p;
        if (a733_i2s_plan(&f, &p)) printf("%u %u\n", f.module_hz, r);
    }
    return 0;
}
''')
    subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I' + str(ROOT / 'include'), str(probe), str(ROOT / 'drivers/audio/a733_i2s.c'),
                    '-o', str(binary)], check=True)
    log = subprocess.run([str(binary)], check=True, capture_output=True, text=True).stdout
    (args.output / 'rates.log').write_text(log)
    observed = {clock: [] for clock in families}
    for line in log.splitlines():
        clock, rate = map(int, line.split())
        observed[clock].append(rate)
    assert observed == families, (observed, families)
    print('PASS I2S0 rates', observed)


if __name__ == '__main__':
    main()
