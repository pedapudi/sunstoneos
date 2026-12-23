#!/usr/bin/env python3
"""Check each OS service's interrupt route against where its owner may run (docs/designs/service-placement.md).

The route table (a733_irq_routes, apps/os/image-tables.c) of every given linked OS image is read entry by
entry, and each entry's handler is classed by its owner:

- A movable owner may run on any core of the build's service mask (A733_SMP_SERVICE_MASK), because it and its handler
  exclude each other across cores. Its interrupt must be routed to the service core, core 0, which every service mask
  holds, so that a handler never runs on a core the mask leaves to the application.
- An owner bound to core 0 excludes its handler only on its own core (I2C, serial), or has no measured reason to move
  (RTC). Its interrupt must be routed to core 0, and the affinity its start function passes to the task creator
  must be core 0 alone. The images built with the service mask spread over cores 0 to 3 (core 5 is the network
  owner's, core 4 the applications') make an owner that takes the service mask visible as 0xf.
- The radio owner, the network owner, runs on A733_SMP_NETWORK_CORE, the service core or the core 5 that a build
  starting the network dedicates to it. UART1's interrupt goes to that core, for the Bluetooth service it runs. The
  radio module's interrupt goes to that core too, or to the service core in a build that measures the cross-core wake
  (SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE); a733_radio_events_begin requires the route.
- An owner bound to a device core (the NPU service) is checked where its binding is made: os_npu_irq_bind and
  checks/latency-npu.py.

A handler in none of these classes is refused, so a new interrupt owner must be classed here with its reason. Four
refusal cases run on the facts read from the images: a movable owner's route moved to core 3, a core-0 owner created on
the service mask, the radio's route moved to an application core, and an unclassed handler. Each must be refused."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import sys

from elftools.elf.elffile import ELFFile

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}', '--image', '{elf:ret-g2d}', '--image', '{elf:ret-vdec}', '--image', '{elf:ret-venc}', '--image', '{elf:ret-rtc}',
              '--image', '{elf:ret-serial}', '--image', '{elf:card-profile}', '--image', '{elf:ret-gpu}',
              '--image', '{elf:ret-npu-load}', '--image', '{elf:os-deadline-owners}', '--image', '{elf:ret-radio-scan}',
              '--image', '{elf:ret-rtc-spread}', '--image', '{elf:ret-serial-spread}']]
OBJDUMP = '/usr/lib/llvm-21/bin/llvm-objdump'
# The OS wrapper adds an address-space argument before the FreeRTOS arguments.
# AAPCS64 puts the ninth argument at the caller's SP instead of in a register.
CREATION_AFFINITY = {'os_guarded_task_create_runtime': '6', 'xTaskCreateStaticAffinitySet': '7', 'os_task_create_static_affinity_set': None}
STACK_ARGUMENT = re.compile(r'([wx]\d+),\s*\[sp(?:,\s*#(?:0x)?0)?\]$')
SERVICE_CORE = 0
# The cores that may carry the radio owner and its interrupt: the service core, or the network core (cmake/service-mask.cmake).
RADIO_CORES = (SERVICE_CORE, 5)
# Owners whose exclusion with their handler holds across cores (the handler-exclusion column of the design's table).
MOVABLE = {
    'os_thermal_irq': 'kernel critical section on both sides',
    'board_host_irq': 'kernel critical section on both sides (USB2 with its interrupt)',
    'os_sd_irq': 'atomics; the owner waits for INTID 193 to be masked and inactive before it reconfigures the controller',
    'os_g2d_irq': 'kernel critical section around the handler and the owner\'s timeout disarm',
    'os_video_decode_irq': 'atomics and a distributor mask; the owner runs on the elastic A55 pool',
    'os_video_encode_irq': 'atomics and a distributor mask; the owner runs on the elastic A55 pool',
    'os_deinterlace_irq': 'atomics and a distributor mask; release() disables INTID 84 before gating clocks, and the owner runs on the elastic A55 pool',
}
# Owners bound to core 0, with the start function whose task creation the check reads (None: pinned elsewhere).
CORE0 = {
    'os_rtc_irq': ('os_rtc_start', 'alarms are rare; moving it changes nothing measurable'),
    'os_ce_irq': ('os_ce_start', 'bound to core 0: apps/os/ce.c checks portGET_CORE_ID() against INTID 200\'s route'),
    'os_dma0_irq': ('os_dma_start', 'bound to core 0: apps/os/dma.c checks portGET_CORE_ID() against INTID 143\'s route and serves DMA0 ch0 (I2S0) and ch1 (RAM copy)'),
    'os_i2c_irq_': ('os_i2c_start', 'the owner\'s critical section excludes its handler only on the same core'),
    'os_serial_irq_': ('os_serial_start', 'the owner\'s critical section excludes its handler only on the same core'),
    'os_adc_irq': ('os_adc_start', 'the handler and the owner share only atomics; the owner was placed with its route, '
                   'as every device owner of apps/os/device-owner.h is'),
    'os_spi_irq_': ('os_spi_start', 'the owner stops a timed-out transfer inside its critical section, which excludes the '
                    'handler only on the same core'),
    'os_pcie_irq': ('os_pcie_launch', 'the handler reads the live flag and the INTx mask the owner sets before it, and alone '
                    'acknowledges the SII status; the owner was placed with its route'),
    'os_camera_irq': ('os_camera_launch', 'the owner takes and releases frame slots inside its critical section, which '
                      'excludes the handler only on the same core'),
    'os_camera_i2c_irq': ('os_camera_launch', 'the sensor bus engine is the owner\'s between transfers, and the handler '
                          'reaches it only while a transfer the owner started is live'),
    'os_display_irq': ('os_display_launch', 'the owner and the handler both write TCON TV0\'s interrupt register; on one '
                       'core the handler runs only between the owner\'s single writes, and both clear the enable once live '
                       'is clear'),
    'os_hio_irq': ('os_hio_start', 'the owner\'s pin-manager calls and the handler share only atomics and the status register, which the handler alone acknowledges'),
    'os_usb0_irq': (None, 'the owner rearms only after its handler returned on the same core; apps/os/main.c pins it there'),
    'os_typec_irq': (None, 'the Type-C provider rearms only after its handler returned on the same core; apps/os/main.c pins it '
                     'and the power task there'),
    'os_gpu_queue_irq': (None, 'os_gpu_queue_start_entry starts the GPU worker on the service core, which keeps the GPU\'s '
                         'interrupt work off the application\'s cores'),
}
RADIO = {
    'os_radio_irq': 'the handler and the owner exclude each other across cores (the kernel\'s interrupt lock around the '
                    'masked and pending state, atomics for the rest); a733_radio_events_begin requires the route on '
                    'A733_SMP_RADIO_IRQ_CORE and the owner inside A733_SMP_RADIO_OWNER_MASK',
    'os_bluetooth_irq': 'the Bluetooth controller service runs on the radio owner; its handler and serve() exclude each '
                        'other across cores via the kernel critical section, with INTID 35 routed to A733_SMP_BLUETOOTH_IRQ_CORE',
}
DEVICE = {
    'os_npu_irq': 'bound to the application\'s NPU core (ss_npu_core): os_npu_irq_bind and checks/latency-npu.py compare route and owner',
    'os_hw_facts_irq': 'the hardware-facts probe takes the line itself; no service owns it',
}


def classify(handler):
    if handler in MOVABLE:
        return 'movable', MOVABLE[handler]
    for prefix, (_, reason) in CORE0.items():
        if handler == prefix or (prefix.endswith('_') and handler.startswith(prefix)):
            return 'core0', reason
    if handler in RADIO:
        return 'radio', RADIO[handler]
    if handler in DEVICE:
        return 'device', DEVICE[handler]
    return None, None


def routes(elf_path):
    """{intid: (core, handler name)} of the image's route table."""
    with open(elf_path, 'rb') as f:
        elf = ELFFile(f)
        symbols = list(elf.get_section_by_name('.symtab').iter_symbols())
        table = next(s for s in symbols if s.name == 'a733_irq_routes')
        names = {s['st_value']: s.name for s in symbols if s['st_info']['type'] == 'STT_FUNC' and s.name}
        address, size = table['st_value'], table['st_size']
        for segment in elf.iter_segments():
            if segment['p_type'] == 'PT_LOAD' and segment['p_vaddr'] <= address < segment['p_vaddr'] + segment['p_filesz']:
                data = segment.data()[address - segment['p_vaddr']:address - segment['p_vaddr'] + size]
                break
        else:
            raise AssertionError('the route table is not in a loaded segment of %s' % elf_path)
    rows = [struct.unpack_from('<HBB4xQ', data, at) for at in range(0, size, 16)]
    return {intid: (core, names.get(entry, '%#x' % entry)) for intid, core, _, entry in rows}


def creation_affinities(elf, function):
    """Decode the constant affinity arguments of the linked task creation calls."""
    done = subprocess.run([OBJDUMP, '-d', '--no-show-raw-insn', '--disassemble-symbols=' + function, str(elf)],
                          capture_output=True, text=True, check=True)
    rows = [(m.group(1), m.group(2)) for m in
            (re.match(r'^ *[0-9a-f]+:\s+(\S+)\s*(.*?)\s*(?://.*)?$', line) for line in done.stdout.splitlines()) if m]
    assert rows, '%s has no %s' % (elf, function)
    found = []
    for i, (op, args) in enumerate(rows):
        match = re.search(r'<([^<>]+)>$', args) if op == 'bl' else None
        if not match or match[1] not in CREATION_AFFINITY:
            continue
        register = CREATION_AFFINITY[match[1]]
        value = None
        for back_op, back_args in reversed(rows[:i]):
            if back_op in ('bl', 'blr', 'ret', 'b', 'br', 'cbz', 'cbnz', 'tbz', 'tbnz') or back_op.startswith('b.'):
                break
            parts = [a.strip() for a in back_args.split(',')]
            if register is None:
                if parts[0] == 'sp':
                    break
                store = STACK_ARGUMENT.fullmatch(back_args)
                if back_op in ('str', 'stur') and store:
                    register = store[1][1:]
                continue
            if parts[0] in ('w' + register, 'x' + register):
                assert back_op == 'mov' and len(parts) == 2 and parts[1].startswith('#'), (
                    '%s sets the affinity by %s %s, which the check does not resolve' % (function, back_op, back_args))
                value = int(parts[1][1:], 0)
                break
        assert value is not None, '%s passes an affinity the check does not find' % function
        found.append(value)
    assert found, '%s creates no task with a recognized affinity argument' % function
    return found


def facts(elf):
    table = routes(elf)
    owners = {}
    for _, handler in table.values():
        kind, _ = classify(handler)
        if kind == 'core0':
            function = next(f for p, (f, _) in CORE0.items() if handler == p or (p.endswith('_') and handler.startswith(p)))
            if function:
                owners[handler] = creation_affinities(elf, function)
    return {'routes': table, 'owners': owners}


def refusals(found):
    """The reasons the image's routes and owners break the placement rule; empty when they hold."""
    out = []
    for intid, (core, handler) in sorted(found['routes'].items()):
        kind, _ = classify(handler)
        if kind is None:
            out.append('INTID %d reaches %s, which no placement class names' % (intid, handler))
        elif kind in ('movable', 'core0') and core != SERVICE_CORE:
            out.append('INTID %d (%s, %s owner) is routed to core %d, not the service core' % (intid, handler, kind, core))
        elif kind == 'radio' and core not in RADIO_CORES:
            out.append('INTID %d (%s) is routed to core %d, neither the service core nor the network core' % (intid, handler, core))
    for handler, affinities in found['owners'].items():
        if any(a != 1 << SERVICE_CORE for a in affinities):
            out.append('the owner of %s is created with affinities %s, not core 0 alone' % (
                handler, ', '.join('%#x' % a for a in affinities)))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, action='append', required=True, help='a linked OS image')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    seen, report = set(), []
    for image in args.image:
        found = facts(image)
        problems = refusals(found)
        assert not problems, '%s: %s' % (image, '; '.join(problems))
        for intid, (core, handler) in sorted(found['routes'].items()):
            kind, reason = classify(handler)
            seen.add(handler)
            report.append('%s INTID %d -> core %d %s (%s: %s)' % (image.name, intid, core, handler, kind, reason))
        for handler, affinities in found['owners'].items():
            report.append('%s owner of %s created on %s' % (image.name, handler, ', '.join('%#x' % a for a in affinities)))
    (args.output / 'placement.txt').write_text('\n'.join(report) + '\n')
    print('PASS routes and owners: %d images, handlers %s' % (len(args.image), ', '.join(sorted(seen))))
    # Refusal cases on the facts of the images that hold each kind of owner.
    every = [facts(image) for image in args.image]
    movable = next(f for f in every if any(classify(h)[0] == 'movable' for _, h in f['routes'].values()))
    moved = {i: ((3, h) if classify(h)[0] == 'movable' else (c, h)) for i, (c, h) in movable['routes'].items()}
    assert refusals(dict(movable, routes=moved)), 'a movable owner routed to core 3 was not refused'
    core0 = next(f for f in every if f['owners'])
    widened = {h: [0xf for _ in a] for h, a in core0['owners'].items()}
    assert refusals(dict(core0, owners=widened)), 'a core-0 owner created on the service mask was not refused'
    radio = next(f for f in every if any(classify(h)[0] == 'radio' for _, h in f['routes'].values()))
    stray = {i: ((3, h) if classify(h)[0] == 'radio' else (c, h)) for i, (c, h) in radio['routes'].items()}
    assert refusals(dict(radio, routes=stray)), 'the radio routed to an application core was not refused'
    unknown = {**movable['routes'], 1000: (0, 'os_unclassed_irq')}
    assert refusals(dict(movable, routes=unknown)), 'an unclassed handler was not refused'
    print('PASS refusals: a moved route, a core-0 owner on the service mask, a stray radio route and an unclassed handler '
          'are refused')


if __name__ == '__main__':
    main()
