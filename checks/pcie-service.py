#!/usr/bin/env python3
"""Check the PCIe and NVMe services (apps/os/pcie.c, nvme.c) against a model of the root port, its PHY and a drive."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/device-boot.h', 'apps/os/pcie.c', 'apps/os/pcie.h', 'apps/os/nvme.c', 'apps/os/device-owner.h', 'checks/inline-owner.h', 'include/sunstone_pcie.h',
                'include/sunstone_nvme.h', 'include/a733_pcie_phy.h', 'drivers/pci/a733_pcie_phy_table.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'pcie-service'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include', 'checks/pcie-service.c', 'drivers/pci/a733_pcie_phy_table.c', '-o', str(exe)],
                   cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()


if __name__ == '__main__':
    main()
