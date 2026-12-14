#!/usr/bin/env python3
"""Helper of the linked OS model of checks/cpu-npu-integration.py: the NPU device state. The success terminal this
module once executed, the ROM return, no longer exists: the OS ends with the stop routine (apps/os/cpu-return.c), whose
last classes checks/os-cpu-return-services.py executes.
"""

# The NPU's open takes its device state (startup, runtime and task control blocks) from the unified ledger (device_take
# in apps/os/npu.c), and `npu` holds its address. The models place it in mapped image RAM above the image's device pool
# and below the fixtures at 0x41f00000.
NPU_DEVICE = 0x41e00000


def npu_device(model, symbols, layout, npu):
    """Install the NPU device state of an opened NPU; return its address."""
    assert symbols['__device_pool_end'] <= NPU_DEVICE, 'the image reaches the modeled NPU device state'
    assert layout.sizes['os_npu_device'] <= 0x41f00000 - NPU_DEVICE
    model.put64(npu + layout.layouts['os_npu_application']['device'], NPU_DEVICE)
    return NPU_DEVICE
