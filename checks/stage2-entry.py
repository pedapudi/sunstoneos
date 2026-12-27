#!/usr/bin/env python3
"""Run stage 2's linked entry (boot/a733/stage2/loader.c enter) from a loaded slot to the OS image's entry or a stop.

The entry decides whether the boot enters the image (docs/designs/card-boot.md, rule 3), keeps the gate's watchdog
arming with one restart (rule 2) and writes the OS contract (platform/a733-smp-cached/boot.h, version 3). The stop
builds never enter. SD loading, the header check and the board's electrical state are outside this model;
checks/standalone-boot-loader.py runs the loader from the card.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys

from elf_image import Image
from harness import hook_addresses, instruction_sites, system_register_access
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, arm64_const as a64
import stage2_marks

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:stage2}', '--output', '{output}'],
             ['--build', '{build:stage2-armed-stop}', '--variant', 'armed-stop', '--output', '{output}'],
             ['--build', '{build:stage2-expiry-stop}', '--variant', 'expiry-stop', '--output', '{output}']]
CONTRACT, RESULT, SLOT = 0x42004000, 0x42000000, 0x44000000
ENTRY, GENERATION = 0x41000000, 37
BUILD_ID = bytes(range(0x40, 0x60))
# struct a733_smp_contract: magic, version, bytes, epoch, generation, inverse generation; the build ID; armed_at, the
# startup and diagnostic deadlines, expires_at; the lease and the watchdog mode, configuration and output; the FEL and
# redirect words; boot_source, volume_base, volume_bytes and three reserved words.
CONTRACT_LAYOUT = struct.Struct('<6Q32s18Q')
OS_CONTRACT_MAGIC, OS_RESULT_MAGIC = 0x415337334f534331, 0x415337334f535231
# Image RAM that the entry has no reason to write: a range below the result record and one in the asset range.
UNTOUCHED = ((0x41f00000, 4096), (0x43004000, 256))
# MSR SCTLR_EL3, Xt and MSR CPTR_EL3, Xt without the register field.
MSR_SCTLR_EL3, MSR_CPTR_EL3 = 0xd51e1000, 0xd51e1140


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


# The card first stage's cold state at stage-2 entry: WDT0 counting the gate's 0xb1 arming with configuration 1 and
# output 2; the loader's entry has cleared GP2.
GATE_STATE = {0x02050014: 0xb1, 0x02050010: 1, 0x02050018: 2}
# boot0 leaves the console UART0 open (gate bit 0, reset bit 16 of CCU+0xe00) with its transmitter empty (LSR TEMT).
CONSOLE_BGR, CONSOLE_LSR = 0x02002e00, 0x02500014
OPEN_CONSOLE = {CONSOLE_BGR: 0x10001, CONSOLE_LSR: 0x60}
# Stage 2 closes it before the watchdog restart: reset asserted, then the gate closed (boot/a733/stage2/loader.c).
CONSOLE_CLOSE = [[CONSOLE_BGR, 0x1], [CONSOLE_BGR, 0x0]]


def native_entry(image, initial=None, consumed=False, record=0, tick=24, restarted=None, srst_resets=True, retained=False,
                 dmac=None, expiry=None, flags=0, result_magic=OS_RESULT_MAGIC):
    """Run actual enter() through refusal or image entry; model only MMIO/counter.

    SD loading/hashing and CPU ownership precede this boundary. No SD operation
    is possible here; finish() observes an uninitialized card and the modeled
    cold owner has no retained secondaries. Each counter read advances the
    counter by `tick` ticks; `restarted` sets the counter value of the last
    WDT0 restart, which the card reads would have stored. A keyed write of
    bit 0 to WDT_SRST_REG ends the run as a system reset when `srst_resets`,
    as the board showed from FEL, and is otherwise ignored; `retained` makes
    the cold owner report retained secondaries, so finish() parks. `dmac` sets
    the DMAC value the armed-stop build's card_stop() would have read. With `expiry` (counter ticks), an enabled WDT0
    resets the board, ending the run as 'watchdog-expiry', at the first counter read that far after its last restart.
    `flags` is the slot header's flags word (bit 0: the autonomous-boot flag).

    The loader checked SCTLR_EL3 (caches and MMU off) and turned the instruction cache and FP/SIMD back off before it
    called enter() (checks/standalone-boot-loader.py runs that); enter() itself must write neither SCTLR_EL3 nor
    CPTR_EL3 on any path, so the state that check accepted is the state the OS image starts in.
    """
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    cpu.mem_map(0x41000000, 0x7000000)
    for address, data in image.parts:
        cpu.mem_write(address, data)
    if consumed:  # The entry consumed the card first stage's cold state.
        cpu.mem_write(image.address('gated'), (1).to_bytes(4, 'little'))
    if restarted is not None:
        cpu.mem_write(image.address('restarted'), restarted.to_bytes(8, 'little'))
    if dmac is not None:  # Stored inverted (loader.c, stop_dmac_inverted).
        cpu.mem_write(image.address('stop_dmac_inverted'), (dmac ^ 0xffffffff).to_bytes(4, 'little'))
    # The gate record the entry kept (report reserved1[22]); ONCE (0x1000) marks a boot-once boot.
    cpu.mem_write(image.address('a733_stage2_report') + 368, record.to_bytes(8, 'little'))
    # Pre-populated stage-2 timeline counters (reserved1[24..25]) survive enter() untouched.
    cpu.mem_write(image.address('a733_stage2_report') + 384, struct.pack('<2Q', 10000000, 15000000))
    # The selected slot's header as the header check admitted it: the generation, the flags, the entry and the build ID.
    header = bytearray(512)
    struct.pack_into('<Q', header, 16, GENERATION)
    struct.pack_into('<2I', header, 32, 1, flags)
    struct.pack_into('<Q', header, 40, ENTRY)
    header[448:480] = BUILD_ID
    cpu.mem_write(SLOT, bytes(header))
    # RAM is not zero at a cold entry: the contract's range starts as other bytes, so every field read back was written.
    cpu.mem_write(CONTRACT, bytes([0xc3]) * CONTRACT_LAYOUT.size)
    for address, size in UNTOUCHED:
        cpu.mem_write(address, bytes([0x7b]) * size)
    cpu.mem_write(RESULT, struct.pack('<Q', result_magic) + bytes([0xa5]) * 120)
    registers, writes, terminal, marks = dict(initial or {}), [], [], []
    ticks = [24000000]
    last_restart = [restarted]

    def mmio_read(uc, offset, size, base):
        assert size == 4
        return registers.get(base + offset, 0)

    def mmio_write(uc, offset, size, value, base):
        assert size == 4
        if base == 0x07090000:  # Progress words only: never GP2 or the marker (checks/stage2_marks.py).
            assert stage2_marks.allowed(base + offset, size), hex(base + offset)
            marks.append([base + offset, value])
            return
        writes.append([base + offset, value])
        registers[base + offset] = value & 0xffff if base == 0x02050000 else value
        if base + offset == 0x0205000c and value == 0x14af:
            last_restart[0] = ticks[0]
        if base + offset == 0x02050008 and value == 0x16aa0001 and srst_resets:
            terminal.append('system-reset')
            uc.emu_stop()

    # 0x02002000: the CCU page with UART0's gate and reset (CONSOLE_BGR); 0x02500000: UART0, whose LSR reads idle unless
    # `initial` says otherwise.
    for base in (0x02002000, 0x02050000, 0x02500000, 0x07050000, 0x07090000, 0x08001000):
        cpu.mmio_map(base, 0x1000, mmio_read, base, mmio_write, base)

    def special(uc, address, size, unused):
        word = int.from_bytes(uc.mem_read(address, 4), 'little')
        assert word & ~31 not in (MSR_SCTLR_EL3, MSR_CPTR_EL3), ('enter() writes a mode register', hex(address))
        if word & ~31 == 0xd53be020:  # MRS CNTPCT_EL0
            ticks[0] += tick
            if expiry is not None and registers.get(0x02050014, 0) & 1 and last_restart[0] is not None and \
                    ticks[0] - last_restart[0] >= expiry:
                terminal.append('watchdog-expiry')
                uc.emu_stop()
                return
            uc.reg_write(a64.UC_ARM64_REG_X0 + (word & 31), ticks[0])
        elif word == 0xd503205f or word == 0xd503207f:  # WFE / WFI
            terminal.append('refused')
            uc.emu_stop()
            return
        uc.reg_write(a64.UC_ARM64_REG_PC, address + 4)

    def unretained(uc, address, size, unused):
        uc.reg_write(a64.UC_ARM64_REG_X0, 1 if retained else 0)
        uc.reg_write(a64.UC_ARM64_REG_PC, uc.reg_read(a64.UC_ARM64_REG_LR))

    def entered(uc, address, size, unused):
        terminal.append('entered')
        uc.emu_stop()

    sites = instruction_sites(image.parts, lambda word: system_register_access(word) or
                              word in (0xd503205f, 0xd503207f))
    hook_addresses(cpu, sites, special)
    hook_addresses(cpu, [image.address('a733_stage2_cpu_retained')], unretained)
    hook_addresses(cpu, [ENTRY], entered)
    cpu.reg_write(a64.UC_ARM64_REG_SP, 0x47fff000)
    cpu.reg_write(a64.UC_ARM64_REG_X0, SLOT)
    cpu.emu_start(image.address('enter'), 0, count=200000)
    assert len(terminal) == 1, 'entry did not terminate within instruction budget'
    return dict(terminal=terminal[0], writes=writes, marks=marks, ticks=ticks[0], registers=registers,
                untouched=all(bytes(cpu.mem_read(address, size)) == bytes([0x7b]) * size for address, size in UNTOUCHED),
                contract=bytes(cpu.mem_read(CONTRACT, CONTRACT_LAYOUT.size)),
                result=bytes(cpu.mem_read(RESULT, 128)),
                report=bytes(cpu.mem_read(image.address('a733_stage2_report'), 512)))


def mark_word(image, word, value):
    """Call the linked a733_mark_word(word, value) and return the RTC writes it made."""
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    cpu.mem_map(0x41000000, 0x7000000)
    for address, data in image.parts:
        cpu.mem_write(address, data)
    written = []
    cpu.mmio_map(0x07090000, 0x1000, lambda uc, offset, size, base: 0, None,
                 lambda uc, offset, size, value, base: written.append([0x07090000 + offset, size, value]), None)
    sentinel = 0x47fff800
    cpu.reg_write(a64.UC_ARM64_REG_SP, 0x47fff000)
    cpu.reg_write(a64.UC_ARM64_REG_X0, word)
    cpu.reg_write(a64.UC_ARM64_REG_X1, value)
    cpu.reg_write(a64.UC_ARM64_REG_LR, sentinel)
    cpu.emu_start(image.address('a733_mark_word'), sentinel, count=1000)
    assert cpu.reg_read(a64.UC_ARM64_REG_PC) == sentinel
    return written


def last_steps(marks):
    return [stage2_marks.step(v) for a, v in marks if a == stage2_marks.LAST]


def expiry_stop(args, image, results, gate, hz, restarted, reset, rearm, rom, wdt):
    """The expiry build measures failure mode F5 (docs/designs/card-boot.md): in a boot-once boot it stops restarting the
    gate's 0xb1 and writes no WDT0 register, so the expiry resets the board with LAST at step 0x0e00. If no reset has come
    STOP_WAIT_S (26 s) after the last restart, it marks step 0x0e03 and resets the system through WDT_SRST_REG; if that
    fails too, the stopping build's re-arm and ROM 0x20 return follow."""
    # The slowest measured 0xb1 interval (18.17 s, port 3-1) resets inside the wait, with no WDT0 write before it.
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted,
                          expiry=int(18.17 * hz))
    assert result['terminal'] == 'watchdog-expiry' and wdt(result) == [], (result['terminal'], result['writes'])
    assert last_steps(result['marks'])[-1] == (0x0e, 0) and struct.unpack_from('<2Q', result['report'], 24) == (6, 0)
    assert dict(result['marks'])[stage2_marks.ESR] == 0xffffffff, result['marks']
    results.append(dict(name='expiry-stop-once-gate-expiry-resets-at-step-0e', accepted=True, linked=True))
    # A rate 38 percent below nominal (25.9 s) still resets inside the 26 s wait.
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted,
                          expiry=int(25.9 * hz))
    assert result['terminal'] == 'watchdog-expiry' and last_steps(result['marks'])[-1] == (0x0e, 0), result['marks']
    results.append(dict(name='expiry-stop-once-slow-expiry-within-wait', accepted=True, linked=True))
    # No expiry: step 0x0e03, then the software reset with WDT0 disarmed, 26 s after the last restart.
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted)
    assert result['terminal'] == 'system-reset' and wdt(result) == reset, (result['terminal'], result['writes'])
    assert last_steps(result['marks'])[-2:] == [(0x0e, 0), (0x0e, 3)], result['marks']
    assert restarted + 26 * hz <= result['ticks'] < restarted + 28 * hz, result['ticks']
    results.append(dict(name='expiry-stop-once-no-expiry-software-reset-after-26-s', accepted=True, linked=True))
    # Neither reset: the gate's arming again, a second 26 s wait and the ROM 0x20 return.
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted,
                          srst_resets=False)
    assert result['terminal'] == 'refused' and wdt(result) == reset + rearm and result['writes'][-2:] == rom, result['writes']
    assert last_steps(result['marks'])[-4:] == [(0x0e, 0), (0x0e, 3), (0x0e, 1), (0x0f, 0)], result['marks']
    assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0x1b1)
    results.append(dict(name='expiry-stop-once-neither-reset-rom-return', accepted=True, linked=True))
    # Any other cold boot returns at once, as in the stopping build.
    for name, record, consumed in (('expiry-stop-cold-power-up-rom-return', 0x0c028000, True),
                                   ('expiry-stop-not-consumed-rom-return', 0, False)):
        result = native_entry(image, gate, consumed=consumed, record=record, tick=hz, expiry=int(16.97 * hz))
        assert result['terminal'] == 'refused' and result['writes'][-2:] == rom, name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        results.append(dict(name=name, accepted=False, linked=True))
    summary = dict(passed=True, physical_access=False, variant=args.variant, cases=results,
                   image_sha256=hashlib.sha256((args.build / 'a733-stage2-expiry-stop.elf').read_bytes()).hexdigest(),
                   limits=['SD loading and electrical state are not modeled; the WDT0 expiry is a modeled counter bound.'])
    (args.output / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(f'PASS cold stage-2 expiry stop: {len(results)} cases')


def armed_stop(args, image, results):
    """The diagnostic build never enters the OS and writes no WDT0 register. A boot-once boot stops restarting the gate's
    0xb1 and waits STOP_WAIT_S (26 s) after the last restart for its expiry, then returns to FEL through ROM 0x20; any
    other cold boot returns at once (docs/designs/card-boot.md, stage 2)."""
    gate = {0x02050014: 0xb1, 0x02050010: 1, 0x02050018: 2}
    hz = 24000000
    restarted = 2 * hz  # after the modeled counter's start (1 s) and before entry
    rom = [[0x08001004, 0x20], [0x08001008, 0]]
    wdt = lambda result: [w for w in result['writes'] if 0x02050000 <= w[0] < 0x02051000]
    reset = [[0x02050014, 0x16aa0000], [0x02050008, 0x16aa0001]]
    rearm = [[0x02050018, 0x16aa0002], [0x02050010, 0x16aa0001], [0x02050014, 0x16aa00b1], [0x0205000c, 0x14af]]
    # A boot-once boot marks step 0x0e and resets the system through WDT_SRST_REG with WDT0 disarmed.
    if args.variant == 'expiry-stop':
        return expiry_stop(args, image, results, gate, hz, restarted, reset, rearm, rom, wdt)
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted)
    assert result['terminal'] == 'system-reset' and result['contract'] == bytes([0xc3]) * CONTRACT_LAYOUT.size, result['terminal']
    assert wdt(result) == reset and result['registers'][0x02050014] == 0, result['writes']
    assert last_steps(result['marks'])[-1] == (0x0e, 0), result['marks']
    assert dict(result['marks'])[stage2_marks.ESR] == 0xffffffff, 'ESR: no card_stop() DMAC read in this model'
    assert struct.unpack_from('<2Q', result['report'], 24) == (6, 0), 'ENTERED is published before the reset'
    assert result['untouched'], 'the stop writes no memory outside the report'
    results.append(dict(name='armed-stop-once-system-reset', accepted=True, linked=True))
    # The DMAC value card_stop() read reaches ESR before the step 0x0e mark, reserved bits included.
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted, dmac=0x200)
    assert result['terminal'] == 'system-reset' and dict(result['marks'])[stage2_marks.ESR] == 0x200, result['marks']
    results.append(dict(name='armed-stop-once-records-dmac', accepted=True, linked=True))
    # A nonzero ROM redirect word would make the gate's warm path refuse and park: it is cleared before the reset.
    result = native_entry(image, {**gate, 0x070501c4: 0x47000000}, consumed=True, record=0x0c029041, tick=hz,
                          restarted=restarted)
    assert result['terminal'] == 'system-reset', result['terminal']
    assert [0x070501c4, 0] in result['writes'] and result['writes'][-2:] == reset, result['writes']
    assert last_steps(result['marks'])[-1] == (0x0e, 2), result['marks']
    results.append(dict(name='armed-stop-redirect-cleared-before-system-reset', accepted=True, linked=True))
    # If the reset does not happen, the gate's 0xb1 is written again from mode 0 in the gate's order, the wait counts
    # 26 s from that restart, and the build returns through ROM 0x20 (one counter read per modeled second).
    result = native_entry(image, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted, srst_resets=False)
    assert result['terminal'] == 'refused', result['terminal']
    assert wdt(result) == reset + rearm, result['writes']
    assert result['writes'][-2:] == rom, result['writes']
    assert result['registers'][0x02050014] == 0xb1 and result['registers'][0x02050010] == 1 and result['registers'][0x02050018] == 2
    steps = last_steps(result['marks'])
    assert steps[-3:] == [(0x0e, 0), (0x0e, 1), (0x0f, 0)], result['marks']
    assert dict(result['marks'])[stage2_marks.ESR] == 0x1b1, result['marks']
    assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0x1b1)
    assert restarted + 26 * hz <= result['ticks'], result['ticks']
    results.append(dict(name='armed-stop-once-no-system-reset-rearms-waits-26-s-then-rom-return', accepted=True, linked=True))
    # A park (retained secondaries) resets the system instead of waiting for WDT0; without the reset it parks with the
    # gate's arming written again.
    result = native_entry(image, gate, consumed=False, record=0, tick=hz, retained=True)
    assert result['terminal'] == 'system-reset' and wdt(result) == reset, (result['terminal'], result['writes'])
    assert not any(w in rom for w in result['writes']), 'a park makes no ROM return'
    results.append(dict(name='armed-stop-park-system-reset', accepted=True, linked=True))
    result = native_entry(image, gate, consumed=False, record=0, tick=hz, retained=True, srst_resets=False)
    assert result['terminal'] == 'refused' and wdt(result) == reset + rearm, (result['terminal'], result['writes'])
    assert result['registers'][0x02050014] == 0xb1
    results.append(dict(name='armed-stop-park-no-system-reset-rearms-and-parks', accepted=True, linked=True))
    for name, record, consumed in (('armed-stop-cold-power-up-rom-return', 0x0c028000, True),
                                   ('armed-stop-not-consumed-rom-return', 0, False),
                                   ('armed-stop-once-not-consumed-rom-return', 0x0c029041, False)):
        result = native_entry(image, gate, consumed=consumed, record=record)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert result['writes'][-2:] == rom, (name, result['writes'])
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        words = dict(result['marks'])
        assert last_steps(result['marks'])[-1] == (0x0d, 0) and words[stage2_marks.ESR] == 0xb1, name
        results.append(dict(name=name, accepted=False, linked=True))
    summary = dict(passed=True, physical_access=False, variant=args.variant, cases=results,
                   image_sha256=hashlib.sha256((args.build / 'a733-stage2-armed-stop.elf').read_bytes()).hexdigest(),
                   limits=['SD loading, electrical state, the watchdog expiry and the RMR warm reset itself are not modeled.'])
    (args.output / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(f'PASS cold stage-2 armed stop: {len(results)} cases')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True, help='current a733-stage2 ELF/binary directory')
    parser.add_argument('--variant', choices=('enter', 'armed-stop', 'expiry-stop'), default='enter',
                        help='enter: a733-stage2, which enters the OS; armed-stop: the diagnostic a733-stage2-armed-stop')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    elf = args.build / {'enter': 'a733-stage2.elf', 'armed-stop': 'a733-stage2-armed-stop.elf',
                         'expiry-stop': 'a733-stage2-expiry-stop.elf'}[args.variant]
    image = Image(elf, ('a733_smp_contract',))
    # The compiled layout of the fields this check reads by offset.
    layout = image.layouts['a733_smp_contract']
    assert [layout[name] for name in ('magic', 'build_id', 'armed_at', 'lease', 'fel_flag')] == [0, 48, 80, 112, 144], layout
    results = []
    # The linked writer of the progress words ignores GP2, the marker's word index and any word past FAR.
    for name in stage2_marks.negative_cases():
        results.append(dict(name=name, accepted=False, linked=False))
    for name, word in (('mark-word-refuses-gp2', 2), ('mark-word-refuses-marker', (stage2_marks.MARKER - 0x07090100) // 4),
                       ('mark-word-refuses-past-far', 8)):
        assert mark_word(image, word, 0x12345678) == [], name
        results.append(dict(name=name, accepted=False, linked=True))
    assert mark_word(image, 1, 0x0c030100) == [[stage2_marks.LAST, 4, 0x0c030100]]
    results.append(dict(name='mark-word-writes-last', accepted=True, linked=True))
    if args.variant in ('armed-stop', 'expiry-stop'):
        return armed_stop(args, image, results)
    # A boot-once boot of the gate: WDT0 counts the gate's 0xb1 arming and the kept record carries ONCE.
    result = native_entry(image, {**GATE_STATE, **OPEN_CONSOLE}, consumed=True, record=0x0c029041)
    assert result['terminal'] == 'entered', result['terminal']
    # Stage 2 closes boot0's console and keeps the gate's arming (docs/designs/card-boot.md, rule 2): one restart, no
    # mode, configuration or output write.
    assert result['writes'][:2] == CONSOLE_CLOSE, result['writes']
    assert [address for address, _ in result['writes'][2:]] == [0x0205000c], result['writes']
    assert result['registers'][0x02050014] == 0xb1
    (magic, version, size, epoch, generation, inverse, build_id, armed_at, startup, diagnostic, expires, lease, mode,
     configuration, output, fel_flag, redirect_flag, redirect_entry, alternate_flag, boot_source, volume_base,
     volume_bytes, *reserved) = CONTRACT_LAYOUT.unpack(result['contract'])
    assert (magic, version, size) == (OS_CONTRACT_MAGIC, 3, CONTRACT_LAYOUT.size), (hex(magic), version, size)
    # The epoch is the counter value of the one restart; the generation and the build ID are the slot header's.
    assert 24000000 < epoch <= result['ticks'] and armed_at == epoch and lease == epoch, (epoch, armed_at, lease)
    assert (generation, inverse, build_id) == (GENERATION, GENERATION ^ (1 << 64) - 1, BUILD_ID)
    # The startup deadline is one second after the restart, there is no diagnostic deadline, and the contract names the
    # gate's arming with its 16 s window.
    assert (startup, diagnostic, expires) == (epoch + 24000000, (1 << 64) - 1, epoch + 16 * 24000000)
    assert (mode, configuration, output) == (0xb1, 1, 2)
    assert (fel_flag, redirect_flag, redirect_entry, alternate_flag) == (0, 0, 0, 0)
    # Boot source 1 is a card boot; the card's FAT32 partition is the volume, so the contract names no RAM volume.
    assert (boot_source, volume_base, volume_bytes, reserved) == (1, 0, 0, [0, 0, 0])
    assert result['untouched'], 'the entry writes no memory outside the report, the result and the contract'
    # The result a previous boot left moves into the report (reserved1[0..15], byte offset 192) and its magic clears.
    assert result['report'][192:320] == struct.pack('<Q', OS_RESULT_MAGIC) + bytes([0xa5]) * 120
    assert result['result'] == bytes(8) + bytes([0xa5]) * 120
    # The report names the entry: status 6, the entry address, the restart's counter value, the handoff counter
    # (end_counter >= epoch), the contract's address, and preserves reserved1[24..25] timeline counters.
    assert struct.unpack_from('<2Q', result['report'], 24) == (6, ENTRY)
    assert struct.unpack_from('<2Q', result['report'], 112) == (epoch, CONTRACT)
    end_counter = struct.unpack_from('<Q', result['report'], 72)[0]
    assert end_counter >= epoch and struct.unpack_from('<2Q', result['report'], 384) == (10000000, 15000000)
    # The progress words name the entry decision, the kept watchdog and the entry.
    assert last_steps(result['marks']) == [(0x0d, 0), (0x0e, 0), (0x0f, 0)], result['marks']
    results.append(dict(name='boot-once-enters-with-contract', accepted=True, linked=True))
    # Bytes at the result address that are not an OS result stay, and the report's copy stays zero.
    other = 0x4153373343525331
    result = native_entry(image, GATE_STATE, consumed=True, record=0x0c029041, result_magic=other)
    assert result['terminal'] == 'entered' and result['result'] == struct.pack('<Q', other) + bytes([0xa5]) * 120
    assert result['report'][192:320] == bytes(128)
    results.append(dict(name='other-result-bytes-kept', accepted=True, linked=True))
    # Rule 3: only a boot-once boot of the gate enters the OS. A cold power-up record, an unconsumed gate state or a
    # FEL entry return to FEL through ROM 0x20 (status 8, detail 0xb1) with no WDT0 write. The image's restart is the
    # gate's arming in the boot-chain table (tools/boot_chain.py): no mode write, so no arming of its own.
    chain = module('stage2_chain', 'tools/boot_chain.py')
    stage = next(s for s in chain.STAGES if s['name'] == 'os')
    result = native_entry(image, GATE_STATE, consumed=True, record=0x0c029041)
    assert chain.armings(result['writes'], 0xb1) == [] and (stage['mode'], stage['source']) == (
        0xb1, 'boot/a733/card-fel-gate.S cold path'), result['writes']
    results.append(dict(name='gate-arming-kept', accepted=True, linked=True))
    # The console at the hand-off: closed as the FEL path leaves it, nothing is written; reset already asserted, only the
    # gate closes; a transmitter that never empties is waited for at most CONSOLE_DRAIN_MS (10 ms) and then closed.
    for name, console, close, least in (('console-closed-untouched', {CONSOLE_BGR: 0}, [], 0),
                                        ('console-in-reset-gate-closed', {CONSOLE_BGR: 0x1}, [[CONSOLE_BGR, 0x1], [CONSOLE_BGR, 0]], 0),
                                        ('console-busy-closed-after-bound', {CONSOLE_BGR: 0x10001, CONSOLE_LSR: 0x20},
                                         CONSOLE_CLOSE, 240000)):
        result = native_entry(image, {**GATE_STATE, **console}, consumed=True, record=0x0c029041, tick=2400)
        writes = [w for w in result['writes'] if w[0] == CONSOLE_BGR]
        assert result['terminal'] == 'entered' and writes == close, (name, result['writes'])
        assert result['ticks'] - 24000000 >= least, (name, result['ticks'])
        results.append(dict(name=name, accepted=True, linked=True))
    for name, initial, record, consumed in (('cold-power-up-rom-return', GATE_STATE, 0x0c028000, True),
                                            ('once-not-consumed-rom-return', GATE_STATE, 0x0c029041, False),
                                            ('fel-entry-rom-return', {}, 0, False)):
        result = native_entry(image, initial, consumed=consumed, record=record)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert not any(address == CONSOLE_BGR for address, _ in result['writes']), name  # only the OS entry closes it
        assert result['contract'] == bytes([0xc3]) * CONTRACT_LAYOUT.size and result['untouched'], name
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        assert last_steps(result['marks']) == [(0x0d, 0)], name
        results.append(dict(name=name, accepted=False, linked=True))
    # Stage 4: a slot with the autonomous-boot flag enters on a cold power-up record of the gate, keeping the gate's
    # arming with one restart. The flag does not admit a boot that the gate did not make.
    result = native_entry(image, GATE_STATE, consumed=True, record=0x0c028000, flags=1)
    assert result['terminal'] == 'entered' and [a for a, _ in result['writes']] == [0x0205000c], result['writes']
    assert last_steps(result['marks'])[-1] == (0x0f, 0), result['marks']
    results.append(dict(name='autonomous-cold-power-up-enters', accepted=True, linked=True))
    for name, initial, record, consumed in (('autonomous-gate-not-consumed-rom-return', GATE_STATE, 0x0c028000, False),
                                            ('autonomous-fel-entry-rom-return', {}, 0, False)):
        result = native_entry(image, initial, consumed=consumed, record=record, flags=1)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        results.append(dict(name=name, accepted=False, linked=True))
    gate = GATE_STATE
    for name, changed in (('wdt-0xb1-not-consumed', {}), ('wdt-armed-0x41', {0x02050014: 0x41}), ('wdt-0xb1-config-2', {0x02050010: 2}),
                          ('wdt-0xb1-output-1', {0x02050018: 1}), ('wdt-0xb1-config-bit8', {0x02050010: 0x101}),
                          ('gate-record-left-in-gp2', {0x07090108: 0x0c028000}),
                          ('gate-state-redirect-set', {0x070501c0: 1})):
        result = native_entry(image, {**gate, **changed}, consumed=name != 'wdt-0xb1-not-consumed',
                              record=0x0c029041)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        detail = 0xb1 if name == 'wdt-0xb1-not-consumed' else 0
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, detail), name
        assert result['contract'] == bytes([0xc3]) * CONTRACT_LAYOUT.size, name
        results.append(dict(name=name, accepted=False, linked=True))
    result = dict(passed=True, physical_access=False, cases=results,
                  image_sha256=hashlib.sha256((args.build / 'a733-stage2.elf').read_bytes()).hexdigest(),
                  sources={path: hashlib.sha256((ROOT / path).read_bytes()).hexdigest() for path in
                           ('boot/a733/stage2/loader.c', 'platform/a733-smp-cached/boot.h', 'checks/stage2-entry.py')},
                  limits=['SD loading, the header check and electrical state are not modeled.'])
    (args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f'PASS cold stage-2 entry: {len(results)} cases on the linked entry')


if __name__ == '__main__':
    main()
