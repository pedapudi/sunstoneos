#!/usr/bin/env python3
"""Check the linked OS image's EL3 admission of the version-3 OS contract (apps/os/admission.c).

The contract is the whole handoff to the OS: the card's stage 2 or the bench runner's launcher (apps/os/bench-launch.c)
writes it, and EL3 admits it before anything else runs. The check executes the image's own a733_smp_contract_valid
(with a733_smp_contract_refusal), a733_smp_refusal_detail, os_boot_prepare, a733_smp_result_magic and
a733_smp_power_address under the shared Unicorn machine of checks/os-boot-record.py, at EL3 with modeled system
registers, and requires for each image:

  profile      os_contract_profile names the OS contract magic and version 3;
  card         a card contract (boot source 1, WDT0 as the card's gate arms it: mode 0xb1, configuration 1,
               output 2, expiry 16 s after arming, no volume) is admitted, and os_boot_prepare then records its source, identity, arming time and mode with ready 1;
  bench        a bench contract (boot source 2, mode 0x41, expiry 4 s after arming, a volume on a 2 MiB boundary at or
               above 0x48000000, below 4 GiB, outside the application image area) is admitted likewise, its volume in
               the record; every term the admission names refuses with its named detail
               (a733_smp_refusal_detail(1, 1), the board's stop detail): magic,
               version and size; build ID; epoch, generation and inverse generation; boot source; armed after now;
               startup deadline other than one second after arming, or passed; expiry other than the mode's interval; the other source's watchdog mode, the FEL flag and the redirect; a bench
               volume below the floor, unaligned, empty, of partial sectors, beyond 4 GiB or over the application image;
               a card contract with a volume or BENCH write proof; and the diagnostic_deadline word, the old finish
               time, is not read: a bench contract with any value there is admitted;
  record       os_boot_prepare refuses after a refused admission and on a second call;
  stop detail  a stop other than the admission's keeps its detail; after an admission, a staged contract that changed
               names the stale source, and one that did not names the stale result;
  result       the result magic is the OS result magic, and the power policy word 0x07052000 + core * 0x1000 of cores 1
               to 7 is writable (the start releases each core from static OFF) and that of core 0 is not.
  SD recovery  a failed write retries after matching identification. A change or unavailable requery retires the session.
Usage: os-contract-admission.py [--image ELF ...] [--sd-recovery-image ELF] --output DIR
"""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import struct
import sys

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'checks'))
import harness  # noqa: E402,F401  Refuses to run with assertions disabled.

GATE_RUNS = [['--image', '{elf:sup}', '--image', '{elf:card-profile}',
              '--sd-recovery-image', '{elf:os-deadline-owners}', '--output', '{output}']]
CHECK_INPUTS = ['checks/os-boot-record.py', 'apps/os/admission.c', 'include/a733_admission_refusal.h',
                'include/a733_board_application.h', 'platform/a733-smp-cached/boot.h', 'apps/os/large_sd.c',
                'apps/os/os-boot.h', 'apps/os/sd_hw.h', 'apps/os/board.h', 'include/a733_native_usb.h',
                'include/device_memory_pool.h', 'include/sunxi_mmc.h', 'include/a733_mmc_platform.h',
                'drivers/storage/a733_storage_bounds.c', 'drivers/storage/a733_storage_fence.c']
spec = importlib.util.spec_from_file_location('os_contract_boot_record', ROOT / 'checks/os-boot-record.py')
record = importlib.util.module_from_spec(spec)
spec.loader.exec_module(record)
HZ = record.HZ
NO_DEADLINE = record.NO_DEADLINE
STAGED = 0x42004000           # A733_SMP_CONTRACT_ADDRESS: where the writer stages the contract
CONTRACT = record.CONTRACT    # the EL3 copy that the admission checks
HEADER = (ROOT / 'include/a733_board_application.h').read_text()
REFUSAL = (ROOT / 'include/a733_admission_refusal.h').read_text()
ARMED, NOW = 24, HZ // 10
VOLUME = (0x60000000, 32 << 20)


def constant(text, name):
    found = re.search(r'#define\s+%s\s+(?:UINT64_C\()?(0x[0-9a-fA-F]+|\d+)' % name, text)
    assert found, name
    return int(found[1], 0)


CONTRACT_MAGIC = constant(HEADER, 'A733_OS_CONTRACT_MAGIC')
RESULT_MAGIC = constant(HEADER, 'A733_OS_RESULT_MAGIC')


def refusal(term, sub=None):
    """A733_REFUSAL(term, sub) of include/a733_admission_refusal.h: 0x100 | term << 4 | sub."""
    assert re.search(r'#define A733_REFUSAL\(term, sub\) \(0x100u \| \(unsigned\)\(term\) << 4 \| \(unsigned\)\(sub\)\)', REFUSAL)
    value = {name: int(v) for name, v in re.findall(r'\b(A733_[A-Z_]+) = (\d+)', REFUSAL)}
    return 0x100 | value[term] << 4 | (value[sub] if sub else 0)


class Admission:
    """One fresh machine on the image at EL3."""

    def __init__(self, image):
        self.image = image
        self.m = record.Machine(image)
        self.identity = bytes(self.m.uc.mem_read(image.address('a733_smp_build_id'), 32))
        self.reserved = record.reserved(image)

    def contract(self, source, **change):
        """The contract a writer publishes for source ('card' or 'bench'), with fields changed by name."""
        c = self.image.layouts['a733_smp_contract']
        card = source == 'card'
        raw = bytearray(self.image.sizes['a733_smp_contract'])
        values = {'magic': CONTRACT_MAGIC, 'version': 3, 'bytes': len(raw), 'epoch': 11, 'generation': 22,
                  'inverse_generation': ~22 & NO_DEADLINE, 'lease': 33, 'armed_at': ARMED,
                  'startup_deadline': ARMED + HZ, 'diagnostic_deadline': NO_DEADLINE,
                  'expires_at': ARMED + (16 if card else 4) * HZ, 'watchdog_mode': 0xb1 if card else 0x41,
                  'watchdog_configuration': 1, 'watchdog_output': 2,
                  'boot_source': 1 if card else 2, 'volume_base': 0 if card else VOLUME[0],
                  'volume_bytes': 0 if card else VOLUME[1], 'bench_sd_write': (0, 0, 0, 0, 0)}
        values.update(change)
        tail = ('boot_source', 'volume_base', 'volume_bytes')
        for name, value in values.items():
            if name not in tail and name not in ('build_id', 'bench_sd_write'):
                struct.pack_into('<Q', raw, c[name], value)
        struct.pack_into('<3Q4IQ', raw, self.reserved, *(values[n] for n in tail), *values['bench_sd_write'])
        raw[c['build_id']:c['build_id'] + 32] = change.get('build_id', self.identity)
        return bytes(raw)

    def admit(self, contract, now=NOW):
        """0 when a733_smp_contract_valid admits the contract; otherwise the detail the EL3 stop records for the refused
        admission (a733_smp_refusal_detail(1, 1))."""
        self.m.uc.mem_write(STAGED, contract)
        self.m.uc.mem_write(CONTRACT, contract)
        if self.m.call('a733_smp_contract_valid', CONTRACT, now) == 1:
            return 0
        return self.m.call('a733_smp_refusal_detail', 1, 1)

    def detail(self, status, detail):
        self.m.call('a733_smp_refusal_detail', status, detail)
        return self.m.uc.reg_read(record.GPR[0])

    def boot(self):
        low, _ = self.image.record
        layout = self.image.layouts['os_boot']
        raw = bytes(self.m.uc.mem_read(low, self.image.sizes['os_boot']))
        return {k: struct.unpack_from('<4IQ', raw, v) if k == 'bench_sd_write' else struct.unpack_from('<Q', raw, v)[0]
                for k, v in layout.items()}


def one_image(path):
    image = record.Image(path)
    cases = {}
    a = Admission(image)
    profile = struct.unpack('<2Q', bytes(a.m.uc.mem_read(image.address('os_contract_profile'), 16)))
    assert profile == (CONTRACT_MAGIC, 3), [hex(p) for p in profile]
    cases['profile-names-the-version-3-contract'] = True

    for source in ('card', 'bench'):
        a = Admission(image)
        contract = a.contract(source)
        assert a.admit(contract) == 0, source
        assert a.m.call('os_boot_prepare', CONTRACT) == 1, source
        boot = a.boot()
        expected = {'boot_source': 1 if source == 'card' else 2, 'epoch': 11, 'generation': 22, 'armed_at': ARMED,
                    'watchdog_mode': 0xb1 if source == 'card' else 0x41,
                    'volume_base': 0 if source == 'card' else VOLUME[0],
                    'volume_bytes': 0 if source == 'card' else VOLUME[1], 'ready': 1,
                    'bench_sd_write': (0, 0, 0, 0, 0), 'slot': 0, 'card_sectors': 0, 'trial': 0}
        assert boot == expected, (source, boot)
        assert a.m.call('os_boot_prepare', CONTRACT) == 0, (source, 'a second prepare')
        cases[f'{source}-admitted-and-recorded'] = True
        a.m.call('a733_smp_result_magic')
        assert a.m.uc.reg_read(record.GPR[0]) == RESULT_MAGIC, source
        writable = [a.m.call('a733_smp_power_address', core, 0x07052000 + core * 0x1000, 1) for core in range(8)]
        assert writable == [0] + [1] * 7, (source, writable)
        cases[f'{source}-result-magic-and-power-policy'] = True
        # After an admission the stop names a staged contract that changed (the source) or one that did not (a result).
        assert a.detail(1, 1) == refusal('A733_REFUSAL_STALE_RESULT', 'A733_STALE_RESULT'), source
        a.m.uc.mem_write(STAGED, a.contract(source, generation=23, inverse_generation=~23 & NO_DEADLINE))
        assert a.detail(1, 1) == refusal('A733_REFUSAL_STALE_RESULT', 'A733_STALE_SOURCE'), source
        assert a.detail(3, 0x30c) == 0x30c, source
        cases[f'{source}-stop-details-after-admission'] = True

    magic = lambda sub: refusal('A733_REFUSAL_MAGIC_VERSION', sub)
    timing = lambda sub: refusal('A733_REFUSAL_TIMING', sub)
    field = refusal('A733_REFUSAL_CONTRACT_FIELD')
    identity = refusal('A733_REFUSAL_CONTRACT_FIELD', 'A733_FIELD_IDENTITY')
    # Only a trial binds the boot-once policy to a particular pending
    # header. A report left by an earlier attempt must not admit it.
    once = 0xb0070c02
    attempt = 0x0123456789abcdef
    for reported in (attempt, attempt - 1):
        a = Admission(image)
        trial = struct.pack('<QQ4I64s', reported, 16384, 1, 2, 3, 4, bytes(range(64)))
        report = bytearray(512)
        struct.pack_into('<8Q', report, 0, 0x4153373353544732, 1, 512, 6, 0, 1, 22, 200000)
        struct.pack_into('<Q', report, 14 * 8, ARMED)
        struct.pack_into('<Q', report, 46 * 8, 0x0c028541)
        report[400:400 + len(trial)] = trial
        a.m.uc.mem_write(0x47008200, bytes(report))
        contract = a.contract('card', epoch=ARMED, fel_flag=once,
                              bench_sd_write=(attempt & 0xffffffff, attempt >> 32, 1, 0, NO_DEADLINE ^ attempt))
        assert a.admit(contract) == 0
        assert a.m.call('os_boot_prepare', CONTRACT) == (reported == attempt)
        if reported == attempt:
            a.m.uc.mem_write(0x47008200, bytes(512))
            assert a.boot()['slot'] == 1 and a.boot()['card_sectors'] == 200000
            start = image.record[0] + image.layouts['os_boot']['trial']
            assert a.m.uc.mem_read(start, len(trial)) == trial
    cases['trial-binds-the-current-attempt'] = True
    app_start = image.address('__app_image_start')
    refused = [
        ('magic', 'bench', {'magic': CONTRACT_MAGIC ^ 1}, NOW, magic('A733_MAGIC_MAGIC')),
        ('version-2', 'bench', {'version': 2}, NOW, magic('A733_MAGIC_VERSION')),
        ('size', 'bench', {'bytes': 216}, NOW, magic('A733_MAGIC_SIZE')),
        ('build-id', 'bench', {'build_id': bytes(32)}, NOW, refusal('A733_REFUSAL_BUILD_ID')),
        ('epoch-zero', 'bench', {'epoch': 0}, NOW, identity),
        ('generation-zero', 'bench', {'generation': 0, 'inverse_generation': NO_DEADLINE}, NOW, identity),
        ('inverse-generation', 'bench', {'inverse_generation': 22}, NOW, identity),
        ('boot-source', 'bench', {'boot_source': 3}, NOW, field),
        ('armed-after-now', 'bench', {}, ARMED - 1, timing('A733_TIMING_ARMED')),
        ('startup-other-than-one-second', 'bench', {'startup_deadline': ARMED + 2 * HZ}, NOW, timing('A733_TIMING_STARTUP')),
        ('startup-passed', 'bench', {}, ARMED + HZ, timing('A733_TIMING_STARTUP')),
        ('bench-expiry-16s', 'bench', {'expires_at': ARMED + 16 * HZ}, NOW, timing('A733_TIMING_EXPIRY')),
        ('card-expiry-4s', 'card', {'expires_at': ARMED + 4 * HZ}, NOW, timing('A733_TIMING_EXPIRY')),
        ('bench-card-mode', 'bench', {'watchdog_mode': 0xb1, 'expires_at': ARMED + 16 * HZ}, NOW,
         timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('card-bench-mode', 'card', {'watchdog_mode': 0x41, 'expires_at': ARMED + 4 * HZ}, NOW,
         timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('configuration', 'bench', {'watchdog_configuration': 0}, NOW, timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('output', 'bench', {'watchdog_output': 1}, NOW, timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('fel-flag', 'card', {'fel_flag': 0x5aa5a55a}, NOW, timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('trial-missing-attempt', 'card', {'epoch': ARMED, 'fel_flag': once}, NOW, identity),
        ('trial-on-bench', 'bench', {'fel_flag': once}, NOW, timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('redirect', 'bench', {'redirect_flag': 1}, NOW, timing('A733_TIMING_WATCHDOG_FIELDS')),
        ('volume-below-floor', 'bench', {'volume_base': 0x46000000}, NOW, field),
        ('volume-unaligned', 'bench', {'volume_base': VOLUME[0] + 0x1000}, NOW, field),
        ('volume-empty', 'bench', {'volume_bytes': 0}, NOW, field),
        ('volume-partial-sector', 'bench', {'volume_bytes': VOLUME[1] + 256}, NOW, field),
        ('volume-beyond-4-gib', 'bench', {'volume_base': 0xffe00000, 'volume_bytes': 4 << 20}, NOW, field),
        ('card-with-volume', 'card', {'volume_base': VOLUME[0], 'volume_bytes': VOLUME[1]}, NOW, field),
        ('card-with-bench-write-proof', 'card', {'bench_sd_write': (0, 0, 0, 1, 9)}, NOW, field),
    ]
    # A volume over the application image area is refused when the image has one; an empty area overlaps nothing.
    over = {'volume_base': app_start - (2 << 20), 'volume_bytes': 4 << 20}
    if image.address('__app_image_end') > app_start:
        refused.append(('volume-over-application-image', 'bench', over, NOW, field))
    else:
        a = Admission(image)
        assert a.admit(a.contract('bench', **over), NOW) == 0, 'a volume across an empty application area'
        cases['admits-volume-across-empty-application-area'] = True
    # The finish-time word is not a term: the writers put A733_SMP_NO_DEADLINE there, and any other value is admitted.
    for value in (0, ARMED + 60 * HZ):
        a = Admission(image)
        assert a.admit(a.contract('bench', diagnostic_deadline=value), NOW) == 0, ('diagnostic deadline read', value)
    cases['ignores-diagnostic-deadline'] = True
    cid = (0x12345678, 0x90abcdef, 0x11223344, 0x55667788)
    # Include a capacity above UINT32_MAX to exercise all eight bytes of the transfer.
    sectors = 0x100000200
    for name, proof, expected in (
            ('valid', (*cid, sectors), (*cid, sectors)),
            ('missing-cid', (0, 0, 0, 0, sectors), (0, 0, 0, 0, 0)),
            ('missing-capacity', (*cid, 0), (0, 0, 0, 0, 0)),
            ('invalid-cid', (0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, sectors), (0, 0, 0, 0, 0))):
        a = Admission(image)
        assert a.admit(a.contract('bench', bench_sd_write=proof), NOW) == 0, name
        assert a.m.call('os_boot_prepare', CONTRACT) == 1, name
        a.m.uc.mem_write(CONTRACT, a.contract('bench'))
        assert a.boot()['bench_sd_write'] == expected, name
        cases[f'bench-write-proof-{name}'] = True
    for name, source, change, now, expected in refused:
        a = Admission(image)
        assert a.admit(a.contract(source, **change), now) == expected, (name, hex(a.admit(a.contract(source, **change), now)))
        assert a.m.call('os_boot_prepare', CONTRACT) == 0 and a.boot()['ready'] == 0, name
        cases[f'refuses-{name}'] = True
    return cases


def sd_recovery(path):
    """Execute the native SD binding with modeled allocator, RTOS and controller boundaries."""
    image = record.Image(path, extra_layouts={'board_provider', 'a733_native_usb', 'device_memory_extent',
                                              'sunxi_mmc_card', 'sunxi_mmc_result', 'os_sd_hw'})
    cid = (0x12345678, 0x90abcdef, 0x11223344, 0x55667788)
    sectors, first = 2_097_152, 139264
    arena = record.SCRATCH
    mbr, fence, payload, bounce = (arena + n for n in (0x1000, 0x2000, 0x3000, 0x100000))
    cases = {}

    for name, live_cid, live_sectors in (
            ('same-card', cid, sectors), ('changed-cid', (*cid[:3], cid[-1] ^ 1), sectors),
            ('changed-capacity', cid, sectors + 1024), ('unavailable-requery', None, sectors)):
        admission = Admission(image)
        assert admission.admit(admission.contract('bench', bench_sd_write=(*cid, sectors))) == 0
        m = admission.m
        assert m.call('os_boot_prepare', CONTRACT) == 1
        m.at_el1()
        m.model['tpidrro_el0'] = arena
        # The native SD mask path reads INTID 193's distributor words. The modeled interrupt is inactive.
        m.uc.mem_map(0x03400000, 0x1000)
        layout = image.layouts
        now, restarts, reads, rearms = 1_000, 0, 0, 0
        writes = []

        def addr(name):
            return image.address(name, unit='large_sd.c')

        def put(address, structure, field, fmt, *values):
            m.uc.mem_write(address + layout[structure][field], struct.pack(fmt, *values))

        def mmc(result):
            return image.enums['A733_MMC_' + result]

        def hook(symbol, callback):
            def handler(uc, address, size, _):
                args = [uc.reg_read(reg) for reg in record.GPR[:7]]
                uc.reg_write(record.GPR[0], callback(*args))
                uc.reg_write(record.UC_ARM64_REG_PC, uc.reg_read(record.GPR[-1]))
            harness.hook_addresses(m.uc, [image.address(symbol)], handler)

        def identify(address, identity, capacity):
            put(address, 'sunxi_mmc_card', 'cid', '<4I', *identity)
            put(address, 'sunxi_mmc_card', 'sectors', '<Q', capacity)
            put(address, 'sunxi_mmc_card', 'sector_addressed', '<B', 1)
            put(address, 'sunxi_mmc_card', 'card_hz', '<I', 200_000_000)
            put(address, 'sunxi_mmc_card', 'bus_width', '<I', 4)

        def clock(counter, out, *_):
            nonlocal now
            m.uc.mem_write(out, struct.pack('<Q', now))
            now += 1
            return 1

        def allocate(pool, owner, size, lease, extent, *_):
            put(extent, 'device_memory_extent', 'cpu', '<Q', arena)
            return 1

        def query(platform, card, deadline, *_):
            nonlocal now
            if live_cid is None:
                now = deadline
                return mmc('BUSY')
            identify(card, live_cid, live_sectors)
            return mmc('READY')

        def restart(*_):
            nonlocal restarts
            restarts += 1
            return mmc('PENDING')

        def rearm(*_):
            nonlocal rearms
            rearms += 1
            return 1

        def submit(platform, authority, token, sector, count, data, deadline):
            writes.append((m.read(authority), token, sector, count, data))
            return mmc('PENDING')

        def read(*_):
            nonlocal reads
            reads += 1
            return mmc('INVALID')

        def take(platform, out, *_):
            put(out, 'sunxi_mmc_result', 'confirmed_blocks', '<I', 1)
            return mmc('READY')

        # Let the real open size and save its staging buffers before substituting identification.
        for symbol, value in {'os_log_milestone': 0, 'os_device_pool_init': 1, 'os_owner_memory_below': bounce,
                              'xTaskGetCurrentTaskHandle': arena, 'sunstone_deadline_register': 1, 'os_sd_closing': 0,
                              'os_stop_deadline_us': 0, 'board_live': 1, 'sunxi_mmc_set_irq': 1,
                              'a733_mmc_platform_irq': 1, 'gicv3_spi_masked': 1, 'sunstone_deadline_wait_until': 0,
                              'a733_mmc_platform_native_bind_bounds': 1}.items():
            m.stub(symbol, value)
        pmic = image.address('providers') + layout['board_provider']['shared']
        put(pmic, 'a733_native_usb', 'pmic_ready', '<I', 1)
        hook('device_memory_acquire', allocate)
        hook('a733_counter_clock_now', clock)
        m.call('os_sd_open_owner_device', until=image.address('gicv3_spi_mask'))
        m.stub('gicv3_spi_mask', 1)
        m.stub('os_sd_open_owner_device', arena)
        identify(addr('card'), cid, sectors)
        hook('gicv3_spi_rearm', rearm)
        hw = m.call('os_sd_open_owner')
        assert hw

        def invoke(name, *args):
            return m.call(name, *args, start=m.read(hw + layout['os_sd_hw'][name]))

        table = bytearray(512)
        table[450] = 0x0c
        struct.pack_into('<II', table, 454, first, sectors - first)
        table[510:512] = b'\x55\xaa'
        m.uc.mem_write(mbr, bytes(table))
        size = m.call('a733_storage_fence_build', mbr, sectors, addr('card') + layout['sunxi_mmc_card']['cid'], 0, fence)
        assert size and invoke('write_admitted') and invoke('fence', fence, size)
        bounds = addr('bounds')
        assert m.call('a733_storage_bounds_allows', bounds, first, 1)
        hook('a733_mmc_platform_write_dma', submit)
        hook('a733_mmc_platform_recover', restart)
        hook('a733_mmc_platform_poll',
             lambda *_: mmc('COMPLETE' if len(writes) == 2 else 'READY' if restarts else 'ERROR'))
        hook('a733_mmc_platform_card', query)
        hook('a733_mmc_platform_read', read)
        hook('a733_mmc_platform_take', take)
        matched = name == 'same-card'
        assert invoke('write_piece', first, 1, payload) == matched, name
        assert restarts == 1 and rearms == len(writes) == 1 + matched, name
        assert writes[0][0] == bounds and all(w == writes[0] for w in writes), name
        assert invoke('write_admitted') == m.call('a733_storage_bounds_allows', bounds, first, 1) == matched, name
        if not matched:
            assert not invoke('fence_renew', fence, size), name
            assert not m.call('sd_read', 0, first, 1, payload, start=addr('sd_read')) and not reads, name
            assert restarts == 1, name
        cases[name] = {'write_submissions': len(writes), 'followup_reads': reads, 'recoveries': restarts}
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, action='append', default=[])
    parser.add_argument('--sd-recovery-image', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    a = parser.parse_args()
    if not a.image and not a.sd_recovery_image:
        parser.error('give --image or --sd-recovery-image')
    a.output.mkdir(parents=True, exist_ok=True)
    report, total = {}, 0
    for path in a.image:
        cases = one_image(path.resolve())
        report[str(path)] = {'cases': cases}
        total += len(cases)
        print(f'{path}: {len(cases)} cases')
    if a.image:
        print(f'PASS os contract admission: {total} cases over {len(a.image)} images; card and bench contracts admitted and '
              'recorded, every named term refused with its detail and no boot record, the stale-contract details after an '
              'admission, the result magic and the power policy')
    if a.sd_recovery_image:
        report.setdefault(str(a.sd_recovery_image), {})['sd_recovery'] = sd_recovery(a.sd_recovery_image.resolve())
        print('PASS SD recovery: the same card retries, and a changed or unavailable identity retires the session')
    (a.output / 'results.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
