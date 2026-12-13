#!/usr/bin/env python3
"""The retained failure record keeps the first failure, except that a device failure after an application failure replaces it (level 0xc).

The EL1 vector's first-failure call (SVC #0x5c0e, `.Lfail_record` of apps/os/vectors.patch) stores a failure's site, value and caller in the
RTC words that a watchdog reset preserves. An application's failure is the first record of every failure return, and a device that then
fails (the NPU, the GPU) would be invisible. The handler now lets one device failure replace an application's record, FAULT's level
becoming 0xc (SUNSTONE_CRUMB_FAIL_LEVEL_SECOND), and the decoder (tools/a733-crumbs.py) says so. FAULT's bits 15:0 then keep the application's
site (group 4 << 12 | detail) and bits 22:20 its core, because after a card boot the reset loses the DRAM result that holds the rest.

The block is cut out of the patch, assembled for AArch64 and run in Unicorn with the RTC page and the sealed lifetime word mapped, on five
seeded records: an application's record replaced by a device's (site, value and caller are the device's, FAULT's level is 0xc and its low
half is the application's site), the same from an application at EL1 on core 1, an application's record kept against another application failure, a second record kept against a third failure, a device's record kept against
another device, and a fault record kept. Three mutants must fail: the replacement removed, the replacement without the test that the first
record is an application's, and the replacement without the application's site. The decoder must name both failures.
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
CHECK_INPUTS = ['apps/os/vectors.patch', 'apps/os/sealed-lifetime.h']
RTC, CODE, STACK = 0x07090000, 0x100000, 0x300000
if not __debug__:
    raise RuntimeError('checks require assertions')


def block():
    lines = (ROOT / 'apps/os/vectors.patch').read_text().split('\n')
    i = next(k for k, l in enumerate(lines) if l.startswith('+.Lfail_record:'))
    j = next(k for k in range(i, len(lines)) if lines[k].startswith('+.Lqualification:'))
    return '\n'.join(l[1:] for l in lines[i:j])


def assemble(text, directory, clang='clang-21', lld=None, entry='.Lfail_record'):
    lld = lld or Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld'
    directory.mkdir(parents=True, exist_ok=True)
    source = directory / 'handler.S'
    source.write_text('#include "sealed-lifetime.h"\n.text\n.global entry\nentry:\n'
                      '    stp x0, x1, [sp, #-16]!\n    b ' + entry + '\n' + text.replace('eret', 'b done') +
                      '\ndone:\n    nop\n.global finish\nfinish:\n    nop\n.balign 4096\n.global os_crumb_lifetime\nos_crumb_lifetime:\n    .word 0\n')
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
    assert text.count('cbnz w4, .Lfail_second') == 1
    cases = [
        # (name, FAULT, ESR, new site, expected replaced)
        ('an application failure replaced by a device failure', 0xfa0b0000, 0x80004ff0, 0x80008e5a, True),
        ('an application failure at EL1 on core 1 replaced by a device failure', 0xfa1b0400, 0x80004753, 0x00002156, True),
        ('a registered storage fault names its owner', 0xfa0b0000, 0x80004ff0, 0x8106c901, True),
        ('an application failure kept against another application failure', 0xfa0b0000, 0x80004ff0, 0x80004100, False),
        ('a second record kept against a third failure', 0xfa0c0000, 0x80008e5a, 0x80009001, False),
        ('a device failure kept against another device', 0xfa0b0000, 0x80008e5a, 0x80009001, False),
        ('a fault record kept', 0xfa010400, 0x80004ff0, 0x80008e5a, False),
    ]

    def check(text, label, expect_all=True):
        code = assemble(text, args.output / label)
        symbols = subprocess.run(['llvm-nm-21', str(args.output / label / 'handler.o')], capture_output=True, text=True).stdout
        sealed = int(re.search(r'^([0-9a-f]+) T os_crumb_lifetime', symbols, re.M).group(1), 16)
        finish = int(re.search(r'^([0-9a-f]+) T finish', symbols, re.M).group(1), 16)
        done = CODE + finish
        wrong = []
        for name, fault, esr, site, replaced in cases:
            uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            uc.mem_map(CODE, 0x100000); uc.mem_write(CODE, code)
            uc.mem_map(STACK, 0x10000)
            uc.mem_map(RTC, 0x1000)
            uc.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20)
            for offset, v in {0x110: fault, 0x114: esr, 0x118: 0x11111111, 0x11c: 0x22222222}.items():
                uc.mem_write(RTC + offset, struct.pack('<I', v))
            uc.mem_write(CODE + sealed, struct.pack('<I', 3))
            uc.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
            uc.reg_write(UC_ARM64_REG_X0, site)
            uc.reg_write(UC_ARM64_REG_X1, 0x5555)
            uc.reg_write(UC_ARM64_REG_X2, 0xabcd1234)
            uc.emu_start(CODE, done, count=1000)
            got = struct.unpack('<4I', bytes(uc.mem_read(RTC + 0x110, 16)))
            want = ((fault & 0xfff00000 | 0xc0000 | esr & 0xffff, site, 0xabcd1234, 0x5555) if replaced
                    else (fault, esr, 0x11111111, 0x22222222))
            if got != want:
                wrong.append('%s: %s, wanted %s' % (name, [hex(x) for x in got], [hex(x) for x in want]))
        return wrong
    problem = check(text, 'real')
    assert not problem, problem
    for name, old, new in (('the replacement removed', 'cbnz w4, .Lfail_second', 'cbnz w4, 1f'),
                           ('the replacement without the test that the first record is an application\'s', 'b.ne 1b\n    ubfx w5, w0, #12, #4',
                            'nop\n    ubfx w5, w0, #12, #4'),
                           ('the replacement without the application\'s site', 'bfxil w4, w5, #0, #16', 'nop')):
        assert text.count(old) == 1, name
        assert check(text.replace(old, new), 'mutant-' + str(abs(hash(name)) % 1000)), 'the check did not notice ' + name
    # The result word (SVC #0x5c0f, .Lresult_record): a finished application's payload bytes, first word and marker,
    # stored only while FAULT is clear and only under the returning (3) and resident (2) lifetimes.
    def result(text, label):
        code = assemble(text, args.output / label, entry='.Lresult_record')
        symbols = subprocess.run(['llvm-nm-21', str(args.output / label / 'handler.o')], capture_output=True, text=True).stdout
        sealed = int(re.search(r'^([0-9a-f]+) T os_crumb_lifetime', symbols, re.M).group(1), 16)
        done = CODE + int(re.search(r'^([0-9a-f]+) T finish', symbols, re.M).group(1), 16)
        wrong = []
        for name, lifetime, fault, stored in (('returning, FAULT clear', 3, 0, True), ('resident, FAULT clear', 2, 0, True),
                                              ('resident after a failure', 2, 0xfa1c4753, False), ('supervised', 1, 0, False)):
            uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            uc.mem_map(CODE, 0x100000); uc.mem_write(CODE, code); uc.mem_map(STACK, 0x10000); uc.mem_map(RTC, 0x1000)
            uc.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20)
            uc.mem_write(RTC + 0x110, struct.pack('<4I', fault, 0x11111111, 0x22222222, 0x33333333))
            uc.mem_write(CODE + sealed, struct.pack('<I', lifetime))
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
    for name, old, new in (('the result word without the FAULT test', 'cbnz w2, 4f', 'nop'),
                           ('the result word without the lifetime test', 'b.ne 4f\n3:', 'nop\n3:')):
        assert text.count(old) == 1, name
        assert result(text.replace(old, new), 'result-mutant-' + str(abs(hash(name)) % 1000)), 'the check did not notice ' + name
    spec = importlib.util.spec_from_file_location('crumbs', ROOT / 'tools/a733-crumbs.py')
    crumbs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(crumbs)
    assert crumbs.FAIL_LEVEL_SECOND == 0xc
    defines, _ = crumbs.header()
    owners = {v: k[len('QUIESCE_'):].lower().removesuffix('_owner')
              for k, v in defines.items() if k.startswith('QUIESCE_')}
    assert len(owners) == 24 and defines['QUIESCE_I2C'] == 13 and defines['QUIESCE_BLUETOOTH'] == 20 and defines['QUIESCE_CE'] == 21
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
    # The stage 3 card boot's words (run 78184094) with the application's site the handler now keeps: hello-compute's input check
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
    # Radio platform and CE engine retention records (groups 0xe and 0xd with CE_ENGINE bit 30).
    radio_aux = (42 & 63) | (2 << 6) | (1 << 10) | (1 << 14)  # RSTAGE_ABORT_PM1, RECOVER_DISCONNECT, CONNECTING, expired
    radio_far = (328 & 0xfff) | (9 << 12) | (2 << 16) | (1 << 20) | (4 << 23) | (3 << 26)
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0007, last=0x01115744, fault=0xfa1b0400,
                 esr=(defines['FAIL_RADIO'] << 12) | 1074 | (radio_aux << 16), elr=0x41002220, far=radio_far)
    decoded = crumbs.decode(words, 7)
    rec = decoded['board_failure']
    assert rec['group'] == 'radio' and rec['site'] == 1074 and rec['platform_stage'] == 42, rec
    assert rec['recover_name'] == 'DISCONNECT' and rec['board_stage_name'] == 'CONNECTING' and rec['deadline_expired'], rec
    assert rec['session_fail_line'] == 328 and rec['session_stage_name'] == 'MANAGEMENT' and rec['transport_error_name'] == 'TIMEOUT', rec
    assert rec['wifi_error_name'] == 'TIME_ERROR' and rec['wifi_link_name'] == 'DISCONNECTING' and not rec['clocks_failed'], rec
    assert 'recover DISCONNECT' in decoded['summary'] and 'transport TIMEOUT' in decoded['summary'], decoded['summary']
    # When session_fail_line is 0, FAR bits 15:12 == 0xf carry host state, sunxi_sdio_event_prepare return path and host error.
    radio_aux2 = (35 & 63) | (0 << 6) | (5 << 10) | (1 << 13)  # RSTAGE_SHUTDOWN_PM1, NONE, SCANNED, stop_requested
    radio_far2 = (6 & 15) | (4 << 4) | (2 << 8) | (0xf << 12) | (6 << 23)  # FAULT, PREPARE_FAULT, TIMEOUT, link SECURED
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0007, last=0x01115744, fault=0xfa1b0500,
                 esr=(defines['FAIL_RADIO'] << 12) | 433 | (radio_aux2 << 16), elr=0x41002224, far=radio_far2)
    decoded = crumbs.decode(words, 7)
    rec = decoded['board_failure']
    assert rec['group'] == 'radio' and rec['site'] == 433 and rec['platform_stage'] == 35 and rec['stop_requested'], rec
    assert rec['session_fail_line'] == 0 and rec['host_state_name'] == 'FAULT' and rec['prepare_fail_name'] == 'FAULT' and rec['host_error_name'] == 'TIMEOUT', rec
    assert 'host FAULT prepare_fail FAULT error TIMEOUT' in decoded['summary'], decoded['summary']
    ce_aux = 3 | (0 << 3) | (1 << 5) | (1 << 6) | (7 << 7) | (1 << 13)  # WAIT, TRNG, requested, expired, 7 blocks, finished
    words = dict.fromkeys(crumbs.WORDS, 0)
    words.update(tag=0x5c0d0007, last=0x01115744, fault=0xfa1b0400,
                 esr=(defines['FAIL_CE'] << 12) | 163 | (ce_aux << 16) | defines['CE_ENGINE'],
                 elr=0x41003330, far=(0x0010 | (0x0002 << 16)))
    decoded = crumbs.decode(words, 7)
    rec = decoded['board_failure']
    assert rec['group'] == 'ce' and rec['ce_kind'] == 'engine_retained' and rec['site'] == 163, rec
    assert rec['ce_stage_name'] == 'WAIT' and rec['ce_operation_name'] == 'TRNG' and rec['pool_requested'] and rec['deadline_expired'], rec
    assert rec['pool_blocks'] == 7 and rec['ce_finished'] and not rec['clocks_failed'] and rec['status_ns'] == '0x10' and rec['error_ns'] == '0x2', rec
    assert 'CE engine retained: stage WAIT, op TRNG' in decoded['summary'], decoded['summary']
    print('PASS second record: a device failure replaces an application failure in the retained words (level 0xc) and nothing else replaces a record; '
          '7 seeded records, 20 owner decodes, the stage 3 words, radio/CE retention decodes, 3 mutants fail; result word: 4 cases, 2 mutants fail, decoded')


if __name__ == '__main__':
    main()
