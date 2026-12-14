#!/usr/bin/env python3
"""Helpers of the linked OS models (checks/os-cpu-return-services.py, os-cpu-return-entry-owner.py, cpu-npu-integration.py):
the service grants of a returning session, the NPU device state and the pages the board maps for EL1 alone. The success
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


class KernelPages:
    """Model mixin: the pages that the board maps for EL1 alone.

    The application's task runs at EL0 on the board. Its address space maps the image and its own regions, the NPU pool among
    them, but not the kernel's ledger pages: the NPU's device state (device_take in apps/os/npu.c) and the runtime's EL1
    metadata (the slot, plan, layout and tensor tables, apps/os/npu.c meta_allocate). A model maps every page it uses, so an EL0
    access there passes in the model and faults on the board, as run 1793936685988479024-ab3ea6c2 did in ss_finish. A model
    names those ranges with kernel_only, sets el0 while it runs code of the application's task, and fails the call in which
    that code touched one (el0_touched)."""
    el0 = False

    def el1_hook(self, layout):
        # os_task_at_el1 (apps/os/application.c) reads bit 56 of the board's task register, which is clear in every task of
        # the application. The model answers from el0.
        self.hooks[layout.address('os_task_at_el1')] = lambda: 0 if self.el0 else 1

    def kernel_only(self, low, high):
        self.__dict__.setdefault('kernel_ranges', []).append((low, high))

    def note_el0(self, address):
        if self.el0 and any(low <= address < high for low, high in self.__dict__.get('kernel_ranges', ())):
            from unicorn.arm64_const import UC_ARM64_REG_PC
            self.__dict__.setdefault('el0_hits', []).append((address, self.uc.reg_read(UC_ARM64_REG_PC)))

    def el0_touched(self, name):
        hits = self.__dict__.pop('el0_hits', [])
        assert not hits, ('the application task touched kernel-only pages', name, ['%#x at pc %#x' % hit for hit in hits[:4]])

    def read(self, uc, access, address, size, value, unused):
        super().read(uc, access, address, size, value, unused)
        self.note_el0(address)

    def write(self, uc, access, address, size, value, unused):
        super().write(uc, access, address, size, value, unused)
        self.note_el0(address)
