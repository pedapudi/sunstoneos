#!/usr/bin/env python3
"""Layout and result decoding of an OS bench run.

An OS image halts after its application calls ss_finish or ss_fail and serves USB0, where the host reads its
records (SS_HOST_MEMORY_OP) before it sends `reboot usb` (tools/board.py Live.bench). Its watchdog marker names the WDT0
mode that the host arms (include/sunstone_crumb.h), and its result record ss_result_record holds the application's result
or its failure (apps/os/host.py). geometry() reads the linked addresses of those records, and the application decodes its
own payload.
"""
import argparse
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import struct
import sys
from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import memory_layout
LAYOUT = memory_layout.record()
spec = importlib.util.spec_from_file_location('return_host_records', ROOT / 'apps/os/host.py')
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)
require = host.require
thermal_capture = host.module('return_host_thermal', ROOT / 'apps/os/cpu-return-thermal.py')
gpu_capture = host.module('return_host_gpu', ROOT / 'apps/os/gpu-return.py')
npu_capture = host.module('return_host_npu', ROOT / 'apps/os/npu-report.py')
# Image RAM (tools/memory_layout.py); every run backs it up and restores it.
IMAGE_RAM = memory_layout.extent(LAYOUT['image']['image_ram'])
# The cached writable RAM: data, bss, stacks and heap, below the monitor interval.
RAM = tuple(LAYOUT['image']['ram'])

def linked_symbols(image):
    """Defined global symbols of the image: name -> (address, bytes)."""
    elf = ELFFile(io.BytesIO(Path(image).read_bytes()))
    table = elf.get_section_by_name('.symtab')
    require(table is not None, 'CPU return image has no symbol table.')
    found = {}
    for s in table.iter_symbols():
        if s['st_shndx'] != 'SHN_UNDEF' and s['st_info']['bind'] == 'STB_GLOBAL':
            require(s.name not in found, 'Ambiguous global CPU return symbol.')
            found[s.name] = (int(s['st_value']), int(s['st_size']))
    return found


# The CPU clock owner's publication (apps/os/cpu.c): file-scope statics
# that a reader of ss_clock_info() sees, and their sizes.
CLOCK_SYMBOLS = {'record': 8, 'dsu_mhz': 4, 'pattern_bits': 4, 'parked_max_us': 8}


def clock_symbols(image):
    """The clock owner's publication: name -> (address, bytes), from the local symbols of the one source file that
    defines all of CLOCK_SYMBOLS. None when no file does."""
    elf = ELFFile(io.BytesIO(Path(image).read_bytes()))
    table = elf.get_section_by_name('.symtab')
    require(table is not None, 'CPU return image has no symbol table.')
    groups, current = {}, None
    for s in table.iter_symbols():
        if s['st_info']['type'] == 'STT_FILE':
            current = s.name
        elif (current and s.name in CLOCK_SYMBOLS and s['st_info']['bind'] == 'STB_LOCAL' and
              s['st_info']['type'] == 'STT_OBJECT' and s['st_shndx'] != 'SHN_UNDEF'):
            groups.setdefault(current, {})[s.name] = (int(s['st_value']), int(s['st_size']))
    found = [group for group in groups.values() if set(group) == set(CLOCK_SYMBOLS)]
    if not found:
        return None
    require(len(found) == 1, 'More than one source file defines the CPU clock publication.')
    require(all(found[0][name][1] == size for name, size in CLOCK_SYMBOLS.items()), 'CPU clock publication sizes differ.')
    return found[0]


def layout(image):
    """The cached writable range of image RAM, where the OS's records are."""
    symbols = linked_symbols(image)
    def at(name):
        require(name in symbols, 'OS image symbol missing: ' + name)
        return symbols[name][0]
    require(RAM[0] <= at('__bss_start') <= at('__bss_end') <= at('__heap_end') <= LAYOUT['image']['writable_ceiling'],
            'OS image cached writable range differs.')
    return {'cached_writable': [RAM[0], (at('__heap_end') + 63) & ~63]}


def geometry(image):
    """The return layout of an image whose application finishes with ss_finish.

    Besides layout(): the fixed result record, which names the published
    record or holds a failure (apps/os/host.py published_location), the
    regions to back up, the thermal window to copy when the application
    records one (os_thermal_record_begin and os_thermal_record_end) and, in an
    image that admits the host-armed watchdog, its marker."""
    image = Path(image)
    result = layout(image)
    output = host.result_geometry(image)
    require(RAM[0] <= output['address'] < output['address'] + output['bytes'] <= RAM[1],
            'Copied result geometry differs.')
    # The image's application image area (tools/memory_layout.py app_extents) is uploaded, so it is backed up as well.
    result.update(application_regions=host.backup_regions(image), output_address=output['address'],
                  output_bytes=output['bytes'], app_extents=memory_layout.app_extents(image))
    symbols = linked_symbols(image)
    if 'os_cpu_return_rail_uv' in symbols:
        address, size = symbols['os_cpu_return_rail_uv']
        low, high = result['cached_writable']
        require(size == 8 and address % 4 == 0 and low <= address < address + size <= high and
                symbols['__bss_start'][0] <= address < address + size <= symbols['__bss_end'][0],
                'CPU rail readback object differs from writable image BSS.')
        result['cpu_rails'] = {'address': address, 'bytes': size}
    clock = clock_symbols(image)
    if clock is not None:
        low, high = result['cached_writable']
        for name, (address, size) in clock.items():
            require(address % size == 0 and low <= address < address + size <= high and
                    symbols['__bss_start'][0] <= address < address + size <= symbols['__bss_end'][0],
                    'CPU clock publication %s differs from writable image BSS.' % name)
        result['cpu_clock'] = {name: {'address': address, 'bytes': size} for name, (address, size) in clock.items()}
    if 'os_radio_result_descriptor' in symbols:
        address, size = symbols['os_radio_result_descriptor']
        low, high = result['cached_writable']
        require(size == 24 and address % 8 == 0 and low <= address < address + size <= high and
                symbols['__bss_start'][0] <= address < address + size <= symbols['__bss_end'][0],
                'Radio result descriptor differs from writable image BSS.')
        result['radio_result'] = {'address': address, 'bytes': size}
    # What a run publishes about its NPU memory and timing. Every image links the NPU service, but only an application
    # that uses the NPU (its image links an NPU entry point, tools/sunstone_abi.py NPU_ENTRY_POINTS) opens it, so only
    # such an image's NPU records are read.
    begin, end = result['cached_writable']
    npu = host.abi.uses_npu(symbols)
    for symbol, key, bytes_ in (('os_npu_guard_record', 'npu_guard', 64),
                              ('os_npu_register_record', 'npu_register', (64, 224)),
                              ('os_npu_prepare_record', 'npu_prepare', 128)):
        if symbol in symbols and (npu or not key.startswith('npu_')):
            address, size = symbols[symbol]
            require((size in bytes_ if isinstance(bytes_, tuple) else size == bytes_) and address % 8 == 0 and begin <= address < address + size <= end,
                    '%s outside preserved image RAM.' % symbol)
            result[key] = {'address': address, 'bytes': size}
    if npu:
        address, size = symbols['os_npu_published_report']
        require(size == npu_capture.REPORT_BYTES and begin <= address < address + size <= end,
                'NPU stop report outside preserved image RAM.')
        result['npu_stop'] = {'address': address, 'bytes': size}
    thermal_producers = [name in symbols for name in ('os_thermal_record_begin', 'os_thermal_record_end')]
    require(thermal_producers[0] == thermal_producers[1], 'Partial thermal producer presence.')
    if all(thermal_producers):
        result['thermal'] = thermal_capture.geometry(image)
    gpu = gpu_capture.geometry(image)
    if gpu is not None:
        result['gpu_receipt'] = gpu
    watchdog = host.watchdog_marker(image)
    if watchdog is not None:
        result['watchdog'] = watchdog
    return result


def decode_npu_stop(raw, epoch, generation):
    """Mandatory native local-stop publication; application output is separate. The NPU is an optional service, and the
    OS's own finish refuses a run that has an NPU to stop and has not published the stop (os_npu_retirement_check).
    An all-zero report is therefore an NPU that the application never opened, or whose open failed because the NPU
    was absent (it failed before the NPU answered); the report does not say which."""
    require(len(raw) == npu_capture.REPORT_BYTES, 'Incomplete native NPU stop report.')
    if not any(raw):
        return {'state': 'no-stop-needed'}
    report = dict(zip(npu_capture.FIELDS, struct.unpack_from(npu_capture.LAYOUT, raw)))
    require((report['magic'], report['version'], report['bytes'], report['epoch'], report['generation']) ==
            (npu_capture.MAGIC, 1, npu_capture.REPORT_BYTES, epoch, generation),
            'Native NPU stop layout or run (epoch, generation) differs.')
    require((report['finished'], report['stopped'], report['retained']) == (1, 1, 0),
            'Native NPU local stop incomplete or faulted.')
    # Functional mismatch/refusal does not revoke local quiescence. Its copied
    # operands survive restoration and are classified by the application.
    return {key: report[key] for key in ('finished', 'stopped', 'retained', 'mismatches', 'refused', 'jobs', 'jobs_selected',
                                         'generation')}


COUNTER_HZ = 24_000_000      # the generic counter (include/a733_smp_counter.h)


def decode_published(copied, geometry):
    """The NPU's published records: npu-guard the placement request's pool, its alias guard and the result of checking it,
    npu-prepare and npu-register the preparation and registration times."""
    out = {}
    if 'npu-guard' in copied:
        names = ('pool_base', 'pool_bytes', 'guard_base', 'guard_bytes', 'checked', 'differing_words', 'first_difference', 'pattern')
        out['npu_guard'] = dict(zip(names, struct.unpack('<8Q', copied['npu-guard'])))
    if 'npu-prepare' in copied:
        names = ('graphs', 'bytes', 'copy_us', 'reserve_us', 'decode_us', 'layout_us', 'carve_us', 'place_us', 'fill_us', 'native_us',
                 'finish_us', 'total_us', 'cycles', 'ticks', 'sctlr_el1', 'midr_el1')
        record = dict(zip(names, struct.unpack('<16Q', copied['npu-prepare'])))
        # The clock the work ran at, measured: the core's cycles over the generic counter's ticks (24 MHz), a lower bound when the
        # core waited for an interrupt. The data cache and MMU are SCTLR_EL1.C and .M.
        record['cpu_mhz'] = record['cycles'] * COUNTER_HZ / record['ticks'] / 1e6 if record['ticks'] and record['cycles'] else None
        record['data_cache_on'] = bool(record['sctlr_el1'] & 4)
        record['mmu_on'] = bool(record['sctlr_el1'] & 1)
        record['core_part'] = (record['midr_el1'] >> 4) & 0xfff
        parts = ('copy_us', 'reserve_us', 'decode_us', 'layout_us', 'carve_us', 'place_us', 'fill_us', 'native_us', 'finish_us')
        record['unattributed_us'] = record['total_us'] - sum(record[k] for k in parts)
        out['npu_prepare'] = record
    if 'npu-register' in copied:
        words = struct.unpack_from('<8Q', copied['npu-register'])
        graphs = words[0]
        out['npu_register'] = {'graphs': graphs, 'bytes': words[1], 'copy_us': words[2], 'decode_us': words[3], 'layout_us': words[4],
                               'idle_gates': words[5], 'idle_resumes': words[6], 'idle_resume_max_us': words[7],
                               'per_graph_us': {'copy': words[2] / graphs, 'decode': words[3] / graphs, 'layout': words[4] / graphs}
                               if graphs else None}
        if len(copied['npu-register']) == 224:
            out['npu_register']['starts'], out['npu_register']['stops'] = struct.unpack_from('<2Q', copied['npu-register'], 208)
            names = ('waits', 'events', 'deadlines', 'idle_events', 'idle_deadlines', 'idle_us')
            owners = {}
            for i, owner in enumerate(('service', 'bootstrap', 'mailbox')):
                counts = dict(zip(names, struct.unpack_from('<6Q', copied['npu-register'], 64 + 48 * i)))
                idle_wakes = counts['idle_events'] + counts['idle_deadlines']
                counts['idle_wakes_per_second'] = idle_wakes * 1e6 / counts['idle_us'] if counts['idle_us'] else None
                owners[owner] = counts
            out['npu_owner_wakes'] = owners
    return out


def mandatory_return(copied, qualification, epoch, generation):
    """Validate the NPU's local stop, when the image uses the NPU, before anything else is decoded."""
    result = {}
    if 'npu_stop' in qualification:
        result['npu_stop'] = decode_npu_stop(copied['npu-stop'], epoch, generation)
    return result


def decode_rails(raw):
    """The clock owner's last confirmed PMIC readbacks; zero means unread.

    These readings follow the owner's close, which settles every rail it raised,
    and precede the external helper's rail normalization.
    """
    dcdc5, dcdc3 = struct.unpack('<2I', raw)
    return {'dcdc5_uv': dcdc5 or None, 'dcdc3_uv': dcdc3 or None,
            'source': 'last confirmed PMIC readbacks at CPU clock close'}


def decode_clock(record, dsu, pattern, parked):
    """The clock owner's last publication, read from image RAM after the return.

    record packs the applied CPU-L and CPU-B points in MHz and their rail voltages in mV, 11 bits each, then a 20-bit
    count of completed transitions (pack() in apps/os/cpu.c); a zero voltage was not read. A zero record was never
    published: the owner closed in START, before its first inspection. pattern has bit 0 for CPU-L and bit 1 for CPU-B
    when their pattern or frequency-modulation enables were seen; parked is the longest park of any transition."""
    word = struct.unpack('<Q', record)[0]
    if not word:
        return {'published': False, 'source': 'CPU clock owner publication at return'}
    return {'published': True, 'cpu_l_mhz': word & 0x7ff, 'cpu_b_mhz': word >> 11 & 0x7ff,
            'cpu_l_mv': (word >> 22 & 0x7ff) or None, 'cpu_b_mv': (word >> 33 & 0x7ff) or None,
            'transitions': word >> 44 & 0xfffff, 'dsu_mhz': struct.unpack('<I', dsu)[0],
            'pattern_bits': struct.unpack('<I', pattern)[0], 'parked_max_us': struct.unpack('<Q', parked)[0],
            'source': 'CPU clock owner publication at return'}


def main():
    parser = argparse.ArgumentParser(description='Decode a copied published result record into its payload.')
    parser.add_argument('--image', type=Path)
    parser.add_argument('--record', type=Path, required=True)
    parser.add_argument('--epoch', type=lambda x: int(x, 0), required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    payload = host.decode_result(args.record.read_bytes(), args.epoch)
    with args.output.open('xb') as stream:
        stream.write(payload)
    print(json.dumps({'bytes': len(payload), 'sha256': hashlib.sha256(payload).hexdigest()}))


if __name__ == '__main__':
    main()
