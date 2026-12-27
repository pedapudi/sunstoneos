#!/usr/bin/env python3
"""Check the host-armed watchdog and RTC breadcrumbs of OS images.

  returning-watchdog.py --out DIR [--image ELF] [--baseline ELF]

Without --image, check the breadcrumb layout and decoder. Transport, quarantine,
watchdog classification and the bench launcher's WDT0 restart use the fake-board
cases in checks/board-runner.py.
The optional image checks execute the actual native watchdog and fatal paths: the EL1
breadcrumb SVC, the EL3 first-fault record, the EL3 stop's record (which leaves WDT0
to the reset it was armed for) and the first board failure's record.
"""
import argparse
import contextlib
import importlib.util
import io
import itertools
import json
from pathlib import Path
import re
import shutil
import tempfile
import types
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--out', '{output}', '--image', '{elf:ret-gpu}']]
EPOCH = 0x1234_5678_9abc_def1


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


crumbs = load('checked_crumbs', 'tools/a733-crumbs.py')
harness = load('checked_harness', 'checks/harness.py')
import elf_image
transport = load('checked_returning', 'tools/a733-returning-host.py')
base = load('checked_returning_base', 'tools/check-a733-smp.py')
rows = []


def passed(name, **extra):
    rows.append({'name': name, 'passed': True, **extra})


def refused(action, text):
    try:
        action()
    except (ValueError, AssertionError, RuntimeError) as error:
        assert text in str(error), (text, str(error))
        return str(error)
    raise AssertionError('accepted: ' + text)


def header_cases():
    defines, stages = crumbs.header()
    offsets = {name.lower(): defines[name] for name in ('TAG', 'LAST', 'TIME', 'FAULT', 'ESR', 'ELR', 'FAR')}
    assert offsets == crumbs.WORDS and defines['RTC'] == crumbs.RTC
    assert 0x108 not in crumbs.WORDS.values(), 'the FEL flag word is never a breadcrumb'
    assert len(set(stages)) == len(stages) and all(0 < s < 0x10000 for s in stages)
    assert defines['WATCHDOG_MODE'] == 0xb1 and crumbs.interval(0xb1) == 16 and crumbs.interval(0x41) == 4
    assert stages[crumbs.RETURN_ROM] == 'RETURN_ROM' and defines['SVC'] == 0x5c0d
    assert harness.CRUMB_SVC == 0xd4000001 | defines['SVC'] << 5
    arm = crumbs.arm_arguments(0xb1)
    assert '0x7090108' not in arm and arm[:-12] == sum((['writel', hex(crumbs.RTC + o), '0x0']
                                                        for o in crumbs.WORDS.values()), [])
    assert arm[-12:] == ['writel', '0x2050018', '0x16aa0002', 'writel', '0x2050010', '0x16aa0001',
                         'writel', '0x2050014', '0x16aa00b1', 'writel', '0x205000c', '0x14af']
    passed('header-decoder-layout-and-arm-order')
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0000 | EPOCH & 0xffff, last=0x0303 << 16, time=(5 << 29) | 1000,
                 fault=0xfa000000 | 3 << 20 | 1 << 16 | 8 << 8 | 4, esr=0x96000045, elr=0x41012340, far=0x60)
    decoded = crumbs.decode(words, EPOCH)
    assert decoded['last']['name'] == 'RECOGNITION_START' and decoded['last']['core'] == 5
    assert decoded['fault']['esr'] == '0x96000045' and 'EL1 fault on core 3' in decoded['summary']
    words['tag'] ^= 1
    assert not crumbs.decode(words, EPOCH)['this_run']
    passed('decode-stage-fault-and-foreign-session')
    assert defines['FAIL_SVC'] == 0x5c0e and defines['FAIL_LEVEL'] == crumbs.FAIL_LEVEL
    assert defines['FAIL_RETURN'] == 1 << 31
    groups = {k: v for k, v in defines.items() if k.startswith('FAIL_') and k not in ('FAIL_SVC', 'FAIL_LEVEL', 'FAIL_RETURN')}
    assert len(set(groups.values())) == len(groups) and all(0 < v < 16 for v in groups.values())
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0000 | EPOCH & 0xffff, last=crumbs.EL3_STOP << 16 | 15 << 12 | 0x736,
                 fault=0xfa0b0000 | 6 << 20, esr=1 << 31 | 3 << 12 | 60 << 16 | 0x736,
                 elr=0x4101a1c4, far=1 << 28 | 1 << 31 | 2900)
    decoded = crumbs.decode(words, EPOCH)
    f = decoded['board_failure']
    assert decoded['last']['status'] == '15 or more' and decoded['last']['detail'] == '0x736'
    assert f['group'] == 'cpu_return' and f['site'] == 0x736 and f['deadline_seconds'] == 60
    assert f['exception_level'] == 'EL0' and f['core'] == 6 and f['caller_kind'] == 'return address'
    assert f['refusal'] == ['board.fatal already set', 'within 10 ms of the deadline'] and f['counter_ms'] == 2900
    assert 'fault' not in decoded and 'first board failure on core 6 at EL0: cpu_return' in decoded['summary']
    words.update(fault=0xfa0b0000 | 1 << 20 | 5 << 8, esr=2 << 12 | 238, far=0x30002)
    f = crumbs.decode(words, EPOCH)['board_failure']
    assert (f['group'], f['site'], f['exception_level'], f['caller_kind']) == ('thermal', 238, 'EL1', 'statement')
    # An older image's entry-guard refusal in the REQUEST phase: the refusal word's line and detail.
    assert defines['CPU_GUARD'] == 1 << 30 and defines['CPU_AUX'] == 1 << 29
    words.update(esr=1 << 30 | 1 << 29 | (2 << 8) << 16 | 5 << 12 | 192, far=(100 << 10 | 105) << 12 | 42)
    f = crumbs.decode(words, EPOCH)['board_failure']
    assert (f['group'], f['site'], f['phase'], f['cluster'], f['guard_line']) == ('cpu_clock', 192, 2, 0, 42)
    assert f['guard_detail'] == hex(100 << 10 | 105), f
    words.update(esr=1 << 29 | (3 << 8 | 1) << 16 | 5 << 12 | 200, far=4)
    f = crumbs.decode(words, EPOCH)['board_failure']
    assert (f['phase'], f['cluster'], f['status']) == (3, 1, '0x4') and 'guard_line' not in f, f
    # An image without the layout flag packed phase and cluster into the value.
    words.update(esr=5 << 12 | 192, far=2 << 24 | 0x901c)
    f = crumbs.decode(words, EPOCH)['board_failure']
    assert (f['phase'], f['cluster'], f['status'], f['status_bits']) == (2, 0, '0x901c', 16), f
    passed('decode-board-failure-and-stop-status')


def native_cases(image_path, baseline):
    host = load('checked_os_host_marker', 'apps/os/host.py')
    marker = host.watchdog_marker(image_path)
    # Version 4: the WDT0 mode only; an OS run has no length for the marker to name (apps/os/cpu-return.c).
    assert marker == {'mode': 0xb1}, marker
    if baseline:
        assert host.watchdog_marker(baseline) is None
    passed('image-watchdog-marker')
    prior = load('checked_cpu_model', 'checks/cpu-runtime-qualification.py')
    model = lambda: prior.Model(prior.fault.Image(Path(image_path)))
    rtc = lambda m, offset: m.u32(crumbs.RTC + offset)
    # sunstone_crumb (include/sunstone_crumb.h) is inline, so a four-instruction stub makes its SVC: stage
    # SUNSTONE_CRUMB_THERMAL_DONE (0x0221), value 0. The OS stores no progress breadcrumb (LAST holds its stop record):
    # the image's EL1 vector returns by ERET and writes no RTC word.
    m = model()
    stub = 0x41ef0000
    for n, word in enumerate((0xd2804420, 0xd2800001, 0xd40b81a1, 0xd65f03c0)):   # mov x0/x1, svc #0x5c0d, ret
        m.put32(stub + 4 * n, word)
    m.s['crumb_stub'] = stub
    for core in (2, 7):
        m.call(core, 'crumb_stub')
        assert m.stop == 'return' and rtc(m, 0x104) == 0 and rtc(m, 0x10c) == 0, (hex(rtc(m, 0x104)), hex(rtc(m, 0x10c)))
    assert rtc(m, 0x110) == 0, 'a breadcrumb SVC is not a fault'
    passed('el1-svc-breadcrumb-stores-nothing-and-erets')
    def el3_ready(m):
        # The fault record stores only after the EL3 identity-map checks pass:
        # the cached SCTLR/TCR/MAIR/TTBR state and every core's adopted record.
        l1 = m.s['a733_cached_el3_l1']
        for c in range(8):
            m.reg[c].update(scr_el3=0x531, sctlr_el3=0x1005, tcr_el3=0x80823019, mair_el3=0x44ff00, ttbr0_el3=l1)
            record = m.s['a733_cached_records'] + c * 128
            m.uc.mem_write(record, prior.struct.pack('<3Q', prior.EPOCH, c, 3))
            m.put64(record + 64, 0x1005)
            m.put64(record + 72, l1)
    m = model()
    m.core = 3
    el3_ready(m)
    for name, value in (('esr_el1', 0x96000045), ('elr_el1', 0x41012340), ('far_el1', 0x13579bdf)):
        m.reg[3][m.key(name)] = value
    m.call(3, 'a733_cached_cold_fault')
    fault = rtc(m, 0x110)
    assert fault == 0xfa000000 | 3 << 20 | 1 << 16 | 8 << 8 | 4, hex(fault)
    assert (rtc(m, 0x114), rtc(m, 0x118), rtc(m, 0x11c)) == (0x96000045, 0x41012340, 0x13579bdf)
    m.reg[4][m.key('esr_el1')] = 0x2000000
    m.call(4, 'a733_cached_cold_fault')
    assert rtc(m, 0x110) == fault and rtc(m, 0x114) == 0x96000045, 'the first fault is kept'
    passed('el3-first-fault-record', stop=m.stop)
    m = model()
    m.reg[3][m.key('esr_el1')] = 0x96000045
    m.call(3, 'a733_cached_cold_fault')
    assert m.stop == 'park' and rtc(m, 0x110) == 0, 'no RTC store before the EL3 map checks pass'
    passed('el3-fault-record-waits-for-map-checks')
    m = model()
    m.call(0, 'a733_cached_smc', (0, 0))
    assert rtc(m, 0x110) == 0, 'the success SMC records no fault'
    passed('success-smc-records-nothing')
    # The EL3 stop of an OS boot (a staged OS contract, apps/os/boot.c a733_smp_stop): record EL3_STOP and leave WDT0
    # as it is, whatever its mode. The watchdog armed before the OS owns the reset; the stop never shortens, feeds or
    # disarms it (the returning lifetime's shortening of the host-armed WDT0 is gone with that lifetime).
    class Stop(prior.Model):
        # Ends the run at the first store to WDT0 when asked: the reset ending of a stop the OS asked for (resident_reset)
        # begins there, and everything it needs after that point is not what this check proves.
        at_wdt = False
        lose_key = False
        def read(self, uc, access, a, size, value, unused):
            if self.lose_key and a == crumbs.RTC + 0x114:
                self.put32(a, 0)
        def code(self, uc, a, size, unused):
            if a != self.s['a733_smp_stop']:
                super().code(uc, a, size, unused)
        def write(self, uc, access, a, size, value, unused):
            super().write(uc, access, a, size, value, unused)
            if self.at_wdt and 0x02050000 <= a < 0x02051000:
                self.stop = 'wdt0'
                uc.emu_stop()
    layout = elf_image.Image(Path(image_path), {'a733_smp_contract', 'os_stop_record'})
    magic = int(re.search(r'#define A733_OS_CONTRACT_MAGIC UINT64_C\((0x[0-9a-fA-F]+)\)',
                          (ROOT / 'include/a733_board_application.h').read_text())[1], 16)
    staged = layout.address('admission', 'apps/os/boot.c') + layout.layouts['a733_smp_contract']['magic']
    # boot.c's `admitted` is the one of the several statics of that name that lives in the EL3 monitor's own section,
    # beside the staged contract.
    from elftools.elf.elffile import ELFFile
    with open(image_path, 'rb') as f:
        names = [x['st_value'] for x in ELFFile(f).get_section_by_name('.symtab').iter_symbols() if x.name == 'admitted']
    admitted, = [a for a in names if a >> 24 == staged >> 24]
    USB, PCTL, CCU_BUS, CCU_PHY = 0x04100000, 0x04100040, 0x02003304, 0x02003300
    def stop(status, detail, mode=0xb1, usb='absent', reset=False, prepare=None):
        """usb: 'absent' (clock gate closed and reset asserted: the CCU words read 0), 'attached' (running, SoftConn and
        HSEnab set in PCTL) or 'detached' (running, SoftConn already clear)."""
        m = Stop(prior.fault.Image(Path(image_path)))
        m.uc.mem_map(0x02003000, 0x1000)   # CCU's USB0 gate and reset words
        m.uc.mem_map(USB, 0x1000)          # USB0's registers
        m.put64(staged, magic)
        m.put32(0x02050014, mode)
        if usb != 'absent':
            m.put32(CCU_BUS, 1 << 8 | 1 << 24)
            m.put32(CCU_PHY, 1 << 30)
            m.uc.mem_write(PCTL, bytes([0x61 if usb == 'attached' else 0x21]))
        if reset:   # a733_smp_stop's own resident_reset: an admitted contract and the stop status the OS asks for
            m.put32(admitted, 1)
            m.at_wdt = True
        if prepare:
            prepare(m)
        m.call(0, 'a733_smp_stop', (status, detail))
        usb_writes = [(n, size, v) for n, (_, a, size, v) in enumerate(m.writes) if USB <= a < USB + 0x1000]
        wdt_writes = [n for n, (_, a, size, v) in enumerate(m.writes) if 0x02050000 <= a < 0x02051000]
        if usb == 'attached':
            # One byte store of PCTL with SoftConn (bit 6) clear and the other bits kept, before any WDT0 store.
            assert usb_writes and [(w[1], w[2]) for w in usb_writes] == [(1, 0x21)], usb_writes
            assert m.u32(PCTL) & 0x40 == 0 and all(usb_writes[0][0] < n for n in wdt_writes), (usb_writes, wdt_writes)
        else:
            assert not usb_writes, usb_writes   # a stopped controller is not touched; a detached one is not written again
        if reset:
            assert m.stop == 'wdt0' and wdt_writes, (m.stop, wdt_writes)
        else:
            assert m.stop == 'park' and not wdt_writes, (mode, wdt_writes)
        return m
    for mode in (0xb1, 0, 0x41):
        last = rtc(stop(3, 0x736, mode), 0x104)
        assert last == 0x0111 << 16 | 3 << 12 | 0x736, hex(last)
    passed('el3-stop-records-and-leaves-watchdog')
    # USB0 leaves the bus first (include/a733_usb0_detach.h): in a terminal halt (status 3, which waits for WDT0) and in
    # the stop the OS asked for (status 6, whose resident_reset writes WDT0), with the controller running and attached.
    for status in (3, 4):
        stop(status, 0x736, usb='attached')
    stop(3, 0x736, usb='detached')
    stop(6, 1, usb='attached', reset=True)
    stop(6, 1, usb='absent', reset=True)
    passed('el3-stop-detaches-usb0-before-the-watchdog')
    # Stage the supervisor's record. Only a clean stop may publish GP2,
    # and a prior failure owns its three diagnostic words across reset.
    storage_fault = 1 << crumbs.header()[0]['QUIESCE_STORAGE_SERVICE']
    def trial(m):
        m.put64(staged + layout.sizes['a733_smp_contract'] - 6 * 8, 1)  # boot_source in the anonymous union
        rec, fields = layout.address('os_stop_record'), layout.layouts['os_stop_record']
        m.put32(rec + fields['magic'], crumbs.OS_STOP_RECORD_MAGIC)
        m.put32(rec + fields['trial_slot'], 1)
        m.put64(rec + fields['trial_attempt'], 0x123456789abcdef0)
        m.put64(rec + fields['trial_key'], 0x1122334455667788)
        m.lose_key = case == 'lost-key'
        if case == 'storage':
            m.put32(rec + fields['faulted'], storage_fault)
        if case == 'fault':
            m.put32(crumbs.RTC + 0x110, 0xfa010804)
            m.put32(crumbs.RTC + 0x114, 0x96000045)

    for case, detail in (('clean', 7), ('lost-key', 7), ('fault', 7), ('storage', 7), ('unparked', 7 | 32), ('thermal', 5)):
        m = stop(6, detail, reset=True, prepare=trial)
        writes = [(a - crumbs.RTC, v) for _, a, _, v in m.writes if crumbs.RTC <= a < crumbs.RTC + 0x120]
        if case == 'clean':
            assert writes[-1] == (0x108, 0x7a1b0c02) and rtc(m, 0x104) == 0x01116007
            assert [rtc(m, x) for x in (0x10c, 0x11c, 0x114, 0x118)] == [0x9abcdef0, 0x12345678, 0x55667788, 0x11223344]
        else:
            assert [v for a, v in writes if a == 0x108] == [crumbs.FEL_REQUEST], (case, writes)
            if case == 'storage':
                assert rtc(m, 0x114) == storage_fault
            if case == 'fault':
                assert rtc(m, 0x110) == 0xfa010804 and rtc(m, 0x114) == 0x96000045
    passed('el3-trial-requires-clean-stop-and-rtc-readback')
    last = rtc(stop(54, 0x1736), 0x104)
    assert last == 0x0111 << 16 | 15 << 12 | 0x736, hex(last)
    passed('el3-stop-clamps-status')
    board_failure_cases(image_path, prior, model, rtc)


def board_failure_cases(image_path, prior, model, rtc):
    """The first board_fail names its site, value, caller, core and level."""
    class El1(prior.Model):
        # An SVC from EL1h: SPSR.M = 5 and the current-EL SPx sync vector.
        def code(self, uc, a, size, unused):
            if self.image.insn(uc, a).mnemonic == 'svc':
                super().code(uc, a, size, unused)
                self.set('spsr_el1', 5)
                uc.reg_write(prior.UC_ARM64_REG_PC, self.s['a733_cached_el1_vectors'] + 4 * 128)
                return
            super().code(uc, a, size, unused)
    sentinel = prior.fault.SENTINEL & 0xffffffff
    from elftools.elf.elffile import ELFFile
    with open(image_path, 'rb') as f:
        symbols = {x.name: x['st_value'] for x in ELFFile(f).get_section_by_name('.symtab').iter_symbols()
                   if x.name in ('fail_recorded', 'ss_fail')}
    m = model()
    m.call(2, 'board_fail', (0x1234,))
    site = rtc(m, 0x114)
    assert m.stop == 'return' and rtc(m, 0x110) == 0xfa0b0000 | 2 << 20, hex(rtc(m, 0x110))
    assert site >> 31 and site >> 12 & 0x7ffff == 1 and site & 0xfff, hex(site)
    assert (rtc(m, 0x118), rtc(m, 0x11c)) == (sentinel, 0x1234)
    first = [rtc(m, o) for o in (0x110, 0x114, 0x118, 0x11c)]
    m.call(5, 'board_fail_at', (0x5123, 7, 0x41001234))
    assert m.stop == 'return' and [rtc(m, o) for o in (0x110, 0x114, 0x118, 0x11c)] == first, 'first writer wins'
    # Even with the RAM claim lost, the vector keeps an earlier record.
    claim = symbols['fail_recorded']
    assert m.u32(claim) == 1
    m.put32(claim, 0)
    m.call(5, 'board_fail_at', (0x5123, 7, 0x41001234))
    assert [rtc(m, o) for o in (0x110, 0x114, 0x118, 0x11c)] == first, 'the vector keeps a set FAULT'
    passed('board-fail-first-record-el0', site=hex(site))
    m = El1(prior.fault.Image(Path(image_path)))
    m.call(1, 'board_fail_at', (0x5123, 9, 0x41001234))
    assert m.stop == 'return' and rtc(m, 0x110) == 0xfa0b0000 | 1 << 20 | 5 << 8, hex(rtc(m, 0x110))
    assert (rtc(m, 0x114), rtc(m, 0x118), rtc(m, 0x11c)) == (0x5123, 0x41001234, 9)
    passed('board-fail-record-el1')
    # An application's ss_fail(detail): the decoder names the group, the
    # detail and the symbolized caller from the image.
    class Suspend(prior.Model):
        # ss_fail ends in `for (;;) vTaskSuspend(NULL)`. The scheduler never resumes a suspended task, so the first
        # vTaskSuspend call is where the failing task leaves the core; this model has no scheduler to switch away
        # and would otherwise return from the kernel command into the loop for ever.
        suspended = None
        def code(self, uc, a, size, unused):
            if a == self.s['vTaskSuspend']:
                self.suspended = uc.reg_read(prior.fault.REGS[0])
                self.stop = 'park'
                uc.emu_stop()
                return
            super().code(uc, a, size, unused)
    m = Suspend(prior.fault.Image(Path(image_path)))
    m.call(4, 'ss_fail', (0x123,))
    site = rtc(m, 0x114)
    # ss_fail does not return: after the record, its task suspends itself (vTaskSuspend(NULL)) and the core parks.
    assert m.stop == 'park' and m.suspended == 0, (m.stop, m.suspended)
    assert site == 1 << 31 | 4 << 12 | 0x123 and rtc(m, 0x118) == sentinel, (m.stop, hex(site))
    words = {name: rtc(m, offset) for name, offset in crumbs.WORDS.items()}
    words['tag'] = 0x5c0d0000 | EPOCH & 0xffff
    # The model's caller is a sentinel; a return address inside the image
    # shows the symbolization.
    words['elr'] = symbols['ss_fail'] + 4
    decoded = crumbs.decode(words, EPOCH, image_path)
    f = decoded['board_failure']
    assert (f['group'], f['site_kind'], f['site'], f['value'], f['core'], f['exception_level']) == (
        'application', 'detail', 0x123, '0x123', 4, 'EL0'), f
    assert f['caller_source'].startswith('ss_fail') and 'apps/os/application.c' in f['caller_source'], f
    assert 'first board failure on core 4 at EL0: application detail 0x123' in decoded['summary'], decoded['summary']
    passed('application-failure-site', summary=decoded['summary'])
    m = model()
    m.put32(crumbs.RTC + 0x110, 0xfa010000 | 3 << 20 | 8 << 8 | 4)
    m.call(2, 'board_fail', (0,))
    assert rtc(m, 0x110) == 0xfa010000 | 3 << 20 | 8 << 8 | 4 and rtc(m, 0x114) == 0, 'an earlier fault is kept'
    passed('board-fail-keeps-earlier-fault')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--baseline', type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    header_cases()
    if args.image:
        native_cases(args.image, args.baseline)
    (args.out / 'results.json').write_text(json.dumps({'physical_access': False, 'cases': rows}, indent=1) + '\n')
    print('PASS returning watchdog:', len(rows), 'cases')


if __name__ == '__main__':
    main()
