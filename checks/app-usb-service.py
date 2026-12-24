#!/usr/bin/env python3
"""Compile and exercise the real USB class broker (apps/os/usb-service.c) on the host.

The fixture supplies application liveness, host startup and held memory. It checks
startup, stop, device loss, borrowed payloads, cancellation, input detach and
overflow, and the release of serial buffers and camera frames."""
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
                         defines=['SUNSTONE_USB_AUDIO=1'], includes=includes, shim=False)
subprocess.run([str(broker)], check=True, env=environment())
print('PASS: USB service open, stop refusal, absent devices, pending, borrowed payloads, disconnect and explicit release; camera mode selection, microphone loss and restart')
