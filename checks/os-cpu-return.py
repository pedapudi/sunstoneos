#!/usr/bin/env python3
"""Helpers of the linked OS models (checks/os-cpu-return-services.py, os-cpu-return-entry-owner.py, cpu-npu-integration.py):
the service grants of a returning session and the NPU device state. The success
terminal this module once executed, the ROM return, no longer exists: a returning session ends with the stop routine
(apps/os/cpu-return.c), which checks/resident-linked.py executes.
"""
import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('os_return_records', ROOT / 'apps/os/host.py')
records = importlib.util.module_from_spec(spec)
spec.loader.exec_module(records)
# A granted admission takes the NPU's device state (startup, runtime and task control blocks) from the unified ledger
# (device_take in apps/os/npu.c), and `npu` holds its address. The models place it in mapped image RAM above the image's device
# pool and below the fixtures at 0x41f00000.
NPU_DEVICE = 0x41e00000
GRANTS = {name: 1 << int(bit, 0) for name, bit, _ in records.abi.os_service_rows('OS_GRANT_ROWS')}


def service_grants(image):
    """Service records of the linked CPU/NPU return fixtures: the CPU clock grant, which every returning session carries
    (apps/os/admission.c), and the NPU when the application uses it (it links an NPU entry point)."""
    return (GRANTS['NPU'] if records.abi.uses_npu(image.symbols) else 0) | GRANTS['CPU_CLOCK']


def npu_device(model, symbols, layout, npu):
    """Install the NPU device state of a session that grants the NPU; return its address."""
    assert symbols['__device_pool_end'] <= NPU_DEVICE, 'the image reaches the modeled NPU device state'
    assert layout.sizes['os_npu_device'] <= 0x41f00000 - NPU_DEVICE
    model.put64(npu + layout.layouts['os_npu_application']['device'], NPU_DEVICE)
    return NPU_DEVICE
