#!/usr/bin/env python3
"""Validate the fixed tables and the application symbol boundary of a native OS image."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import re
import subprocess
import sys

if not __debug__:
    raise RuntimeError('checks require assertions')


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def rodata_block(elf):
    """The OS image's read-only, execute-never 2 MiB block, from the link script's __os_rodata_block (apps/os/link.patch)."""
    found = [s for s in elf.symbols if s['name'] == '__os_rodata_block']
    assert len(found) == 1 and found[0]['value'] % (1 << 21) == 0, 'missing or misaligned __os_rodata_block'
    return found[0]['value'], found[0]['value'] + (1 << 21)


HOOKS = ('board_application_task_privileged', 'board_application_pins', 'board_application_start',
         'a733_smp_diagnostic_start', 'a733_smp_contract_valid', 'vApplicationIRQHandler')
ROUTE_BYTES, APPLICATION_BYTES = 16, 24


class Elf:
    def __init__(self, data):
        assert data[:4] == b'\x7fELF' and data[4] == 2 and data[5] == 1, 'AArch64 little-endian ELF64 required'
        self.data = data
        shoff, = struct.unpack_from('<Q', data, 0x28)
        shentsize, shnum, shstrndx = struct.unpack_from('<3H', data, 0x3a)
        self.sections = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
        names = self.sections[shstrndx]
        self.names = [self.string(names[4], s[0]) for s in self.sections]
        self.symbols = []
        for index, s in enumerate(self.sections):
            if s[1] != 2:  # SHT_SYMTAB
                continue
            strings = self.sections[s[6]]
            for offset in range(s[4], s[4] + s[5], 24):
                name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', data, offset)
                self.symbols.append({'name': self.string(strings[4], name), 'bind': info >> 4,
                                     'type': info & 15, 'shndx': shndx, 'value': value, 'size': size})

    def string(self, base, offset):
        end = self.data.index(b'\0', base + offset)
        return self.data[base + offset:end].decode()

    def read(self, address, size):
        for (name, kind, flags, addr, offset, length, *_rest) in self.sections:
            if kind == 1 and addr <= address and address + size <= addr + length:  # SHT_PROGBITS
                return self.data[offset + address - addr:offset + address - addr + size]
        raise AssertionError('address %#x is not in initialized image data' % address)

    def cstring(self, address):
        for (name, kind, flags, addr, offset, length, *_rest) in self.sections:
            if kind == 1 and addr <= address < addr + length:
                start = offset + address - addr
                return self.data[start:self.data.index(b'\0', start)].decode()
        raise AssertionError('string %#x is not in image data' % address)



def check(image, application=None):
    image = Path(image)
    elf = Elf(image.read_bytes())
    # Returning launchers save mutable image RAM. C++ metadata and linker
    # orphans must not introduce writable sections into the read-only blocks.
    # The one exception is the boot record (apps/os/admission.c): a NOLOAD section last in the RODATA block, written only by
    # EL3 with translation off, which EL1 and EL0 map read-only and execute-never.
    RODATA = rodata_block(elf)
    record = [s for name, s in zip(elf.names, elf.sections) if name == '.os_boot']
    assert len(record) == 1 and record[0][1] == 8 and record[0][2] & 3 == 3 and \
        RODATA[0] <= record[0][3] < record[0][3] + record[0][5] <= RODATA[1], 'the boot record must be NOLOAD inside RODATA'
    writable = [s for name, s in zip(elf.names, elf.sections) if s[2] & 3 == 3 and s[5] and s[3] < 0x42000000 and name != '.os_boot']
    assert all(RODATA[1] <= s[3] < s[3] + s[5] <= 0x42000000 for s in writable), \
        'allocated writable section outside image RAM'
    defined = [s for s in elf.symbols if s['name'] and s['shndx'] not in (0, 0xfff1)]

    def one(name):
        symbols = [s for s in defined if s['name'] == name and s['bind'] == 1]
        assert len(symbols) == 1, 'missing or ambiguous symbol: ' + name
        return symbols[0]

    def read(name):
        symbol = one(name)
        return elf.read(symbol['value'], symbol['size'])

    for name in HOOKS:
        assert one(name)['type'] == 2, name
    functions = {s['value'] for s in defined if s['type'] == 2}
    routes = []
    raw = read('a733_irq_routes')
    count = struct.unpack('<I', read('a733_irq_route_count'))[0]
    assert len(raw) == count * ROUTE_BYTES and count <= 64, 'interrupt route geometry'
    for offset in range(0, len(raw), ROUTE_BYTES):
        intid, core, priority, handler = struct.unpack_from('<HBB4xQ', raw, offset)
        assert 32 <= intid < 1020 and core < 8 and priority >= 0xd8 and handler in functions, 'invalid interrupt route'
        routes.append({'intid': intid, 'core': core, 'priority': priority})
    assert len({r['intid'] for r in routes}) == len(routes), 'duplicate interrupt routes'
    starts = []
    raw = read('os_applications')
    assert len(raw) % APPLICATION_BYTES == 0, 'start table geometry'
    for offset in range(0, len(raw), APPLICATION_BYTES):
        name, *hooks = struct.unpack_from("<3Q", raw, offset)
        assert all(hook in functions for hook in hooks), 'unlinked start hook'
        starts.append({'name': elf.cstring(name)})
    names = [s['name'] for s in starts]
    assert len(set(names)) == len(names), 'duplicate start entries'
    if application is None:
        # The registered name, from the image's binding (struct ss_application, apps/os/image-tables.c): its name pointer
        # is null in an image without an application.
        pointer = struct.unpack_from('<Q', read('ss_application'))[0]
        application = elf.cstring(pointer) if pointer else 'none'
    names_defined = {symbol['name'] for symbol in defined}
    # An OS run has no length of its own, so the image's watchdog marker carries none: version 4, four words
    # (apps/os/cpu-return.c).
    if application != 'none' and 'os_cpu_return_watchdog' in names_defined:
        raw = read('os_cpu_return_watchdog')
        assert len(raw) == 32 and struct.unpack_from('<4Q', raw)[1] == 4, \
            'the watchdog marker is not version 4 with no lifetime: %r' % (raw.hex(),)
    features = {'audio': 'os_audio_stream_open', 'radio': 'os_radio_start',
                'npu': 'os_npu_start', 'gpu_queue': 'os_gpu_queue_start',
                'cpu_clock': 'os_cpu_clock_step', 'perf_modes': 'os_perf_boot_mode'}
    result = {'interrupts': routes, 'applications': starts, 'application': application,
              **{name: symbol in names_defined for name, symbol in features.items()},
              'build_id': read('a733_smp_build_id').hex(),
              'image_sha256': hashlib.sha256(image.read_bytes()).hexdigest()}
    service_data = read('os_task_rows')
    assert len(service_data) % 16 == 0 and len(service_data) >= 7 * 16, 'supervision table geometry'
    services = []
    for offset in range(0, len(service_data), 16):
        name, window = struct.unpack_from('<QQ', service_data, offset)
        # Row 5 is the application's: its window is os_application_window_us, which the init hook may set
        # (ss_progress_window), so the table holds 0 there.
        assert window or offset == 5 * 16, 'zero supervision progress window'
        services.append({'name': elf.cstring(name), 'window_us': window})
    result['services'] = services
    if application == 'none':
        assert not any(n['name'] == 'none' for n in starts), 'empty image starts an application'
    else:
        assert services[5]['name'] == application, 'application supervision row differs from registration'
        assert names.count(application) == 1, 'application start entry absent'
    return result


MEMORY_STRICT = ('memcpy', 'memmove', 'memset')
MEMORY_UNALIGNED = ('ss_memcpy_unaligned', 'ss_memmove_unaligned', 'ss_memset_unaligned')


def memory_routines(objects, nm, image):
    """Which objects call which version of the memory routines (cmake/codegen-align.cmake): the strict ones of runtime/memory.c
    and memmove.c, safe with the MMU off and on Device memory, or the unaligned ones of runtime/memory_unaligned.c, for code that
    runs under Normal write-back memory with SCTLR_EL1.A clear. An object that calls both is listed under both."""
    strict, unaligned = [], []
    for path in objects:
        output = subprocess.run([nm, '--format=posix', '--extern-only', '--undefined-only', str(path)], check=True,
                                capture_output=True, text=True).stdout
        undefined = {line.split()[0] for line in output.splitlines() if len(line.split()) >= 2 and not line.endswith(':')}
        name = str(path).split('.dir/', 1)[-1]
        if undefined & set(MEMORY_STRICT):
            strict.append(name)
        if undefined & set(MEMORY_UNALIGNED):
            unaligned.append(name)
    linked = subprocess.run([nm, '--defined-only', str(image)], capture_output=True, text=True).stdout
    for routine in MEMORY_STRICT + MEMORY_UNALIGNED:
        assert (' T ' + routine) in linked or (' t ' + routine) in linked or routine in MEMORY_STRICT, \
            'the image does not link ' + routine
    return {'strict_callers': sorted(strict), 'unaligned_callers': sorted(unaligned),
            'both': sorted(set(strict) & set(unaligned))}


def application_symbols(elf, objects, libraries, runtime_libraries, nm):
    """Applications may use their closure, public calls, FreeRTOS and C/C++."""
    linked = {symbol['name'] for symbol in elf.symbols if symbol['shndx'] != 0}
    exported = {symbol['name'] for symbol in elf.symbols if symbol['shndx'] != 0 and symbol['bind']}

    def symbols(paths, defined):
        if not paths:
            return set()
        command = [nm, '--format=posix', '--extern-only',
                   '--defined-only' if defined else '--undefined-only', *map(str, paths)]
        output = subprocess.run(command, check=True, capture_output=True, text=True).stdout
        names = set()
        for line in output.splitlines():
            if line.endswith(':') or not line.strip():
                continue
            name, kind, *_ = line.split()
            # An absent weak symbol resolves to zero. A weak reference to a linked symbol still crosses the boundary.
            if defined or kind not in ('v', 'w') or name in exported:
                names.add(name)
        return names
    assert objects, 'application object inventory is empty'
    own = symbols(objects + libraries, True)
    external = symbols(objects + libraries, False) - own
    allowed = symbols(runtime_libraries, True)
    kit = Path(__file__).resolve().parents[1] / 'include'
    header = ''.join((kit / name).read_text() for name in
                     ('sunstone_app.h', 'gpu_queue.h', 'gpu_render.h', 'sunstone_latency.h', 'sunstone_dma.h', 'sunstone_storage.h',
                      'sunstone_npu_queue.h', 'sunstone_i2c.h', 'sunstone_tcp.h', 'sunstone_udp.h', 'sunstone_mdns.h', 'sunstone_rtc.h', 'sunstone_serial.h', 'sunstone_gpio.h', 'sunstone_pwm.h',
                      'sunstone_ble.h', 'sunstone_bonds.h', 'sunstone_hogp.h', 'sunstone_obs.h',
                      'sunstone_can.h', 'sunstone_slcan.h', 'sunstone_mcp2515.h', 'sunstone_usb_mic.h',
                      'sunstone_log.h', 'sunstone_time.h', 'sunstone_rt.h', 'sunstone_wait.h', 'sunstone_audio_stream.h'))
    # As services arrive, read their public headers when present in the checkout.
    header += ''.join((kit / name).read_text() for name in ('sunstone_g2d.h', 'sunstone_video_decode.h', 'sunstone_video_encode.h',
                                                         'sunstone_ssh.h', 'sunstone_gpu_vulkan.h', 'sunstone_classic.h')
                      if (kit / name).exists())
    # The device services' headers (apps/os/device-owner.h names the pattern), one per device.
    header += ''.join((kit / name).read_text() for name in ('sunstone_adc.h', 'sunstone_spi.h', 'sunstone_ce.h',
                                                         'sunstone_deinterlace.h', 'sunstone_pcie.h',
                                                         'sunstone_nvme.h', 'sunstone_csi_camera.h',
                                                         'sunstone_display_service.h'))
    # Comments go first: one that names a call with a parenthesis after it would otherwise run on to the next declaration's
    # semicolon and hide that declaration (the comment before ss_usb_serial_write_to in sunstone_app.h).
    header = re.sub(r'/\*.*?\*/|//[^\n]*', '', header, flags=re.S)
    public_calls = set(re.findall(r'\b((?:ss_|gpu_queue_|gpu_render_)[a-z0-9_]+)\s*\([^;{}]*\)\s*;', header))
    # The USB file reader uses the image's read-only FAT32 code with a caller-owned device.
    public_calls |= {'fat32_mount', 'fat32_lookup', 'fat32_open', 'fat32_cursor_init', 'fat32_cursor_next'}
    # Two libraries that every image links and that act only on the caller's memory: the FAT32 writer (include/fat32_rw.h,
    # drivers/storage/fat32_rw.c; its device is the caller's, such as the card from ss_card_open) and software SHA-256
    # (include/a733_storage_digest.h). An application that formats or installs files on the card calls them; a second copy
    # in the application would collide with the image's at link.
    for library in ('fat32_rw.h', 'a733_storage_digest.h'):
        text = re.sub(r'/\*.*?\*/|//[^\n]*', '', (kit / library).read_text(), flags=re.S)
        public_calls |= set(re.findall(r'\b((?:fwr|storage_digest)_[a-z0-9_]+)\s*\([^;{}]*\)\s*;', text))
    # Only the cube cooling image records policy around Vulkan admission.
    if '__wrap_os_gpu_vulkan_admit' in linked:
        public_calls.add('cube_measure_admission')
    # Only the empty-port diagnostic links this private USB owner helper.
    if 'usb_empty_fail_main' in own and 'os_usb_failure_ready' in linked:
        public_calls |= {'usb_empty_start', 'usb_empty_inventory', 'usb_empty_port'}
    # A measurement call, not part of the application kit: an image built with SUNSTONE_TLBI_ISSUER links the issuer's
    # sample copy (include/sunstone_tlbi.h), which the scheduler measurement application reads.
    public_calls.add('sunstone_tlbi_sample')
    # The memory benchmark records the time spent in the allocator's two preparation passes.
    public_calls.add('sunstone_memory_acquire_measured')
    # The run the radio's LAN ask names, which compose-measure records to compare with the run its LAN peer paired with.
    public_calls.add('sunstone_lan_run')
    # Both accelerator lifecycle diagnostics read the OS owner's clocks between jobs.
    if '__wrap_os_perf_usb' in linked:
        public_calls.add('accel_perf_sample')
    # POSIX's clocks, which the OS implements over its wall clock (include/sunstone_time.h, runtime/wallclock.c).
    public_calls |= {'clock_gettime', 'clock_getres'}
    # Likewise an image built with SUNSTONE_VIDEO_DECODE_MEASURE links the video decoder's stage-1 record copy
    # (apps/vdec-check/record.h), which the vdec-check application reads.
    public_calls.add('vdec_check_record')
    # And the video encoder's (apps/venc-check/record.h), which the venc-check application reads.
    public_calls.add('venc_check_record')
    # Object inventories include references in discarded sections. A public
    # call remains valid when no live caller keeps its implementation linked.
    allowed |= public_calls
    # The unaligned memory routines are what an application's memcpy, memmove and memset call (runtime/memory_unaligned.c,
    # include/sunstone_relaxed_memory.h): the same contract as the C library's routines, and stateless.
    allowed |= {'ss_memcpy_unaligned', 'ss_memmove_unaligned', 'ss_memset_unaligned'}
    allowed |= {name for name in linked if re.match(r'^(?:[xv]|ux|ul|uc|pv|pc)[A-Z]', name)
                or name == 'eTaskGetState'}
    # FreeRTOS configASSERT is a board-supplied kernel callback.
    allowed.update(('vApplicationAssert', 'platform_panic', 'ullPortYieldRequired', 'xPortCoreStates'))
    forbidden = sorted(external - allowed)
    assert not forbidden, 'application references private OS symbols: ' + ', '.join(forbidden)
    # Application registration and program bytes enter immutable image
    # sections with exact bounds. Neither section may contain OS-owned data.
    admitted = {}
    for name, alignment in (('sunstone_gpu_program', 4),):
        chunks = []
        for path in objects:
            obj = Elf(Path(path).read_bytes())
            chunks += [obj.data[s[4]:s[4] + s[5]] for n, s in zip(obj.names, obj.sections) if n == name]
        sections = [s for n, s in zip(elf.names, elf.sections) if n == name]
        assert len(sections) <= 1, 'multiple application sections: ' + name
        raw = b'' if not sections else elf.data[sections[0][4]:sections[0][4] + sections[0][5]]
        assert raw == b''.join(chunks), 'section contains data outside application objects: ' + name
        bounds = []
        for marker in ('__start_' + name, '__stop_' + name):
            values = [s['value'] for s in elf.symbols if s['name'] == marker and s['shndx']]
            assert len(values) == 1, 'missing application section bound: ' + marker
            bounds.append(values[0])
        assert bounds[0] % alignment == 0 and bounds[1] - bounds[0] == len(raw), 'section bounds differ: ' + name
        if raw:
            section = sections[0]
            assert section[2] & 2 and not section[2] & 1, 'application section must be immutable: ' + name
            assert section[3] == bounds[0], 'section start differs: ' + name
        admitted[name] = raw
    return {'objects': len(objects), 'libraries': len(libraries), 'external_symbols': len(external),
            'gpu_program_bytes': len(admitted['sunstone_gpu_program'])}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--application', required=True)
    parser.add_argument('--build-id', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--application-objects', type=Path, nargs='*', default=[])
    parser.add_argument('--application-library', type=Path, action='append', default=[])
    parser.add_argument('--runtime-library', type=Path, action='append', default=[])
    parser.add_argument('--nm', default='nm')
    parser.add_argument('--memory-objects', type=Path, nargs='*', action='append', default=[],
                        help='objects of the OS core, its device objects and the application, for the report of which memory routines each links')
    args = parser.parse_args()
    try:
        result = check(args.image, args.application)
        assert result['build_id'] == args.build_id.read_text().strip(), 'linked build identity differs from generated identity'
        if args.application != 'none':
            result['symbol_boundary'] = application_symbols(Elf(args.image.read_bytes()),
                args.application_objects, args.application_library, args.runtime_library,
                args.nm)
        objects = [path for group in args.memory_objects for path in group]
        if objects:
            result['memory_routines'] = memory_routines(objects, args.nm, args.image)
    except (AssertionError, ValueError) as error:
        print('FAIL OS image link:', error, file=sys.stderr)
        return 1
    result.update(passed=True, application=args.application, target=args.image.stem,
                  build_id=args.build_id.read_text().strip(),
                  image_sha256=hashlib.sha256(args.image.read_bytes()).hexdigest())
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print('PASS OS image link:', args.application, len(result['interrupts']), 'interrupts,',
          len(result['applications']), 'start entries')
    return 0


if __name__ == '__main__':
    sys.exit(main())
