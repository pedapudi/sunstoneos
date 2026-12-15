#!/usr/bin/env python3
"""Check that an idle Wi-Fi station keeps its association (checks/wifi-idle.c)."""
import argparse
from pathlib import Path
from host_rtos import build, run

CHECK_INPUTS = ['drivers/net/aic8800_netdev.c', 'include/aic8800_netdev.h', 'include/aic8800_wifi.h', 'network/reorder.c',
                'network/reorder.h', 'network/net.h', 'checks/wifi-idle.c']
GATE_RUNS = [['--output', '{output}']]

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    result = run(build(args.output, ['drivers/net/aic8800_netdev.c', 'network/reorder.c', 'drivers/net/aic8800_frame_trace.c',
                 'checks/wifi-idle.c'], 'wifi-idle'))
    print(result.stdout, end='')
    if result.returncode:
        raise SystemExit(result.stderr or result.returncode)
