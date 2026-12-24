#!/usr/bin/env python3
"""Check the display service (apps/os/display.c) against a model of HDMI, TCON TV0 and the display engine."""
import argparse
from pathlib import Path
import shutil
import subprocess

from host_rtos import KERNEL

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/display-audio.h', 'apps/os/display-audio-if.h',
                'include/sunstone_audio_stream.h', 'include/sunstone_app.h', 'include/sunstone_storage.h',
                'drivers/display/sunstone_connector.c', 'drivers/display/a733_display_modes.c',
                'drivers/display/a733_dsi_phy.c', 'drivers/display/a733_dsi_video.c', 'drivers/display/a733_tcon_lcd.c',
                'include/a733_display_modes.h', 'include/a733_dsi_phy.h', 'include/a733_dsi_video.h', 'include/a733_tcon_lcd.h',
                'drivers/usb/a733_typec.c', 'include/a733_typec.h', 'include/a733_typec_pd.h', 'apps/os/device-boot.h', 'apps/display-test/main.c', 'apps/os/display.c', 'apps/os/display-power.c', 'apps/os/display-power.h', 'apps/os/device-owner.h', 'checks/inline-owner.h', 'apps/os/large-dma.h', 'apps/os/de-sys.c',
                'checks/usb-diagnostic-protocol/include/semphr.h', 'apps/os/iommu.h', 'apps/os/iommu-space.h',
                'include/sunstone_display_service.h', 'include/sunstone_display.h', 'drivers/display/sunstone_edid.c',
                'include/a733_pmic.h', 'include/a733_power_domain_row.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'display-service'
    common = [compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
              '-ffunction-sections', '-fdata-sections', '-Iinclude']
    provider = args.output.resolve() / 'display-power.o'
    subprocess.run([*common, '-DSUNSTONE_A733_OS=1', '-DSUNSTONE_BOARD_APPLICATION=1', '-Ichecks/host',
                    '-I' + str(KERNEL / 'include'), '-Iapps/os', '-Iapps/os/config', '-Iplatform/a733-smp-cached',
                    '-Idrivers/usb', '-Inetwork/include', '-Iplatform/qemu-smp', '-c', 'apps/os/display-power.c',
                    '-o', str(provider)], cwd=ROOT, check=True)
    # Use the real mapping and cache adapter with the fixture's modeled supply and domain.
    subprocess.run([*common, '-Ichecks/usb-diagnostic-protocol/include', 'checks/display-service.c', str(provider),
                    *(file for file in CHECK_INPUTS if file.startswith('drivers/display/a733_') and file.endswith('.c')),
                    'drivers/display/sunstone_connector.c', 'drivers/usb/a733_typec.c',
                    '-Wl,--gc-sections,--allow-multiple-definition', '-o', str(exe)], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()


if __name__ == '__main__':
    main()
