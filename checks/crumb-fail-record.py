#!/usr/bin/env python3
"""The retained failure record keeps the first failure.

The EL1 vector's first-failure call (SVC #0x5c0e, `.Lfail_record` of apps/os/continue.S) stores a failure's site, value and caller in the
RTC words that a watchdog reset preserves. What fails after an application's failure is its consequence (the supervisor's end of the boot,
the owners that see the closed board), so no later failure replaces a record: the application's value and caller would be lost.

The block is cut out of apps/os/continue.S, assembled for AArch64 and run in Unicorn with the RTC page mapped, on seeded records and on
clear words. A mutant without the test of FAULT must fail. The decoder (tools/a733-crumbs.py) still reads level 0xc of older images, where
a device's failure replaced an application's.
"""
import argparse
import importlib.util
import re
import struct
import subprocess
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_SP, UC_ARM64_REG_CPACR_EL1

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/continue.S', 'apps/os/boot.c', 'tools/a733-crumbs.py']
RTC, CODE, STACK = 0x07090000, 0x100000, 0x300000
if not __debug__:
    raise RuntimeError('checks require assertions')


def block():
    lines = (ROOT / 'apps/os/continue.S').read_text().split('\n')
    i = next(k for k, l in enumerate(lines) if l.startswith('.Lfail_record:'))
    j = next(k for k in range(i, len(lines)) if lines[k].startswith('.Lexit:'))
    return '\n'.join(lines[i:j])


def assemble(text, directory, clang='clang-21', lld=None, entry='.Lfail_record'):
    lld = lld or Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld'
    directory.mkdir(parents=True, exist_ok=True)
    source = directory / 'handler.S'
    source.write_text('.text\n.global entry\nentry:\n'
                      '    stp x0, x1, [sp, #-16]!\n    b ' + entry + '\n' + text.replace('eret', 'b done') +
                      '\ndone:\n    nop\n.global finish\nfinish:\n    nop\n')
    obj, image = directory / 'handler.o', directory / 'handler.bin'
    subprocess.run([clang, '--target=aarch64-none-elf', '-I', str(ROOT / 'apps/os'),
                    '-c', str(source), '-o', str(obj)], check=True)
    subprocess.run([str(lld), '-Ttext=%#x' % CODE, '--image-base=0', '-e', 'entry', '--oformat=binary', '-o', str(image), str(obj)], check=True,
                   capture_output=True)
    return image.read_bytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    text = block()
    cases = [
        # (name, FAULT, ESR, new site)
        ('the first failure', 0, 0, 0x80004ff0),
        ('an application failure kept against a device failure', 0xfa0b0000, 0x80004ff0, 0x80008e5a),
        ('an application failure at EL1 on core 1 kept against the supervisor', 0xfa1b0400, 0x80004753, 0x00001054),
        ('an application failure kept against another application failure', 0xfa0b0000, 0x80004ff0, 0x80004100),
        ('a device failure kept against another device', 0xfa0b0000, 0x80008e5a, 0x80009001),
        ('a fault record kept', 0xfa010400, 0x80004ff0, 0x80008e5a),
    ]

    def check(text, label, expect_all=True):
        code = assemble(text, args.output / label)
        symbols = subprocess.run(['llvm-nm-21', str(args.output / label / 'handler.o')], capture_output=True, text=True).stdout
        finish = int(re.search(r'^([0-9a-f]+) T finish', symbols, re.M).group(1), 16)
        done = CODE + finish
        wrong = []
        for name, fault, esr, site in cases:
            uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            uc.mem_map(CODE, 0x100000); uc.mem_write(CODE, code)
            uc.mem_map(STACK, 0x10000)
            uc.mem_map(RTC, 0x1000)
            uc.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20)
            for offset, v in {0x110: fault, 0x114: esr, 0x118: 0x11111111, 0x11c: 0x22222222}.items():
                uc.mem_write(RTC + offset, struct.pack('<I', v))
            uc.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
            uc.reg_write(UC_ARM64_REG_X0, site)
            uc.reg_write(UC_ARM64_REG_X1, 0x5555)
            uc.reg_write(UC_ARM64_REG_X2, 0xabcd1234)
            uc.emu_start(CODE, done, count=1000)
            got = struct.unpack('<4I', bytes(uc.mem_read(RTC + 0x110, 16)))
            want = (fault, esr, 0x11111111, 0x22222222) if fault else (got[0], site, 0xabcd1234, 0x5555)
            if not fault and got[0] & 0xff0f0000 != 0xfa0b0000:
                wrong.append('%s: FAULT %#x' % (name, got[0]))
            if got != want:
                wrong.append('%s: %s, wanted %s' % (name, [hex(x) for x in got], [hex(x) for x in want]))
        return wrong
    problem = check(text, 'real')
    assert not problem, problem
    old = 'cbnz w4, 1f'
    assert text.count(old) == 1
    assert check(text.replace(old, 'nop'), 'mutant'), 'the check did not notice a replaced record'
    # The result word (SVC #0x5c0f, .Lresult_record): a finished application's payload bytes, first word and marker,
    # stored only while FAULT is clear.
    def result(text, label):
        code = assemble(text, args.output / label, entry='.Lresult_record')
        symbols = subprocess.run(['llvm-nm-21', str(args.output / label / 'handler.o')], capture_output=True, text=True).stdout
        done = CODE + int(re.search(r'^([0-9a-f]+) T finish', symbols, re.M).group(1), 16)
        wrong = []
        for name, fault, stored in (('FAULT clear', 0, True), ('after a failure', 0xfa1c4753, False)):
            uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            uc.mem_map(CODE, 0x100000); uc.mem_write(CODE, code); uc.mem_map(STACK, 0x10000); uc.mem_map(RTC, 0x1000)
            uc.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20)
            uc.mem_write(RTC + 0x110, struct.pack('<4I', fault, 0x11111111, 0x22222222, 0x33333333))
            uc.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
            uc.reg_write(UC_ARM64_REG_X0, 0x7d1c0955); uc.reg_write(UC_ARM64_REG_X1, 16)
            uc.emu_start(CODE, done, count=1000)
            got = struct.unpack('<4I', bytes(uc.mem_read(RTC + 0x110, 16)))
            want = (fault, 16, 0x52534c54, 0x7d1c0955) if stored else (fault, 0x11111111, 0x22222222, 0x33333333)
            if got != want:
                wrong.append('%s: %s, wanted %s' % (name, [hex(x) for x in got], [hex(x) for x in want]))
        return wrong
    problem = result(text, 'result')
    assert not problem, problem
    for name, old, new in (('the result word without the FAULT test', 'cbnz w2, 4f', 'nop'),):
        assert text.count(old) == 1, name
        assert result(text.replace(old, new), 'result-mutant-' + str(abs(hash(name)) % 1000)), 'the check did not notice ' + name
    spec = importlib.util.spec_from_file_location('crumbs', ROOT / 'tools/a733-crumbs.py')
    crumbs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(crumbs)
    assert crumbs.FAIL_LEVEL_SECOND == 0xc
    defines, _ = crumbs.header()
    # The application stop at board line 408 used to look like a PC. Only the new exact site marks packed ELR.
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0001, last=crumbs.EL3_STOP << 16 | 0x5006, fault=0xfa0b0400,
                 esr=defines['BOARD_STOP'], elr=0x260003fb)
    decoded = crumbs.decode(words, 1)
    record = decoded['board_failure']
    assert record['group'] == 'board' and record['caller_kind'] == 'resident stop' and 'caller_source' not in record
    assert record['stop_reason'] == 2 and record['stop_task'] == 6 and record['stop_age_ms'] == 1019
    assert 'after wake or alarm' in decoded['summary'] and 'task 6 (application), age 1019 ms' in decoded['summary']
    for site, caller in ((0x1000 | 408, 0x260003fb), (defines['BOARD_STOP'] | 714, 0x41001234)):
        words.update(esr=site, elr=caller)
        record = crumbs.decode(words, 1)['board_failure']
        assert record['caller_kind'] == 'statement' and record['caller'] == hex(caller) and 'stop_reason' not in record
    words.update(esr=defines['BOARD_STOP'], elr=0x60000000)
    assert 'watchdog reload refused), task 0 (none)' in crumbs.decode(words, 1)['summary']
    words.update(elr=0x49ffffff, far=0x1234)
    decoded = crumbs.decode(words, 1)
    assert 'task 9 (radio), age at least 16777215 ms, value 0x1234' in decoded['summary']
    owners = {v: k[len('QUIESCE_'):].lower().removesuffix('_owner')
              for k, v in defines.items() if k.startswith('QUIESCE_')}
    assert len(owners) == 30 and defines['QUIESCE_I2C'] == 13 and defines['QUIESCE_BLUETOOTH'] == 20 and defines['QUIESCE_CE'] == 21
    assert defines['QUIESCE_APPLICATION'] == 22 and defines['QUIESCE_STORAGE_SERVICE'] == 23
    assert defines['QUIESCE_USB0'] == 12 and defines['FAIL_USB0'] != defines['FAIL_QUIESCE']
    usb0_site = (0x80000000 | defines['FAIL_USB0'] << 24 | defines['QUIESCE_USB0'] << 16 |
                 defines['FAIL_QUIESCE'] << 12 | 24)
    usb0 = crumbs.board_failure({'fault': 0xfa0c0000, 'esr': usb0_site,
                                 'elr': 0x41001234, 'far': 1}, defines, None)
    assert usb0['owner'] == 'usb0' and usb0['source_group'] == 'usb0' and usb0['code'] == 24
    for owner, name in owners.items():
        site = 0x8100c901 | owner << 16
        record = crumbs.board_failure({'fault': 0xfa0c0000, 'esr': site,
                                       'elr': 0x41001234, 'far': 0x902}, defines, None)
        assert record['owner'] == name and record['code'] == 0x901
        assert record['source_group'] == 'board' and record['value'] == '0x902'
    for phase, name in enumerate(('unverified', 'fat1', 'fat2', 'directory', 'fsinfo',
                                  'dirty1', 'dirty2', 'clean1', 'clean2', 'raw', 'failed', 'protocol')):
        site = 0x8100c921 | defines['QUIESCE_STORAGE'] << 16
        site += phase
        words = dict.fromkeys(crumbs.WORDS, 0)
        words.update(tag=0x5c0d0001, fault=0xfa0c0000, esr=site,
                     elr=0x41001234, far=0xfedcba98)
        decoded = crumbs.decode(words, 1)
        record = decoded['board_failure']
        assert record['session'] == 0xfedcba98 and record['storage_phase'] == name, record
        assert 'SESSION 0xfedcba98, phase ' + name in decoded['summary'], decoded['summary']
    # The stage 3 card boot's words (run 78184094) as images before 2026-12-16 kept the application's site: hello-compute's input check
    # (ss_fail(0x753), apps/os/application.c) on core 1, then the thermal owner's liveness failure.
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0dfa45, last=0x01115fff, fault=0xfa1c4753, esr=0x2156, elr=0x410a80d0, far=0x20000101)
    decoded = crumbs.decode(words, 0xfa45)
    record = decoded['board_failure']
    assert record['application_detail'] == 0x753 and record['core'] == 1 and record['group'] == 'thermal', record
    assert 'application failure 0x753 on core 1, then a device failure: thermal' in decoded['summary'], decoded['summary']
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0dfa45, last=0x01115000, esr=16, elr=0x52534c54, far=0x7d1c0955)
    decoded = crumbs.decode(words, 0xfa45)
    assert decoded['result'] == {'payload_bytes': 16, 'first_word': '0x7d1c0955'}, decoded
    assert 'result 0x7d1c0955 (16 bytes)' in decoded['summary'], decoded['summary']
    # The resident reset keeps LAST and the core. TIME no longer reports elapsed time during fallback.
    words.update(last=0x01116003)
    for time, attempt in ((0x12530001, 'S_WDG'), (0x12530802, 'PMIC restart'), (0x12530003, 'WDT0 re-arm')):
        decoded = crumbs.decode(dict(words, time=time), 0xfa45)
        last = decoded['last']
        assert last['value'] == 0x6003 and last['core'] == 0 and last['reset_attempt'] == attempt
        assert 'seconds_since_power_on' not in last and attempt in decoded['summary']
    for stop, time in ((0x01115000, 0x12530001), (0x01116003, 0x52530001), (0x01116003, 0x12530801)):
        last = crumbs.decode(dict(words, last=stop, time=time), 0xfa45)['last']
        assert last['core'] == time >> 29 and 'reset_attempt' not in last
        assert last['seconds_since_power_on'] == round((time & 0x1fffffff) * 1024 / 24e6, 4)
    # Radio platform retention records (group 0xe).
    radio_aux = (42 & 63) | (2 << 6) | (1 << 10) | (1 << 14)  # RSTAGE_ABORT_PM1, RECOVER_DISCONNECT, CONNECTING, expired
    radio_far = (328 & 0xfff) | (9 << 12) | (2 << 16) | (1 << 20) | (4 << 23) | (3 << 26)
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0007, last=0x01115744, fault=0xfa1b0400,
                 esr=(defines['FAIL_RADIO'] << 12) | 1074 | (radio_aux << 16), elr=0x41002220, far=radio_far)
    decoded = crumbs.decode(words, 7)
    rec = decoded['board_failure']
    assert rec['group'] == 'radio' and rec['site'] == 1074 and rec['platform_stage'] == 42, rec
    assert rec['recover_name'] == 'DISCONNECT' and rec['board_stage_name'] == 'CONNECTING' and rec['deadline_expired'], rec
    assert rec['station_fail_line'] == 328 and rec['station_stage_name'] == 'MANAGEMENT' and rec['transport_error_name'] == 'TIMEOUT', rec
    assert rec['wifi_error_name'] == 'TIME_ERROR' and rec['wifi_link_name'] == 'DISCONNECTING' and not rec['clocks_failed'], rec
    assert 'recover DISCONNECT' in decoded['summary'] and 'transport TIMEOUT' in decoded['summary'], decoded['summary']
    # When station_fail_line is 0, FAR bits 15:12 == 0xf carry host state, sunxi_sdio_event_prepare return path and host error.
    radio_aux2 = (35 & 63) | (0 << 6) | (5 << 10) | (1 << 13)  # RSTAGE_SHUTDOWN_PM1, NONE, SCANNED, stop_requested
    radio_far2 = (6 & 15) | (4 << 4) | (2 << 8) | (0xf << 12) | (6 << 23)  # FAULT, PREPARE_FAULT, TIMEOUT, link SECURED
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0007, last=0x01115744, fault=0xfa1b0500,
                 esr=(defines['FAIL_RADIO'] << 12) | 433 | (radio_aux2 << 16), elr=0x41002224, far=radio_far2)
    decoded = crumbs.decode(words, 7)
    rec = decoded['board_failure']
    assert rec['group'] == 'radio' and rec['site'] == 433 and rec['platform_stage'] == 35 and rec['stop_requested'], rec
    assert rec['station_fail_line'] == 0 and rec['host_state_name'] == 'FAULT' and rec['prepare_fail_name'] == 'FAULT' and rec['host_error_name'] == 'TIMEOUT', rec
    assert 'host FAULT prepare_fail FAULT error TIMEOUT' in decoded['summary'], decoded['summary']
    print('PASS failure record: the first failure is stored and nothing replaces it; 6 seeded records, 1 mutant fails; supervisor, owner, stage 3 and '
          'radio decode; result word: 2 cases, 1 mutant fails, decoded')



if __name__ == '__main__':
    main()
