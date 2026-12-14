#!/usr/bin/env python3
"""Compile and exercise the real USB class broker (apps/os/usb-service.c) on the host.

The broker is compiled against the OS's own headers; the fixture (checks/app-usb-service.c) supplies the application's
liveness, the stop flag, the USB host service's open and the held memory. It checks that a stop refuses the class calls
and that the first admitted call opens the USB host; that a class with no device attached answers SS_USB_NO_DEVICE at
once and -1 after its device has gone; and the leases, borrowed payloads, cancels, input epochs and overflow, camera
pinning, and the retirement that releases them."""
from pathlib import Path
import argparse
import subprocess
import host_rtos
from harness import environment
GATE_RUNS = [["--output", "{output}"]]
ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
OUT = parser.parse_args().output
OUT.mkdir(parents=True, exist_ok=False)
# The OS headers need the platform's boot.h and the FreeRTOS headers; nothing of the kernel is linked or run.
includes = [ROOT / 'platform/a733-smp-cached', ROOT / 'apps/os', ROOT / 'apps/os/config']
broker = host_rtos.build(OUT, ['apps/os/usb-service.c', 'drivers/usb/host/uvc.c', 'checks/app-usb-service.c'], 'broker',
                         includes=includes, shim=False)
subprocess.run([str(broker)], check=True, env=environment())
print('PASS: USB service open, stop refusal, absent devices, pending, borrowed payloads, disconnect and explicit release; camera modes listed largest first and selected')
