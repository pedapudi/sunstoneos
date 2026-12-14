#!/usr/bin/env python3
"""Check cold-session freshness and bounded framing before linked watchdog arming.

Uses the real typed-session producer and slot-generation binder. Provider
policy and the board's electrical state are outside this framing model.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys

from harness import CLANG, SANITIZE, Image, environment, hook_addresses, instruction_sites, system_register_access
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, arm64_const as a64
import stage2_marks

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:stage2}', '--output', '{output}'],
             ['--build', '{build:stage2-armed-stop}', '--variant', 'armed-stop', '--output', '{output}'],
             ['--build', '{build:stage2-expiry-stop}', '--variant', 'expiry-stop', '--output', '{output}']]
SESSION, CONTRACT, RESULT, SLOT = 0x41f00000, 0x42004000, 0x42000000, 0x44000000
ENTRY, GENERATION = 0x41000000, 37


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


def native_entry(image, raw, initial=None, consumed=False, record=0, tick=24, restarted=None, srst_resets=True, retained=False,
                 dmac=None, expiry=None, flags=0, assets=(), stale=None):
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
    """
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    cpu.mem_map(0x41000000, 0x7000000)
    for address, data in image.parts:
        cpu.mem_write(address, data)
    cpu.mem_write(SESSION, raw)
    if consumed:  # The entry consumed the card first stage's cold state.
        cpu.mem_write(image.address('gated'), (1).to_bytes(4, 'little'))
    if restarted is not None:
        cpu.mem_write(image.address('restarted'), restarted.to_bytes(8, 'little'))
    if dmac is not None:  # Stored inverted (loader.c, stop_dmac_inverted).
        cpu.mem_write(image.address('stop_dmac_inverted'), (dmac ^ 0xffffffff).to_bytes(4, 'little'))
    # The gate record the entry kept (report reserved1[22]); ONCE (0x1000) marks a boot-once boot.
    cpu.mem_write(image.address('a733_stage2_report') + 368, record.to_bytes(8, 'little'))
    header = bytearray(512)
    struct.pack_into('<Q', header, 16, GENERATION)
    struct.pack_into('<2I', header, 32, 2 + len(assets), flags)
    if stale is not None:
        cpu.mem_write(0x43003fff, stale)
    for index, (address, data) in enumerate(assets, 2):
        struct.pack_into('<3QI', header, 64 + 64 * index, 50000, len(data), address, 2)
        cpu.mem_write(address, data)
    struct.pack_into('<Q', header, 40, ENTRY)
    struct.pack_into('<3Q', header, 128, 40960, len(raw), SESSION)
    cpu.mem_write(SLOT, bytes(header))
    cpu.mem_write(RESULT, struct.pack('<Q', 0x415337334f525231) + bytes([0xa5]) * 120)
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
                session=bytes(cpu.mem_read(SESSION, len(raw))),
                wifi_span=bytes(cpu.mem_read(0x43003fff, 258)) if stale else None,
                contract=bytes(cpu.mem_read(CONTRACT, image.layouts['a733_smp_contract']['reserved'] + 48)),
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


def expiry_stop(args, image, plain, results, gate, hz, restarted, reset, rearm, rom, wdt):
    """The expiry build measures failure mode F5 (docs/designs/card-boot.md): in a boot-once boot it stops restarting the
    gate's 0xb1 and writes no WDT0 register, so the expiry resets the board with LAST at step 0x0e00. If no reset has come
    STOP_WAIT_S (26 s) after the last restart, it marks step 0x0e03 and resets the system through WDT_SRST_REG; if that
    fails too, the stopping build's re-arm and ROM 0x20 return follow."""
    # The slowest measured 0xb1 interval (18.17 s, port 3-1) resets inside the wait, with no WDT0 write before it.
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted,
                          expiry=int(18.17 * hz))
    assert result['terminal'] == 'watchdog-expiry' and wdt(result) == [], (result['terminal'], result['writes'])
    assert last_steps(result['marks'])[-1] == (0x0e, 0) and struct.unpack_from('<2Q', result['report'], 24) == (6, 0)
    assert dict(result['marks'])[stage2_marks.ESR] == 0xffffffff, result['marks']
    results.append(dict(name='expiry-stop-once-gate-expiry-resets-at-step-0e', accepted=True, linked=True))
    # A rate 38 percent below nominal (25.9 s) still resets inside the 26 s wait.
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted,
                          expiry=int(25.9 * hz))
    assert result['terminal'] == 'watchdog-expiry' and last_steps(result['marks'])[-1] == (0x0e, 0), result['marks']
    results.append(dict(name='expiry-stop-once-slow-expiry-within-wait', accepted=True, linked=True))
    # No expiry: step 0x0e03, then the software reset with WDT0 disarmed, 26 s after the last restart.
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted)
    assert result['terminal'] == 'system-reset' and wdt(result) == reset, (result['terminal'], result['writes'])
    assert last_steps(result['marks'])[-2:] == [(0x0e, 0), (0x0e, 3)], result['marks']
    assert restarted + 26 * hz <= result['ticks'] < restarted + 28 * hz, result['ticks']
    results.append(dict(name='expiry-stop-once-no-expiry-software-reset-after-26-s', accepted=True, linked=True))
    # Neither reset: the gate's arming again, a second 26 s wait and the ROM 0x20 return.
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted,
                          srst_resets=False)
    assert result['terminal'] == 'refused' and wdt(result) == reset + rearm and result['writes'][-2:] == rom, result['writes']
    assert last_steps(result['marks'])[-4:] == [(0x0e, 0), (0x0e, 3), (0x0e, 1), (0x0f, 0)], result['marks']
    assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0x1b1)
    results.append(dict(name='expiry-stop-once-neither-reset-rom-return', accepted=True, linked=True))
    # Any other cold boot returns at once, as in the stopping build.
    for name, record, consumed in (('expiry-stop-cold-power-up-rom-return', 0x0c028000, True),
                                   ('expiry-stop-not-consumed-rom-return', 0, False)):
        result = native_entry(image, plain, gate, consumed=consumed, record=record, tick=hz, expiry=int(16.97 * hz))
        assert result['terminal'] == 'refused' and result['writes'][-2:] == rom, name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        results.append(dict(name=name, accepted=False, linked=True))
    summary = dict(passed=True, physical_access=False, variant=args.variant, cases=results,
                   image_sha256=hashlib.sha256((args.build / 'a733-stage2-expiry-stop.elf').read_bytes()).hexdigest(),
                   limits=['SD loading and electrical state are not modeled; the WDT0 expiry is a modeled counter bound.'])
    (args.output / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(f'PASS cold stage-2 expiry stop: {len(results)} cases')


def armed_stop(args, image, plain, results):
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
        return expiry_stop(args, image, plain, results, gate, hz, restarted, reset, rearm, rom, wdt)
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted)
    assert result['terminal'] == 'system-reset' and result['contract'] == bytes(len(result['contract'])), result['terminal']
    assert wdt(result) == reset and result['registers'][0x02050014] == 0, result['writes']
    assert last_steps(result['marks'])[-1] == (0x0e, 0), result['marks']
    assert dict(result['marks'])[stage2_marks.ESR] == 0xffffffff, 'ESR: no card_stop() DMAC read in this model'
    assert struct.unpack_from('<2Q', result['report'], 24) == (6, 0), 'ENTERED is published before the reset'
    assert result['session'] == plain, 'the stop comes before the session is stamped'
    results.append(dict(name='armed-stop-once-system-reset', accepted=True, linked=True))
    # The DMAC value card_stop() read reaches ESR before the step 0x0e mark, reserved bits included.
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted, dmac=0x200)
    assert result['terminal'] == 'system-reset' and dict(result['marks'])[stage2_marks.ESR] == 0x200, result['marks']
    results.append(dict(name='armed-stop-once-records-dmac', accepted=True, linked=True))
    # A nonzero ROM redirect word would make the gate's warm path refuse and park: it is cleared before the reset.
    result = native_entry(image, plain, {**gate, 0x070501c4: 0x47000000}, consumed=True, record=0x0c029041, tick=hz,
                          restarted=restarted)
    assert result['terminal'] == 'system-reset', result['terminal']
    assert [0x070501c4, 0] in result['writes'] and result['writes'][-2:] == reset, result['writes']
    assert last_steps(result['marks'])[-1] == (0x0e, 2), result['marks']
    results.append(dict(name='armed-stop-redirect-cleared-before-system-reset', accepted=True, linked=True))
    # If the reset does not happen, the gate's 0xb1 is written again from mode 0 in the gate's order, the wait counts
    # 26 s from that restart, and the build returns through ROM 0x20 (one counter read per modeled second).
    result = native_entry(image, plain, gate, consumed=True, record=0x0c029041, tick=hz, restarted=restarted, srst_resets=False)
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
    result = native_entry(image, plain, gate, consumed=False, record=0, tick=hz, retained=True)
    assert result['terminal'] == 'system-reset' and wdt(result) == reset, (result['terminal'], result['writes'])
    assert not any(w in rom for w in result['writes']), 'a park makes no ROM return'
    results.append(dict(name='armed-stop-park-system-reset', accepted=True, linked=True))
    result = native_entry(image, plain, gate, consumed=False, record=0, tick=hz, retained=True, srst_resets=False)
    assert result['terminal'] == 'refused' and wdt(result) == reset + rearm, (result['terminal'], result['writes'])
    assert result['registers'][0x02050014] == 0xb1
    results.append(dict(name='armed-stop-park-no-system-reset-rearms-and-parks', accepted=True, linked=True))
    for name, record, consumed in (('armed-stop-cold-power-up-rom-return', 0x0c028000, True),
                                   ('armed-stop-not-consumed-rom-return', 0, False),
                                   ('armed-stop-once-not-consumed-rom-return', 0x0c029041, False)):
        result = native_entry(image, plain, gate, consumed=consumed, record=record)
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
    host = module('stage2_host', 'apps/os/host.py')
    slots = module('stage2_slots', 'tools/boot-slots.py')
    prefix = bytearray(host.PREFIX_BYTES)
    struct.pack_into('<3Q', prefix, 0, 0x4153373342535332, 2, host.PREFIX_BYTES)
    struct.pack_into('<Q', prefix, 40, 9)
    struct.pack_into('<I', prefix, 400, 2)

    def produced(grant=None, outputs=()):
        thermal = bytearray(host.SERVICE_BYTES[host.THERMAL])
        struct.pack_into('<3Q', thermal, 0, host.SERVICE_MAGIC[host.THERMAL], 1,
                         host.PREFIX_BYTES + len(thermal) + (len(grant) if grant else 0))
        services = {host.THERMAL: thermal}
        if grant:
            services[host.CPU_GRANT] = grant
        # A slot session with no run time must grant usb-device (tools/boot-slots.py); this one bounds its run.
        raw = host.session_bytes(prefix, services, host.run_description([b'Wikipedia'], outputs, run_us=2000000), 0,
                                 host.BIND_SID)
        # SID checking is independent of cold framing and uses MMIO. The model
        # leaves the optional flag clear so it exercises only this boundary.
        raw = bytearray(slots.os_session_generation(raw, GENERATION))
        struct.pack_into('<I', raw, host.PREFIX_BYTES + 28, 0)
        return bytes(raw)

    active_grant = struct.pack('<6Q4I32s', host.SERVICE_MAGIC[host.CPU_GRANT], 1, 96, 9,
                               0, 0, 3, 1794, 2002, 32, bytes([1]) * 32)
    inactive_grant = struct.pack('<6Q4I32s', host.SERVICE_MAGIC[host.CPU_GRANT], 1, 96, 9,
                                 0, 0, 0, 0, 0, 0, bytes(32))
    plain, active, inactive = produced(), produced(active_grant), produced(inactive_grant)
    grant_offset = host.session_decode(active)['offsets'][host.CPU_GRANT]
    many = produced(outputs=[1] * 224)
    assert len(many) > 4096
    cases = [('224-output-facts', many, True), ('without-CPU-grant', plain, True), ('active-CPU-grant', active, True),
             ('inactive-CPU-grant', inactive, True)]

    def altered(name, raw, offset, fmt, value):
        bad = bytearray(raw)
        struct.pack_into(fmt, bad, offset, value)
        cases.append((name, bytes(bad), False))

    for name, offset, fmt, value in (
            ('stale-board-epoch', 24, '<Q', 17), ('wrong-board-generation', 32, '<Q', 38),
            ('zero-board-lease', 40, '<Q', 0), ('bad-board-magic', 0, '<Q', 0),
            ('bad-board-version', 8, '<Q', 3), ('bad-board-bytes', 16, '<Q', 600),
            ('bad-typed-magic', 592, '<Q', 0), ('bad-typed-version', 600, '<Q', 2),
            ('bad-typed-bytes', 608, '<I', len(plain) + 1), ('unknown-flags', 620, '<I', 2),
            ('too-many-extents', 612, '<I', 0xffffffff), ('invalid-type', 656, '<I', 32),
            ('huge-payload', 660, '<I', 0xffffffff), ('truncated-payload', 660, '<I', 4096)):
        altered(name, plain, offset, fmt, value)
    for name, offset, fmt, value in (
            ('stale-CPU-epoch', 32, '<Q', 17), ('wrong-CPU-generation', 40, '<Q', 38),
            ('bad-CPU-magic', 0, '<Q', 0), ('bad-CPU-version', 8, '<Q', 2),
            ('bad-CPU-record-bytes', 16, '<Q', 88), ('zero-CPU-owner', 24, '<Q', 0)):
        altered(name, active, grant_offset + offset, fmt, value)
    altered('short-CPU-payload', active, grant_offset - 4, '<I', 88)
    altered('inactive-CPU-generation', inactive, grant_offset + 40, '<Q', GENERATION)
    altered('inactive-CPU-epoch', inactive, grant_offset + 32, '<Q', 1)
    altered('duplicate-type', plain, 656 + 8 + host.SERVICE_BYTES[host.THERMAL], '<I', host.THERMAL)
    # One-byte optional record exercises padded bounds independently of services.
    padded = bytearray(plain + struct.pack('<2I', 31, 1) + b'x' + bytes(7))
    struct.pack_into('<2I', padded, 608, len(padded), struct.unpack_from('<I', padded, 612)[0] + 1)
    cases.append(('zero-padding', bytes(padded), True))
    altered('nonzero-padding', padded, len(padded) - 1, '<B', 1)
    tail = bytearray(padded[:-1])
    struct.pack_into('<I', tail, 608, len(tail))
    cases.append(('truncated-padding', bytes(tail), False))
    trailing = bytearray(plain + bytes(8))
    struct.pack_into('<I', trailing, 608, len(trailing))
    cases.append(('unconsumed-bytes', bytes(trailing), False))
    for size in (0, 591, 592, 655, host.STAGING_BYTES + 1):
        cases.append((f'length-{size}', bytes(size), False))

    command = [str(CLANG), '-std=c11', '-Wall', '-Wextra', '-Werror', *SANITIZE,
               '-I', str(ROOT / 'include'), str(ROOT / 'checks/stage2-session.c'),
               '-o', str(args.output / 'validator')]
    subprocess.run(command, check=True, env=environment())
    elf = args.build / {'enter': 'a733-stage2.elf', 'armed-stop': 'a733-stage2-armed-stop.elf',
                         'expiry-stop': 'a733-stage2-expiry-stop.elf'}[args.variant]
    image = Image(elf, ('a733_smp_contract',))
    contract_layout = image.layouts['a733_smp_contract']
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
        return armed_stop(args, image, plain, results)
    radio = bytearray(plain)
    struct.pack_into('<2Q', radio, 352, 0x43000000, 1872)
    struct.pack_into('<I', radio, 400, 3)
    struct.pack_into('<I', radio, host.PREFIX_BYTES + 24, 1 << 8)
    stale = bytes([0x7b]) * 258
    clean = stale[:1] + bytes(256) + stale[-1:]
    profile = (0x43000000, bytes(1872))
    span = bytes(0x3fff) + clean
    for name, template, assets, expected, memory in [
        ('nonradio-retains-range', plain, [], 'entered', stale),
        ('radio-clears-reserved-record', radio, [profile], 'entered', clean),
        ('bundled-zero-radio-record', radio, [(profile[0], span)], 'entered', clean),
        ('refuse-nonzero-bundled-record', radio, [(profile[0], bytes(0x3fff) + stale)], 'refused', stale),
        ('refuse-partial-bundled-record', radio, [(profile[0], span[:0x4001])], 'refused', stale[:1] + b'\x00' + stale[2:]),
        ('refuse-unrelated-overlapping-asset', radio, [profile, (0x43004000, b'x')], 'refused', stale[:1] + b'x' + stale[2:]),
        ('refuse-absent-radio-asset', radio, [], 'refused', stale),
    ]:
        result = native_entry(image, bytes(template), GATE_STATE, consumed=True, record=0x0c029041,
                              assets=assets, stale=stale)
        assert result['terminal'] == expected and result['wifi_span'] == memory, name
        results.append(dict(name=name, accepted=expected == 'entered', linked=True))
    for name, raw, expected in cases:
        path = args.output / (name + '.bin')
        path.write_bytes(raw)
        subprocess.run([str(args.output / 'validator'), str(path), str(GENERATION), str(int(expected))],
                       check=True, env=environment())
        # Invalid lengths refuse before the linked entry's minimal header read.
        if len(raw) < 656 or len(raw) > host.STAGING_BYTES:
            results.append(dict(name=name, accepted=expected, linked=False))
            continue
        # A boot-once boot of the gate: WDT0 counts the gate's 0xb1 arming and the kept record carries ONCE.
        result = native_entry(image, raw, {**GATE_STATE, **OPEN_CONSOLE}, consumed=True, record=0x0c029041)
        if expected:
            assert result['terminal'] == 'entered', name
            # Stage 2 closes boot0's console and keeps the gate's arming (docs/designs/card-boot.md, rule 2): one
            # restart, no mode, configuration or output write.
            assert result['writes'][:2] == CONSOLE_CLOSE, result['writes']
            assert [address for address, _ in result['writes'][2:]] == [0x0205000c], result['writes']
            assert result['registers'][0x02050014] == 0xb1
            epoch = struct.unpack_from('<Q', result['session'], 24)[0]
            assert 24000000 < epoch <= result['ticks']
            stamped = bytearray(raw)
            struct.pack_into('<Q', stamped, 24, epoch)
            assert result['session'] == stamped
            contract = result['contract']
            assert struct.unpack_from('<3Q', contract) == (0x415337334f524331, 2, len(contract))
            assert struct.unpack_from('<2Q', contract, 24) == (epoch, GENERATION)
            reserved = contract_layout['reserved']
            assert struct.unpack_from('<2Q', contract, reserved) == (SESSION, len(raw))
            assert contract[reserved + 16:reserved + 48] == hashlib.sha256(stamped).digest()
            # The contract names the gate's arming and its 16 s window from the restart (the epoch).
            fields = {f: struct.unpack_from('<Q', contract, contract_layout[f])[0] for f in
                      ('armed_at', 'expires_at', 'watchdog_mode', 'watchdog_configuration', 'watchdog_output')}
            assert fields == dict(armed_at=epoch, expires_at=epoch + 16 * 24000000, watchdog_mode=0xb1,
                                  watchdog_configuration=1, watchdog_output=2), fields
            # The progress words name every entry step up to the armed watchdog.
            assert last_steps(result['marks']) == [(0x0b, 0), (0x0c, 0), (0x0d, 0), (0x0e, 0), (0x0f, 0)], result['marks']
        else:
            assert result['terminal'] == 'refused', name
            assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
            assert not any(address == CONSOLE_BGR for address, _ in result['writes']), name  # only the OS entry closes it
            assert result['session'] == raw and result['contract'] == bytes(len(result['contract'])), name
            assert result['result'] == struct.pack('<Q', 0x415337334f525231) + bytes([0xa5]) * 120
            detail = 1 if struct.unpack_from('<I', raw, 608)[0] != len(raw) else 2
            assert struct.unpack_from('<2Q', result['report'], 24) == (7, detail), name
            # LAST stops at the session step; FAULT and ESR hold the status and detail.
            words = dict(result['marks'])
            assert last_steps(result['marks']) == [(0x0b, 0)] and words[stage2_marks.FAULT] == stage2_marks.FINISH | 7, name
            assert words[stage2_marks.ESR] == detail, name
        results.append(dict(name=name, accepted=expected, linked=True))
    # Rule 3: only a boot-once boot of the gate enters the OS. A cold power-up record, an unconsumed gate state or a
    # FEL entry return to FEL through ROM 0x20 (status 8, detail 0xb1) with no WDT0 write. The image's restart is the
    # gate's arming in the boot-chain table (tools/boot_chain.py): no mode write, so no arming of its own.
    chain = module('stage2_chain', 'tools/boot_chain.py')
    stage = next(s for s in chain.STAGES if s['name'] == 'os')
    result = native_entry(image, plain, GATE_STATE, consumed=True, record=0x0c029041)
    assert chain.armings(result['writes'], 0xb1) == [] and (stage['mode'], stage['source']) == (
        0xb1, 'boot/a733/card-fel-gate.S cold path'), result['writes']
    results.append(dict(name='gate-arming-kept', accepted=True, linked=True))
    # The console at the hand-off: closed as the FEL path leaves it, nothing is written; reset already asserted, only the
    # gate closes; a transmitter that never empties is waited for at most CONSOLE_DRAIN_MS (10 ms) and then closed.
    for name, console, close, least in (('console-closed-untouched', {CONSOLE_BGR: 0}, [], 0),
                                        ('console-in-reset-gate-closed', {CONSOLE_BGR: 0x1}, [[CONSOLE_BGR, 0x1], [CONSOLE_BGR, 0]], 0),
                                        ('console-busy-closed-after-bound', {CONSOLE_BGR: 0x10001, CONSOLE_LSR: 0x20},
                                         CONSOLE_CLOSE, 240000)):
        result = native_entry(image, plain, {**GATE_STATE, **console}, consumed=True, record=0x0c029041, tick=2400)
        writes = [w for w in result['writes'] if w[0] == CONSOLE_BGR]
        assert result['terminal'] == 'entered' and writes == close, (name, result['writes'])
        assert result['ticks'] - 24000000 >= least, (name, result['ticks'])
        results.append(dict(name=name, accepted=True, linked=True))
    for name, initial, record, consumed in (('cold-power-up-rom-return', GATE_STATE, 0x0c028000, True),
                                            ('once-not-consumed-rom-return', GATE_STATE, 0x0c029041, False),
                                            ('fel-entry-rom-return', {}, 0, False)):
        result = native_entry(image, plain, initial, consumed=consumed, record=record)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        results.append(dict(name=name, accepted=False, linked=True))
    # Stage 4: a slot with the autonomous-boot flag enters on a cold power-up record of the gate, keeping the gate's
    # arming with one restart. The flag does not admit a boot that the gate did not make.
    result = native_entry(image, plain, GATE_STATE, consumed=True, record=0x0c028000, flags=1)
    assert result['terminal'] == 'entered' and [a for a, _ in result['writes']] == [0x0205000c], result['writes']
    assert last_steps(result['marks'])[-1] == (0x0f, 0), result['marks']
    results.append(dict(name='autonomous-cold-power-up-enters', accepted=True, linked=True))
    for name, initial, record, consumed in (('autonomous-gate-not-consumed-rom-return', GATE_STATE, 0x0c028000, False),
                                            ('autonomous-fel-entry-rom-return', {}, 0, False)):
        result = native_entry(image, plain, initial, consumed=consumed, record=record, flags=1)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, 0xb1), name
        results.append(dict(name=name, accepted=False, linked=True))
    gate = GATE_STATE
    for name, changed in (('wdt-0xb1-not-consumed', {}), ('wdt-armed-0x41', {0x02050014: 0x41}), ('wdt-0xb1-config-2', {0x02050010: 2}),
                          ('wdt-0xb1-output-1', {0x02050018: 1}), ('wdt-0xb1-config-bit8', {0x02050010: 0x101}),
                          ('gate-record-left-in-gp2', {0x07090108: 0x0c028000}),
                          ('gate-state-redirect-set', {0x070501c0: 1})):
        result = native_entry(image, plain, {**gate, **changed}, consumed=name != 'wdt-0xb1-not-consumed',
                              record=0x0c029041)
        assert result['terminal'] == 'refused', name
        assert not any(0x02050000 <= address < 0x02051000 for address, _ in result['writes']), name
        detail = 0xb1 if name == 'wdt-0xb1-not-consumed' else 0
        assert struct.unpack_from('<2Q', result['report'], 24) == (8, detail), name
        results.append(dict(name=name, accepted=False, linked=True))
    result = dict(passed=True, physical_access=False, cases=results,
                  image_sha256=hashlib.sha256((args.build / 'a733-stage2.elf').read_bytes()).hexdigest(),
                  sources={path: hashlib.sha256((ROOT / path).read_bytes()).hexdigest() for path in
                           ('boot/a733/stage2/session.h', 'boot/a733/stage2/loader.c', 'checks/stage2-session.c',
                            'checks/stage2-session.py', 'apps/os/host.py', 'tools/boot-slots.py')},
                  limits=['SD loading, electrical state and OS service policy are not modeled.'])
    (args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f'PASS cold stage-2 session: {len(results)} sanitizer cases and linked pre-arm checks')


if __name__ == '__main__':
    main()
