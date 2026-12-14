"""Offline image preparation for tools/board.py; no device access."""
import hashlib
import io
import sys
import json
import os
import re
from pathlib import Path
import secrets
import struct
import subprocess
from elftools.common.exceptions import ELFError
from elftools.elf.elffile import ELFFile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import memory_layout

ROOT = Path(__file__).resolve().parents[1]
RUNNER_DRAM = memory_layout.record()['runner_dram']
CACHE = Path.home() / '.cache/sunstoneos'
CLANG, LLD = Path('/usr/bin/clang-21'), CACHE/'host/usr/bin/ld.lld-21'
NPU_ENTRY_GATES = {0x070101ac: 1, 0x020025c0: 1 << 6, 0x020025e0: 1 << 18}
NPU_PCK4 = (0x07064000, 0x07064008)


def load(name, path):
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


def require(ok, message):
    if not ok:
        raise ValueError(message)


# Every OS image links the NPU service; an application uses the NPU when its image links an NPU entry point
# (tools/sunstone_abi.py NPU_ENTRY_POINTS), and the NPU must then be on before launch (validate_npu_on).
ABI = load('board_images_abi', ROOT/'tools/sunstone_abi.py')


def uses_npu(symbols):
    return ABI.uses_npu(symbols or {})


def npu_on_required(info):
    return bool(info.get('finite_npu') or uses_npu(info.get('symbols')))


def validate_npu_on(words):
    """Captured gates and coherent policy/status must establish an already ON NPU."""
    for address, mask in NPU_ENTRY_GATES.items():
        value = words.get(hex(address))
        require(type(value) is int and 0 <= value <= 0xffffffff,
                f'Missing captured NPU entry gate at {address:#x}.')
        require(value & mask == mask, f'NPU entry gate is closed at {address:#x}; PPU access refused.')
    for address in NPU_PCK4:
        value = words.get(hex(address))
        require(type(value) is int and 0 <= value <= 0xffffffff,
                f'Missing captured NPU PCK4 state at {address:#x}.')
    require(all(words[hex(address)] & 15 == 8 for address in NPU_PCK4),
            'NPU PCK4 policy/status must both be ON (8); OFF or uncertain state is refused.')


BOARD_WORDS = 'board-words.json'


def board_words_path():
    return CACHE/BOARD_WORDS


def record_board_words(result, path=None):
    """Refresh the recorded board words from a completed run's result; returns the words it added or changed.

    Two kinds of word are read from the board under the port lock and kept in the result: the NPU entry state
    (`npu_on_admission`, kept when its status is ON and validate_npu_on accepts it) and the CPU, thermal and clock state
    words (`live_words`, kept when the run returned). Each is a fact the board showed, with the run that
    showed it. An offline preparation (offline_words) reads them in place of a live read."""
    path = path or board_words_path()
    found = {}
    proof = result.get('npu_on_admission') or {}
    if proof.get('status') == 'ON':
        try:
            validate_npu_on(proof.get('words', {}))
            found.update(proof['words'])
        except (ValueError, KeyError):
            pass
    if result.get('outcome') == 'returned':
        found.update({a: v for a, v in (result.get('live_words') or {}).items() if type(v) is int and 0 <= v <= 0xffffffff})
    if not found:
        return {}
    try:
        record = json.loads(path.read_text())
    except (OSError, ValueError):
        record = {'schema': 'board-words-v1', 'words': {}, 'runs': {}}
    changed = {a: v for a, v in found.items() if record['words'].get(a) != v}
    if changed:
        record['words'].update(found)
        record['runs'].update({a: {'sid': result.get('sid'), 'time': result.get('time'), 'port': result.get('port')} for a in changed})
        path.parent.mkdir(parents=True, exist_ok=True)
        temporary = path.with_suffix('.tmp')
        temporary.write_text(json.dumps(record, indent=1, sort_keys=True))
        temporary.replace(path)
    return changed


def seed_board_words(entries=None, path=None):
    """Build the recorded words from the finished runs already on this machine (newest last); used when none are recorded."""
    root = entries or CACHE/'board-queue/entries'
    for result in sorted(root.glob('*/run/result.json')):
        try:
            record_board_words(json.loads(result.read_text()), path)
        except (OSError, ValueError):
            continue


def offline_words(path=None):
    """Board words that stand in for a live read when a submission is checked without the board.

    The state check (tools/board_state.py state_check) and the NPU entry check read them; an offline check validates
    their consistency, not their liveness. The base is the CPU thermal capture of the evidence
    cache; the recorded words (record_board_words, refreshed by the runner from every completed run that read them) are
    laid over it. Returns None when neither is on this machine."""
    path = path or board_words_path()
    if not path.is_file():
        seed_board_words(path=path)
    capture = CACHE/'evidence/sol-resume-20261031/port-3-3/cpu-thermal-state/session.json'
    words = None
    if capture.is_file():
        words = {}
        for transaction in json.loads(capture.read_text())['transactions']:
            command = transaction['command']
            addresses = [int(command[i+1], 16) for i, item in enumerate(command) if item == 'readl']
            words.update({hex(a): int(v, 16) for a, v in zip(addresses, transaction['stdout'].split())})
    try:
        recorded = json.loads(path.read_text())['words']
    except (OSError, ValueError, KeyError):
        recorded = None
    if recorded:
        words = {**(words or {}), **recorded}
    return words


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def symbols(image):
    elf = ELFFile(io.BytesIO(Path(image).read_bytes()))
    table = elf.get_section_by_name('.symtab')
    result = {}
    for s in table.iter_symbols() if table else ():
        if s['st_shndx'] != 'SHN_UNDEF':
            result[s.name] = (int(s['st_value']), int(s['st_size']))
    return result


def symbol_bytes(image, name):
    elf = ELFFile(io.BytesIO(Path(image).read_bytes()))
    addr, size = symbols(image)[name]
    for s in elf.iter_segments():
        if s['p_type'] == 'PT_LOAD' and s['p_vaddr'] <= addr and addr + size <= s['p_vaddr'] + s['p_filesz']:
            return s.data()[addr - s['p_vaddr']:addr - s['p_vaddr'] + size]
    raise ValueError('Symbol has no file bytes: ' + name)


def radio_record_admission(image, names, decoder=None):
    """Refuse a radio image whose result record version the runner's decoder does not read. Images before the
    os_radio_result_version symbol write version 2."""
    decoder = decoder or load('radio_result', ROOT/'tools/radio_result.py')
    version = struct.unpack('<I', symbol_bytes(image, 'os_radio_result_version'))[0] \
        if 'os_radio_result_version' in names else 2
    require(version in decoder.VERSIONS,
            'The image writes radio result record version %d; its session decoder decodes versions %s.'
            % (version, ', '.join(str(v) for v in decoder.VERSIONS)))
    return version


def finite_npu_files(args):
    """Resolve the native session and exact build manifest consumed by admission."""
    template = Path(args.template) if args.template else None
    session = getattr(args, 'records', None) or (template/'session.bin' if template else None)
    require(session is not None, 'NPU requires --records or a template directory with session.bin.')
    manifest = getattr(args, 'manifest', None)
    if manifest is None:
        manifest = template/'manifest.json' if template else Path(args.image).parent/'manifest.json'
        if not manifest.is_file():
            manifest = Path(args.image).parent/'manifest.json'
    return Path(manifest), Path(session)


def finite_npu_info(image, host, finite, manifest):
    """Admit native NPU geometry against its exact watchdog and session contract."""
    watchdog = host.watchdog_marker(image)
    require(watchdog == {'mode': 0xb1, 'session_seconds': 20},
            'NPU requires the exact host-armed watchdog marker (mode 0xb1, 20 seconds).')
    parts, address, build, layout, geometry = finite.image_profile(Path(image).read_bytes(), manifest)
    profile = finite.geometry_profile(geometry)
    profiles = [finite.STARTUP, finite.INFERENCE, finite.RUNTIME, finite.RESTART,
                finite.SWITCH, finite.SDK, finite.POWER,
                getattr(finite, 'LATENCY', 'npu-latency-return-v1')]
    # Older frozen decoders have no cancellation extension. The new decoder
    # validates its immutable command marker and controller-only recovery path.
    if getattr(finite, 'ACTIVE_CANCEL', None) == 'npu-active-cancel-return-v1':
        profiles.append(finite.ACTIVE_CANCEL)
    require(profile in profiles, 'Unsupported finite NPU profile.')
    require(layout[:3] == (456, 224, 232), 'NPU development session layout differs.')
    return {'watchdog': watchdog, 'geometry': geometry, 'session_layout': list(layout),
            'execution_profile': profile, 'image_sha256': sha(image), 'build_id': build.hex()}


SOURCE_REVISION_SYMBOL = 'a733_source_revision'


def embedded_source_revision(image):
    """The source revision an image carries (cmake/source-revision-write.cmake), or None.

    The object is 48 bytes: "SRV1", the 40 hex digits of HEAD at the build, '1' when that revision was known and '0' when not, and '1'
    when tracked files had uncommitted changes. None for a file that is not an ELF, an image built before images carried it, and an
    object that is not in this layout. 'known' is false when the build was not in a git checkout; its revision is then zeros."""
    try:
        with Path(image).open('rb') as stream:
            elf = ELFFile(stream)
            table = elf.get_section_by_name('.symtab')
            found = [s for s in table.iter_symbols() if s.name == SOURCE_REVISION_SYMBOL and s['st_shndx'] != 'SHN_UNDEF'] if table else []
            if len(found) != 1 or int(found[0]['st_size']) != 48:
                return None
            section = elf.get_section(found[0]['st_shndx'])
            offset = int(found[0]['st_value']) - section['sh_addr']
            data = section.data()[offset:offset + 48]
    except (OSError, ValueError, ELFError):
        return None
    if data[:4] != b'SRV1' or not re.fullmatch(rb'[0-9a-f]{40}[01][01]\x00\x00', data[4:]):
        return None
    return {'revision': data[4:44].decode(), 'known': data[44:45] == b'1', 'dirty': data[45:46] == b'1'}


def enters_image(args):
    """Whether the run enters the image. Every run does except a boot-once run that stops in the card's stage 2
    (--boot-once-measure): the runner then checks only what that run uses, the image's identity against the slot
    manifest, and skips the checks that serve entering it: the result record (inspect), the upload plan and the host
    pre-flight of its session (board.py check_image and preflight_record)."""
    return not getattr(args, 'boot_once_measure', None)


# The application entry points of the USB host classes (include/sunstone_app.h): storage, keyboard, keyboard and mouse
# events, serial and camera. The linker drops every one the application does not call.
USB_HOST_ENTRY_POINTS = ('ss_storage_read', 'ss_key_report', 'ss_input_open', 'ss_usb_serial_open', 'ss_usb_camera_open')


def inspect(image, kind, descriptor=None, host_tree=None, manifest=None, enters=True, *, pinned=False):
    tree = host_tree or ROOT
    physical_tree = ROOT if pinned else tree
    host = load('board_records', physical_tree / 'apps/os/host.py')
    names = symbols(image) if Path(image).read_bytes()[:4] == b'\x7fELF' else {}
    descriptor = descriptor or {}
    if descriptor:
        require(descriptor.get('image_sha256') == sha(image), 'Image descriptor hash differs.')
    if 'a733_card_fel_profile' in names:
        require(kind == 'probe', 'Card FEL recovery uses --kind probe.')
        recovery = load('card_fel_recovery_contract', ROOT/'tools/card_recovery.py').inspect(image)
        return {'symbols': names, 'watchdog': recovery['watchdog'], 'generic': False, 'entry_guard': False,
                'descriptor': descriptor, 'card_fel_recovery': recovery, 'usb_class': False}
    if 'usb_vbus_probe_profile' in names:
        profile = symbol_bytes(image, 'usb_vbus_probe_profile')
        require(profile in [struct.pack('<3Q', 0x3153554256535355, 1, mode) for mode in (0, 1, 10)],
                'Unsupported PL8 VBUS diagnostic profile.')
        require(kind == 'probe' and 'sunstone_probe_marker' in names,
                'PL8 VBUS diagnostic requires the native probe contract.')
    if kind == 'usb-class':
        require('sunstone_probe_marker' in names,
                'USB class images require the native probe contract and real device cleanup; retained OS images cannot return.')
        require('a733_usb2_native_poll' in names,
                'USB class kind requires the linked native USB host controller.')
    if kind in ('probe', 'usb-class') and 'sunstone_probe_marker' in names:
        usb_class = 'a733_usb2_native_poll' in names
        native = load('native_probe_contract', ROOT/'tools/board_probe.py').inspect(
            image, usb_pool=host.usb_pool_geometry if usb_class else None)
        return {'symbols':names,'watchdog':native['watchdog'],'generic':False,'entry_guard':False,
                'descriptor':descriptor,'native_probe':native,'usb_class':usb_class}
    if kind == 'npu' and 'ss_result_record' not in names:
        finite = load('inspect_npu_irq', physical_tree/'apps/npu-interrupt/host.py').finite
        if manifest is None:
            manifest = json.loads((Path(image).parent/'manifest.json').read_bytes())
        facts = finite_npu_info(image, host, finite, manifest)
        # Current admission excludes physical OFF even with a frozen geometry parser.
        require(facts.get('execution_profile') != finite.POWER,
                'Unsupported physical NPU OFF profile; use local stop/restart.')
        return dict(facts, symbols=names, generic=False, entry_guard=False,
                    descriptor=descriptor, finite_npu=True,
                    failure_return='npu_failure_return_profile' in names)
    marker = host.watchdog_marker(image) if names else descriptor.get('watchdog')
    require(marker is not None, 'Image does not admit the host-armed watchdog; rebuild with RTC breadcrumbs.')
    require(set(marker) == {'mode', 'session_seconds'} and all(type(v) is int for v in marker.values()) and
            marker['mode'] & 0xff0f == 1 and 1 <= marker['mode'] >> 4 <= 11 and
            1 <= marker['session_seconds'], 'Invalid watchdog marker.')
    generic = 'ss_result_record' in names
    geometry = None
    if kind != 'probe':
        require(generic, 'No application result record (ss_result_record) in the image.')
        base = load('inspect_image_parts', ROOT/'tools/check-a733-smp.py')
        base.image_parts(Path(image))
        if generic and enters:
            load('image_result_layout', tree/'apps/os/host.py').result_geometry(image)
            returning = load('inspect_return_geometry', physical_tree/'apps/os/cpu-return-host.py')
            geometry = returning.geometry(Path(image))
            if kind == 'gpu-return':
                # Every OS image links the GPU queue and its receipt; the GPU kind is an application that submits work.
                require('gpu_receipt' in geometry and 'gpu_queue_submit' in names,
                        'GPU kind requires an application that submits GPU work.')
        if kind=='npu':
            require(uses_npu(names), 'NPU kind requires an application that uses the NPU.')
        if generic and enters and uses_npu(names):
            require('npu_stop' in geometry, 'NPU image requires its mandatory stop receipt.')
    else:
        require(descriptor.get('purpose')=='watchdog-reset-diagnostic','Raw probes admit only the intentional watchdog-reset diagnostic; use the native ELF contract.')
        require(descriptor.get('schema') == 'sunstone-board-probe-v1', 'Probe requires a hash-bound .board.json descriptor.')
        require(descriptor.get('entry') == 0x41000000 and descriptor.get('report_address') == 0x42000000,
                'Probe entry/report reservations differ.')
    return {'symbols': names, 'watchdog': marker, 'generic': generic,
            'entry_guard': 'os_cpu_return_entry_profile' in names, 'descriptor': descriptor,
            'failure_return': 'os_cpu_return_failure' in names,
            'report_geometry': geometry,
            'usb_class': any(name in names for name in USB_HOST_ENTRY_POINTS)}


def policy(info, args):
    """Check board policy before any device access."""
    d = info['descriptor']
    approved = args.approved_by == 'coordinator'
    if getattr(args, 'lifetime', 'returning') == 'resident':
        require(info.get('generic') and args.kind == 'cpu-return',
                'Resident FEL qualification requires a generic CPU OS image.')
        require(not preserving(args), 'Resident watchdog reset loses DRAM; --preserve-dram is incompatible.')
        # The board comes back to FEL without a stop-on-finish profile: USB0 is a core service of every OS image, so
        # the runner reclaims a run still serving at its deadline with `reboot usb` (tools/board.py reclaim_os), and the
        # four-second WDT0 that the supervisor renews resets a hung one.
    require(not getattr(args, 'marker_clear_test', False) or approved, '--marker-clear-test requires --approved-by coordinator.')
    if getattr(args, 'rearm_expiry', None):
        recovery = info.get('card_fel_recovery')
        require(approved, '--rearm-expiry requires --approved-by coordinator.')
        require(isinstance(recovery, dict) and recovery.get('profile', {}).get('entry') == 2,
                '--rearm-expiry runs with the warm-entry SRAM proof image (a733-card-fel-warm.elf).')
        require(not getattr(args, 'boot_once_slot', None) and not getattr(args, 'marker_clear_test', False) and not args.storage_write,
                '--rearm-expiry is incompatible with --boot-once-slot, --marker-clear-test and --storage-write.')
    if getattr(args, 'boot_once_slot', None):
        require(approved, '--boot-once-slot requires --approved-by coordinator.')
        require(getattr(args, 'lifetime', 'returning') == 'resident',
                '--boot-once-slot runs the slot\'s bounded resident image and requires --lifetime resident.')
        require(not getattr(args, 'marker_clear_test', False) and not getattr(args, 'wifi', None),
                '--boot-once-slot is incompatible with --marker-clear-test and --wifi.')
        # A card-writing image booted from the slot takes its write bounds from the slot, not from a run input: the
        # scratch admission (tools/storage_bounds.py) finds them among the slot's asset extents.
        args.boot_once_assets = [e['sha256'] for e in boot_once_slot(args).get('extents', ()) if e.get('kind') == 2]
    require(not getattr(args, 'boot_once_measure', None) or getattr(args, 'boot_once_slot', None),
            '--boot-once-measure applies only to a --boot-once-slot run.')
    require(not getattr(args, 'usb0_run', None) or (getattr(args, 'boot_once_slot', None) and not getattr(args, 'boot_once_measure', None)),
            '--usb0-run applies only to a --boot-once-slot run that enters the image.')
    # The radio stage limit shapes the radio profile; an image without the radio's result channel has none.
    require(not getattr(args, 'radio_stage_limit', 0) or 'os_radio_result_descriptor' in (info.get('symbols') or {}),
            '--radio-stage-limit applies only to an image with the radio result channel.')
    if 'os_radio_result_descriptor' in (info.get('symbols') or {}):
        decoder_tree = args.host_tree if getattr(args, 'session_revision', None) else ROOT
        radio_record_admission(args.image, info['symbols'], load('radio_session_decoder', decoder_tree/'tools/radio_result.py'))
    if 'usb_vbus_probe_profile' in info.get('symbols', {}):
        require(approved and args.port == '3-1', 'PL8 VBUS probe requires coordinator approval on port 3-1.')
    if info.get('usb_class'):
        # Every OS image links the USB host's class services, which start when the application opens one: an image whose
        # application links a class entry point (USB_HOST_ENTRY_POINTS) drives a USB host class, as a native probe
        # (--kind usb-class) always does.
        require(approved, 'USB class launch requires --approved-by coordinator after review of source and '
                'current-cutoff evidence.')
    storage = d.get('storage_write') or args.storage_write
    # Bounded card writes (tools/storage_bounds.py): classification is default-deny. A read-only image
    # and an image without an SD core pass unchanged; any other image, and any write request, needs
    # the coordinator's approval record for the exact bounds.
    bounds = load('storage_bounds', ROOT/'tools/storage_bounds.py')
    if info.get('card_fel_recovery'):
        require(approved and args.kind == 'probe', 'Card FEL recovery requires --approved-by coordinator.')
        require(not args.input and not getattr(args, 'decoder', None),
                'Card FEL recovery takes no inputs and uses its fixed retained result decoder.')
        require(not storage and not d.get('storage_bounds') and not d.get('storage_scratch') and not d.get('storage_boot_area') and
                bounds.classify(args.image) == 'no-core', 'Card FEL recovery must have no SD core or storage-write authority.')
        require(not d.get('operating_points') and getattr(args, 'restore_rails', None) is not True,
                'Card FEL recovery carries no clock, rail or power transition authority.')
        require(not preserving(args), 'Card FEL recovery uses only SRAM and has no DRAM preservation.')
        load('card_fel_recovery_tool', ROOT/'tools/card_recovery.py').fel_bytes(args.fel)
    if info.get('generic'):
        # An OS image launched on the bench mounts its uploaded volume (contract boot_source 2), not the card. It opens the
        # card only when its application calls ss_card_open, and writes it only through the card's write fence
        # (apps/os/sd_owner.c, include/a733_storage_fence.h); the admission names the card it may write.
        names = info.get('symbols') or {}
        if bounds.OS_CARD_OPEN in names:
            bounds.admit_os(args, bounds.OS_CARD_BOOT in names)
    elif storage or bounds.classify(args.image) == 'write-capable':
        bounds.admit(d, args, sha(args.image))
    # The reviewed operating points are data (tools/cpu-reviewed-points.json, protected).
    reviewed = {k: tuple(v) for k, v in json.loads((ROOT / 'tools/cpu-reviewed-points.json').read_text())['points'].items()}
    for point in d.get('operating_points', []):
        require(isinstance(point, dict) and set(point) == {'block', 'mhz', 'mv'}, 'Invalid operating point.')
        require(approved or reviewed.get(point['block']) == (point['mhz'], point['mv']),
                'Operating point requires --approved-by coordinator.')


# The OS bench launcher (apps/os/bench-launch.c) runs in the FEL SRAM reservation 0x52000..0x52c00 with
# platform/a733-smp-observe/launch.S and launch.ld. It writes a refusal reason to the report word at 0x52d00.
LAUNCH_SOURCES = ('apps/os/bench-launch.c', 'platform/a733-smp-observe/launch.S', 'platform/a733-smp-observe/launch.ld')
LAUNCH_REPORT = 0x52d00
# The OS contract (platform/a733-smp-cached/boot.h struct a733_smp_contract): 224 bytes in the 4 KiB contract page.
CONTRACT = struct.Struct('<6Q32s4Q4Q4Q6Q')
CONTRACT_PAGE = memory_layout.record()['monitor']['contract']
BOOT_SOURCE_BENCH = 2


def launcher(out, tree=ROOT):
    """Build the OS bench launcher from TREE into OUT/launch.bin."""
    flags = ['--target=arm-none-eabi', '-march=armv8-a', '-marm', '-mfloat-abi=soft', '-ffreestanding',
             '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
             '-Os', '-g', '-Wall', '-Wextra', '-Werror', '-DSUNSTONE_A733_OS=1',
             '-I' + str(tree/'platform/a733-smp-cached'), '-I' + str(tree/'include')]
    source, entry, script = (tree/name for name in LAUNCH_SOURCES)
    commands = [[str(CLANG), *flags, '-c', str(entry), '-o', str(out/'entry.o')],
                [str(CLANG), *flags, '-c', str(source), '-o', str(out/'launch.o')],
                [str(LLD), '-T', str(script), str(out/'entry.o'), str(out/'launch.o'), '-o', str(out/'launch.elf')],
                ['/usr/lib/llvm-21/bin/llvm-objcopy', '-O', 'binary', str(out/'launch.elf'), str(out/'launch.bin')]]
    with (out/'build.log').open('w') as log:
        for command in commands:
            subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
    require(0 < (out/'launch.bin').stat().st_size <= 0xc00, 'Launcher exceeds SRAM reservation.')
    return out/'launch.bin'


def contract_bytes(identity, epoch, generation, lease, volume_base, volume_bytes):
    """The bench contract page as the runner uploads it: version 3, boot source 2 (bench), the volume, the run's
    identities and the image's build ID. The launcher fills the timing and watchdog words and publishes the magic."""
    require(len(identity) == 32 and all(0 < x < 1 << 64 for x in (epoch, generation, lease)), 'Invalid contract identity.')
    words = CONTRACT.pack(0, 3, CONTRACT.size, epoch, generation, generation ^ (1 << 64) - 1, identity,
                          0, 0, 0, 0, lease, 0, 0, 0, 0, 0, 0, 0,
                          BOOT_SOURCE_BENCH, volume_base, volume_bytes, 0, 0, 0)
    return words.ljust(CONTRACT_PAGE[1] - CONTRACT_PAGE[0], b'\0')


# The bench volume's free space beyond its files, for the application's outputs. The runner cannot know how much an
# application writes; 32 MiB is about the smallest FAT32 volume (65,541 clusters of 512 bytes, tools/fat32_image.py), so
# a run without inputs gets the smallest volume and every run at least this much free space. Free clusters cost DRAM
# only: they are not uploaded (a preserving run backs up the whole volume). A run that writes more passes --volume-mib.
VOLUME_MARGIN = 32 << 20
BLOCK = 2 << 20
# Where a bench volume may lie, in order of preference: level-1 slot 1, then the upper memory below 4 GiB, the reach of
# FEL's 32-bit addresses (tools/memory_layout.py). Not the run-data window below 0x48000000: the OS holds the volume in
# its memory ledger, which starts there (apps/os/admission.c OS_VOLUME_FLOOR), and refuses a volume below it. The
# volume avoids the image's load segments (the application image area among them) and the reservations below.
VOLUME_AREAS = (memory_layout.record()['slot1_area'], (memory_layout.record()['upper_area'][0], RUNNER_DRAM[1]))
RESERVED = (memory_layout.record()['image']['image_ram'],     # the OS image's RAM and the EL3 monitor block
            (0x47000000, 0x47400000))                          # stage 2's monitor (boot/a733/stage2/link.ld)


def input_name(path):
    """The name of a run input under /input on the volume: NAME of --input NAME=PATH, else the file's own name."""
    return getattr(path, 'volume_name', None) or Path(path).name


def volume_files(args, info):
    """[(path, content)] of the bench volume: /input/NAME for each input, /sunstone/wifi/NAME reserved for the Wi-Fi
    credential (the runner writes its bytes from memory at launch, never into the bundle), and the radio profile and
    firmware under /sunstone/firmware for an image whose catalogue pins one of the known firmware sets."""
    files = [('/input/' + input_name(path), Path(path).read_bytes()) for path in args.input]
    if getattr(args, 'wifi', None):
        files.append(('/sunstone/wifi/' + args.wifi, load('bench_wifi', ROOT/'tools/wifi-credential.py').CARD_FILE_BYTES))
    scan = load('bench_radio', ROOT/'tools/radio_scan_prepare.py')
    image = Path(args.image).read_bytes()
    if any(catalogue[3][2].encode() in image for _, catalogue in scan.FIRMWARE_SETS):
        files += scan.volume_files(getattr(args, 'radio_stage_limit', 0), image)
    return files


def volume_place(size, taken):
    """The lowest 2 MiB-aligned base in VOLUME_AREAS for a volume of SIZE bytes that overlaps no (address, bytes) of
    TAKEN and no RESERVED range."""
    blocked = sorted([(a - a % BLOCK, -(-(a + n) // BLOCK) * BLOCK) for a, n in taken if n] + list(RESERVED))
    for low, high in VOLUME_AREAS:
        base = low
        for start, end in blocked:
            if end <= base or start >= base + size:
                continue
            base = max(base, end)
        # One pass suffices: the ranges are sorted by start, and base only moves past a range it overlapped.
        if base + size <= high and all(end <= base or start >= base + size for start, end in blocked):
            return base
    raise ValueError('No room below 4 GiB for a bench volume of %d MiB beside the image.' % (size >> 20))


def bench_plan(args, info, out, tree=ROOT):
    """The upload plan of an OS image on the bench (docs/board-runner.md, "Launch an OS image on the bench").

    Uploads: the image's load segments; the bench volume from its base up to its last used cluster (tools/fat32_image.py);
    a zeroed result page at 0x42000000; the version-3 contract page at 0x42004000 (contract_bytes); a zeroed launcher
    report word; and the launcher at 0x52000, which the runner executes after arming WDT0 in mode 0x41. A Wi-Fi
    credential is not in the plan's files: plan['credential'] names where its volume file lies, and the runner writes it
    from memory (tools/board.py Live.deliver_credential)."""
    fat32 = load('bench_fat32', ROOT/'tools/fat32_image.py')
    base = load('runner_base', ROOT/'tools/check-a733-smp.py')
    parts, _, identity = base.image_parts(Path(args.image))
    out.mkdir(parents=True, exist_ok=True)
    files = volume_files(args, info)
    content = sum(-(-(n if type(n) is int else len(n)) // 512) * 512 + 512 for _, n in files)
    if getattr(args, 'volume_mib', None):
        size = args.volume_mib << 20
    else:
        size = max(-(-(content + VOLUME_MARGIN) // BLOCK) * BLOCK, -(-fat32.minimum_size() // BLOCK) * BLOCK)
    require(size % BLOCK == 0, 'The bench volume is a whole number of 2 MiB blocks.')
    volume = fat32.build(size, files, ['/input', '/output'])
    taken = [(p['address'], p['memory_bytes']) for p in parts] + list(memory_layout.app_extents(args.image))
    volume_base = volume_place(size, taken)
    epoch, generation, lease = [secrets.randbits(62) | 1 for _ in range(3)]
    uploads = [(p['address'], write(out/f'segment-{i}.bin', p['data'])) for i, p in enumerate(parts) if p['data']]
    uploads += [(volume_base, write(out/'volume.bin', volume.image)),
                (memory_layout.record()['monitor']['result'][0], write(out/'result-zero.bin', bytes(16384))),
                (CONTRACT_PAGE[0], write(out/'contract.bin', contract_bytes(identity, epoch, generation, lease,
                                                                           volume_base, size))),
                (LAUNCH_REPORT, write(out/'report-zero.bin', bytes(8))),
                (LAUNCHER_SRAM[0], launcher(out, tree))]
    returning = load('prepare_return_geometry', tree/'apps/os/cpu-return-host.py')
    plan = dict(epoch=epoch, generation=generation, lease=lease, uploads=uploads, launch=['exe', hex(LAUNCHER_SRAM[0])],
                # How long the runner waits for the run before it reclaims the board: --run-seconds, else the image's
                # marker (60 s, apps/os/host.py RUN_SECONDS, for a marker that carries none).
                watchdog={'mode': 0x41, 'session_seconds': getattr(args, 'run_seconds', None) or info['watchdog']['session_seconds']},
                lifetime=getattr(args, 'lifetime', 'returning'), format='generic', geometry=info['report_geometry'],
                return_host=returning, image_ram=returning.IMAGE_RAM, app_extents=memory_layout.app_extents(args.image),
                volume={'base': volume_base, 'bytes': size, 'uploaded_bytes': len(volume.image),
                        'files': {path: n for path, (_, n) in volume.files.items()},
                        'cluster_bytes': volume.geometry['cluster_bytes']},
                # The OS may write anywhere in its volume, so a preserving run backs up all of it.
                input_regions=[{'address': volume_base, 'bytes': size}])
    if getattr(args, 'wifi', None):
        offset, count = volume.files['/sunstone/wifi/' + args.wifi]
        plan['credential'] = {'address': volume_base + offset, 'bytes': count}
    plan['preserve_regions'] = preservation_regions(plan)
    validate_uploads(plan)
    return plan


def prepare(args, info, live, out):
    pinned = bool(getattr(args, 'session_revision', None))
    tree = getattr(args, 'host_tree', None) or ROOT
    physical_tree = ROOT if pinned else tree
    if npu_on_required(info):
        validate_npu_on(live.get('words', {}))
    if info.get('finite_npu'):
        finite = load('prepare_npu_irq', physical_tree/'apps/npu-interrupt/host.py').finite
        helper = load('prepare_npu_development', physical_tree/'apps/npu-finite/development.py')
        require(not args.input and not getattr(args, 'decoder', None),
                'Finite NPU images use linked inputs and their native result decoder.')
        manifest, session = finite_npu_files(args)
        meta = helper.prepare(finite, Path(args.image), manifest, session, live, out,
                              str(CLANG), str(LLD), str(args.objcopy))
        helper.validator(finite, finite.watchdog_marker)(out)
        uploads = [(part['address'], out/part['name']) for part in meta['segments']]
        uploads += [(0x42000000,out/'result-zero.bin'),(0x42004000,out/'contract.bin'),
                    (0x52c00,out/'request.bin'),(0x52d00,out/'report-zero.bin'),(0x52000,out/'launch.bin')]
        return dict(meta, uploads=uploads, launch=['exe','0x52000'], format='npu', finite=finite)
    if info.get('native_probe'):
        return load('prepare_native_probe', ROOT/'tools/board_probe.py').prepare(args.image,info['native_probe'],args.input,out)
    if info.get('card_fel_recovery'):
        return load('prepare_card_fel_recovery', ROOT/'tools/card_recovery.py').prepare(info['card_fel_recovery'],args.input,out)
    if args.kind == 'probe':
        out.mkdir()
        raw = Path(args.image).read_bytes()
        # Raw probes have an explicit descriptor and may only use the kernel interval.
        require(raw[:4] != b'\x7fELF' and 0 < len(raw) <= 0x100000, 'Probe requires a flat kernel image <= 1 MiB.')
        return {'epoch': 1, 'generation': 1, 'launch': ['reset64', '0x41000000'],
                'uploads': [(0x41000000, Path(args.image)), (0x42000000, write(out/'blank.bin', bytes(16384)))],
                'watchdog': info['watchdog'], 'format': 'probe'}
    # An OS image: its load segments, the bench volume, the contract and the launcher (bench_plan). The state check
    # refuses before launch what the image's own entry guards refuse (tools/board_state.py).
    require(info.get('generic'), 'The runner launches OS images that publish ss_result_record.')
    findings, _ = load('runner_dev', ROOT/'tools/board_state.py').state_check(live['words'])
    require(not findings, '; '.join(findings))
    return bench_plan(args, info, out, physical_tree)


def boot_once_slot(args):
    """Verify that the submitted image is the runtime the slot manifest names, and return the record the result carries.

    The manifest is the plan of tools/boot-slots.py (or the card build's manifest): its kind 1 extent holds the flat runtime
    image, whose SHA-256 must equal the hash of the flat runtime built from the submitted ELF (apps/os/card.py). An image
    with an application image area needs the one kind 3 extent with the area's load address and SHA-256 (flat_area), and
    an image without one needs none. The run then names exactly what the card boots; no byte of the card is read or written.

    It first requires a measured watchdog recovery for every stage of the chain (tools/boot_chain.py): a stage that hangs
    with no WDT0 reset leaves the board off USB until the card is removed."""
    chain = load('boot_once_chain', ROOT/'tools/boot_chain.py')
    measure = getattr(args, 'boot_once_measure', None)
    if measure:
        # The card's stage 2 stops at the arming that covers this stage, so the run measures that arming's expiry
        # (docs/designs/card-boot-chain.md, "Measuring the OS row").
        require(getattr(args, 'approved_by', None) == 'coordinator', '--boot-once-measure requires --approved-by coordinator.')
        # The expiry build stops in stage 2 as the stopping build does; only its reset differs.
        reason = chain.measurable({'stage2-expiry': 'stage2'}.get(measure, measure))
        require(reason is None, 'Boot-once measurement refused: %s.' % reason)
    else:
        problems = chain.unproven()
        require(not problems, 'Boot-once refused: a stage of the card boot chain has no measured watchdog recovery. ' +
                ' '.join(problems))
    path = Path(args.boot_once_slot)
    raw = path.read_bytes()
    try:
        manifest = json.loads(raw)
    except ValueError as error:
        raise ValueError('The boot-once slot manifest is not JSON: %s' % error) from None
    extents = manifest.get('extents') if isinstance(manifest, dict) else None
    require(isinstance(extents, list) and extents and manifest.get('kind', 'a733-boot-slot-plan') == 'a733-boot-slot-plan',
            'The boot-once slot manifest has no boot slot extents.')
    runtime = [e for e in extents if isinstance(e, dict) and e.get('kind') == 1]
    require(len(runtime) == 1 and re.fullmatch(r'[0-9a-f]{64}', str(runtime[0].get('sha256', ''))),
            'The boot-once slot manifest needs exactly one runtime extent (kind 1) with a SHA-256.')
    card = load('boot_once_runtime', ROOT/'apps/os/card.py')
    flat = card.flat_runtime(args.image)
    digest = hashlib.sha256(flat).hexdigest()
    require(digest == runtime[0]['sha256'],
            'The submitted image flattens to runtime %s, but the slot manifest names %s; the card would boot another image.'
            % (digest, runtime[0]['sha256']))
    area = card.flat_area(args.image)
    named = [(e.get('load'), e.get('sha256')) for e in extents if isinstance(e, dict) and e.get('kind') == 3]
    require(named == ([] if area is None else [(area[0], hashlib.sha256(area[1]).hexdigest())]),
            'The slot manifest\'s application area extents %s differ from the submitted image\'s; the card would boot '
            'another application.' % named)
    return {'manifest_sha256': hashlib.sha256(raw).hexdigest(), 'slot': manifest.get('slot'),
            'generation': manifest.get('generation'), 'entry': manifest.get('entry'),
            'runtime_sha256': digest, 'runtime_bytes': len(flat),
            'extents': [{k: e.get(k) for k in ('name', 'kind', 'load', 'bytes', 'sha256')} for e in extents]}


def preserving(args):
    """True when the run saves and restores DRAM. A caller without the option keeps the safe behavior."""
    return bool(getattr(args, 'preserve_dram', True))


def preservation_regions(plan):
    """Union the linked image/monitor, application, input and device DRAM extents."""
    geo = plan['geometry']
    extents = [plan['image_ram'], (geo['report_address'], geo['report_bytes']),
               (geo['output_address'], geo['output_bytes'])]
    extents += [(geo[name][0], geo[name][1] - geo[name][0])
                for name in ('monitor', 'cached_writable')]
    extents += [(r['address'], r['bytes']) for r in geo['application_regions']]
    extents += [(r['address'], r['bytes']) for r in plan['input_regions']]
    # The image's application area (tools/memory_layout.py app_extents): uploaded, so backed up and restored too.
    extents += list(plan.get('app_extents', ()))
    merged = []
    for address, size in sorted(extents):
        require(type(address) is int and type(size) is int and size > 0 and
                RUNNER_DRAM[0] <= address < address + size <= RUNNER_DRAM[1],
                'Preservation extent %#x..%#x is outside the DRAM the runner can address (%#x..%#x, the reach of a '
                '32-bit FEL address); a run that needs memory there cannot be preserved.' % (
                    address, address + size, RUNNER_DRAM[0], RUNNER_DRAM[1]))
        high = address + size
        if merged and address <= merged[-1][0] + merged[-1][1]:
            low, count = merged[-1]
            merged[-1] = (low, max(low + count, high) - low)
        else:
            merged.append((address, size))
    return merged


def preserve_estimate(plan):
    """(bytes, seconds): what backing up and restoring the plan's preservation regions transfers, and its time."""
    total = sum(size for _, size in plan['preserve_regions'])
    return total, memory_layout.preserve_seconds(total)


def require_budget(plan, budget_seconds):
    """Refuse a preserving plan whose estimated transfer exceeds the budget the submission names."""
    total, seconds = preserve_estimate(plan)
    if budget_seconds is not None:
        require(seconds <= budget_seconds,
                'The preserving plan moves %d MiB and takes about %.0f s (%d MiB read and written at %d kB/s); '
                'the submission allows %.0f s. Raise the budget or preserve fewer regions.' % (
                    total >> 20, seconds, total >> 20, memory_layout.record()['fel_bytes_per_second'] // 1000,
                    budget_seconds))
    return total, seconds


def validate_uploads(plan):
    regions = preservation_regions(plan)
    require(plan['preserve_regions'] == regions, 'Preservation plan omits a linked DRAM range.')
    for address, source in plan['uploads']:
        size = Path(source).stat().st_size
        require(size > 0 and (any(low <= address and address + size <= low + count
                                 for low, count in regions) or
                             0x52000 <= address < address + size <= 0x52d80),
                'Upload is outside protected DRAM or launcher SRAM.')


def backup_dram(owner, regions, label='dram'):
    """Read bounded chunks before uploads and retain their hashes durably."""
    backups = []
    for address, size in regions:
        for offset in range(0, size, 4 * 1024 * 1024):
            count = min(4 * 1024 * 1024, size - offset)
            path = owner.evidence/f'{label}-before-{len(backups)}.bin'
            data = owner.read(address + offset, count, path)
            require(len(data) == count and path.stat().st_size == count, 'Incomplete DRAM backup.')
            with path.open('rb') as stream:
                os.fsync(stream.fileno())
            backups.append({'address': address + offset, 'bytes': count, 'file': str(path),
                            'sha256': hashlib.sha256(data).hexdigest()})
    return backups


def restore_dram(owner, backups, regions):
    """Validate every saved byte and extent before the first restoration write."""
    expected = [(a + o, min(4 * 1024 * 1024, n - o)) for a, n in regions
                for o in range(0, n, 4 * 1024 * 1024)]
    require([(b['address'], b['bytes']) for b in backups] == expected,
            'DRAM backup inventory omits or overlaps a protected range.')
    for item in backups:
        path = Path(item['file'])
        require(path.stat().st_size == item['bytes'] and sha(path) == item['sha256'], 'Saved DRAM changed.')
    for item in backups:
        owner.upload(item['address'], Path(item['file']), expected_sha256=item['sha256'])


# Upload verification by an on-board digest (docs/board-runner.md, "Verify uploads by digest"). The helper
# boot/a733/upload-digest.S runs in the launcher's SRAM reservation, which every plan that executes 0x52000 owns, before
# the launcher, request and report are uploaded there. Its request block starts DIGEST_PARAMS bytes after the helper and
# ends at the end of the reservation; the range count it accepts follows from that size.
LAUNCHER_SRAM = (0x52000, 0x52d80)
DIGEST_SOURCE = 'boot/a733/upload-digest.S'
DIGEST_PARAMS = 0x800
DIGEST_MAGIC, DIGEST_DONE = 0x31474455, 0x454e4f44
DIGEST_MAX_RANGES = (LAUNCHER_SRAM[1] - LAUNCHER_SRAM[0] - DIGEST_PARAMS - 16) // 40
DIGEST_STATUS = {0xe0000001: 'request magic differs', 0xe0000002: 'no SHA-256 instructions (ID_ISAR5.SHA2 is 0)',
                 0xe0000003: 'too many ranges', 0xe0000004: 'range address is not a multiple of 4'}
VERIFY_MODES = ('readback', 'digest')


class UploadFault(ValueError):
    """An upload whose on-board bytes differ from the host's: a transport fault, not an image result."""
    def __init__(self, message, detail):
        super().__init__(message)
        self.detail = detail


def build_upload_digest(out):
    """Assemble the digest helper at the launcher's address; return its flat binary."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    flags = ['--target=arm-none-eabi', '-march=armv8-a', '-marm']
    commands = [[str(CLANG), *flags, '-c', str(ROOT/DIGEST_SOURCE), '-o', str(out/'upload-digest.o')],
                [str(LLD), f'-Ttext={LAUNCHER_SRAM[0]:#x}', '-e', '_start', str(out/'upload-digest.o'),
                 '-o', str(out/'upload-digest.elf')],
                ['/usr/lib/llvm-21/bin/llvm-objcopy', '-O', 'binary', str(out/'upload-digest.elf'), str(out/'upload-digest.bin')]]
    with (out/'upload-digest.log').open('w') as log:
        for command in commands:
            subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
    binary = out/'upload-digest.bin'
    require(0 < binary.stat().st_size <= DIGEST_PARAMS, 'The digest helper overlaps its request block.')
    return binary


# boot/a733/rearm-stage2.S, the WDT0 arming replay of `--rearm-expiry stage2`, runs in the same reservation. Its two
# entry points are the gate's cold-path arming and stage 2's arm(); its result block follows the code.
REARM_SOURCE = 'boot/a733/rearm-stage2.S'
REARM_GATE, REARM_STAGE2, REARM_RESULT, REARM_RESULT_BYTES = 0x52000, 0x52100, 0x52400, 0x70
REARM_GATE_DONE = 0x45544147
REARM_STATUS = {1: 'armed', 0x11: 'watchdog state refused before any WDT0 write',
                0x12: 'mode still enabled after the disarm', 0x13: 'readback after the disarm differs; WDT0 left disarmed',
                0x14: 'final readback or 1 ms timing check failed; WDT0 holds 0x41'}


def build_rearm_stage2(out):
    """Assemble the arming replay at the launcher's address; return its flat binary."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    flags = ['--target=arm-none-eabi', '-march=armv8-a', '-marm']
    commands = [[str(CLANG), *flags, '-c', str(ROOT/REARM_SOURCE), '-o', str(out/'rearm-stage2.o')],
                [str(LLD), f'-Ttext={LAUNCHER_SRAM[0]:#x}', '-e', '_start', str(out/'rearm-stage2.o'),
                 '-o', str(out/'rearm-stage2.elf')],
                ['/usr/lib/llvm-21/bin/llvm-objcopy', '-O', 'binary', str(out/'rearm-stage2.elf'), str(out/'rearm-stage2.bin')]]
    with (out/'rearm-stage2.log').open('w') as log:
        for command in commands:
            subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
    binary = out/'rearm-stage2.bin'
    require(0 < binary.stat().st_size <= REARM_RESULT - LAUNCHER_SRAM[0], 'The arming replay overlaps its result block.')
    return binary


def rearm_results(data):
    """Decode the replay's result block (the layout in boot/a733/rearm-stage2.S)."""
    require(len(data) == REARM_RESULT_BYTES, 'The arming replay result block has the wrong size.')
    w = struct.unpack('<%dI' % (REARM_RESULT_BYTES // 4), data)
    return {'gate': {'mode_at_entry': w[0], 'mode': w[1] & 0xffff, 'configuration': w[2] & 0xffff,
                     'output': w[3] & 0xffff, 'done': w[4] == REARM_GATE_DONE},
            'stage2': {'status': w[8], 'status_text': REARM_STATUS.get(w[8], 'not run'),
                       'redirect': list(w[9:12]), 'gp2': w[12], 'state': [x & 0xffff for x in w[13:16]],
                       'mode_after_disarm': w[16] & 0xffff, 'output': w[17] & 0xffff, 'configuration': w[18] & 0xffff,
                       'mode_before_arm': w[19] & 0xffff, 'armed_counter': w[20] | w[21] << 32,
                       'final': [x & 0xffff for x in w[22:25]], 'final_counter': w[25] | w[26] << 32}}


def upload_verification(plan, mode):
    """Which uploads the digest helper verifies and which are read back, in plan order.

    The helper needs the launcher's SRAM reservation, so the digest path applies to a plan that executes 0x52000 and
    uploads into that reservation; it verifies the DRAM uploads whose address is a multiple of 4 and that no later upload
    overlaps. The uploads into the reservation are written after the helper has run and are read back, as are all uploads
    of any other plan or in readback mode."""
    require(mode in VERIFY_MODES, f'Unknown upload verification {mode!r}.')
    uploads = list(plan.get('uploads', []))
    inside = lambda address: LAUNCHER_SRAM[0] <= address < LAUNCHER_SRAM[1]
    result = {'mode': 'readback', 'digest': [], 'readback': uploads, 'reason': 'readback requested'}
    if mode == 'readback':
        return result
    if plan.get('launch') != ['exe', hex(LAUNCHER_SRAM[0])] or not any(inside(a) for a, _ in uploads):
        return dict(result, reason='the plan does not own the launcher SRAM')
    sizes = [Path(source).stat().st_size for _, source in uploads]
    digest = []
    for index, ((address, source), size) in enumerate(zip(uploads, sizes)):
        later = [(a, n) for (a, _), n in zip(uploads[index+1:], sizes[index+1:])]
        if (not inside(address) and address % 4 == 0 and size > 0 and
                not any(a < address + size and address < a + n for a, n in later)):
            digest.append((address, source))
    if not digest:
        return dict(result, reason='no upload qualifies for the digest')
    return {'mode': 'digest', 'digest': digest, 'readback': [u for u in uploads if u not in digest], 'reason': None}


def digest_request(ranges):
    """The request block for [(address, bytes), ...]: magic, count, status 0, ID_ISAR5 0, the ranges, zeroed digests."""
    require(0 < len(ranges) <= DIGEST_MAX_RANGES, 'Digest request range count is outside the request block.')
    return (struct.pack('<4I', DIGEST_MAGIC, len(ranges), 0, 0) + b''.join(struct.pack('<2I', a, n) for a, n in ranges) +
            bytes(32 * len(ranges)))


def digest_reply(request, reply):
    """(status, ID_ISAR5, [digest, ...]) from the block read back after the helper ran. Every byte the host wrote, other
    than the status, ID_ISAR5 and digest fields the helper fills, must read back unchanged."""
    count = struct.unpack_from('<I', request, 4)[0]
    require(len(reply) == len(request), 'Digest reply is the wrong size.')
    ranges = 16 + 8 * count
    if reply[:8] != request[:8] or reply[16:ranges] != request[16:ranges]:
        raise UploadFault('The digest request block read back differently; the helper result is not trusted.',
                          {'site': 'upload-digest-request', 'expected': request[:ranges].hex(), 'observed': reply[:ranges].hex()})
    status, isar5 = struct.unpack_from('<2I', reply, 8)
    return status, isar5, [reply[ranges + 32 * i:ranges + 32 * i + 32] for i in range(count)]


def write(path, data):
    Path(path).write_bytes(data)
    return Path(path)


def capture(owner, plan, args):
    if plan.get('format') == 'card-fel-recovery':
        return load('capture_card_fel_recovery', ROOT/'tools/card_recovery.py').capture(owner, plan)
    out = owner.evidence
    if plan['format'] == 'npu':
        finite = plan['finite']
        reports = [owner.read(address, size, out/(name+'.bin')) for name,address,size in
                   [('monitor',0x42000000,128),('platform',plan['geometry']['log'],16384),
                    ('receipt',plan['geometry']['receipt'],88)]]
        decoded = finite.validate_reports(*reports,plan)
        if plan['geometry'].get('stopped_capture'):
            finite.stopped.capture(owner.tx, finite.base, plan, out, owner.record, owner.journal, decoded)
        # Validated retirement permits restoration even after numerical mismatch.
        if preserving(args):
            backup = plan['dram_backup']
            require(sha(backup) == plan['dram_backup_sha256'], 'Saved NPU DRAM changed.')
            owner.upload(finite.DRAM[0], backup)
            owner.record['dram_restored'] = True
            owner.journal()
        return {'valid': decoded['status'] == 0, 'payload': decoded['log'].encode(), 'report': decoded}
    if plan['format']=='native-probe':
        probe=load('capture_native_probe',ROOT/'tools/board_probe.py')
        decoded=probe.receipt(owner.read(probe.RECEIPT,128,out/'probe-receipt.bin'),plan)
        payload=owner.read(plan['marker']['payload_address'],decoded['payload_bytes'],out/'probe-payload.bin') if decoded['payload_bytes'] else b''
        require(probe.fnv(payload)==decoded['payload_hash'],'Probe payload checksum differs.')
        return {'valid':decoded['status']==0,'payload':payload,'report':decoded}
    if plan['format'] == 'probe':
        data = owner.read(0x42000000, 16384, out/'return-report.bin')
        values = struct.unpack_from('<16Q', data)
        require(values[3] <= 16384-257, 'Invalid probe log length.')
        payload = data[256:256+values[3]]
        (out/'output.bin').write_bytes(payload)
        return {'valid': values[:3] == (0x534b4552, 5, 0), 'payload': payload,
                'report': {'magic': values[0], 'stage': values[1], 'status': values[2]}}
    records = plan['return_host']
    geo = plan['geometry']
    reads = [('return-report', geo['report_address'], geo['report_bytes']),
             ('output-record', geo['output_address'], geo['output_bytes'])]
    if 'gpu_receipt' in geo:
        gpu = geo['gpu_receipt']
        reads.append(('gpu-report', gpu['address'], gpu['bytes']))
    if 'thermal' in geo:
        reads.extend(records.thermal_capture.captures(geo['thermal']))
    if 'npu_stop' in geo:
        reads.append(('npu-stop', geo['npu_stop']['address'], geo['npu_stop']['bytes']))
    if 'cpu_rails' in geo:
        reads.append(('cpu-rails', geo['cpu_rails']['address'], geo['cpu_rails']['bytes']))
    for name, place in geo.get('cpu_clock', {}).items():
        reads.append(('cpu-clock-' + name.replace('_', '-'), place['address'], place['bytes']))
    for name, key in (('device-ranges-head', 'device_ranges_head'), ('return-walk', 'return_walk'), ('npu-guard', 'npu_guard'),
                      ('npu-register', 'npu_register'), ('npu-prepare', 'npu_prepare')):
        if key in geo:
            reads.append((name, geo[key]['address'], geo[key]['bytes']))
    if 'radio_result' in geo:
        reads.append(('radio-descriptor', geo['radio_result']['address'], geo['radio_result']['bytes']))
    # Preserve every returned object before decoding any of them. A malformed
    # application result must not hide the native retirement or GPU receipt.
    copied = {name: owner.read(address, size, out/(name + '.bin'))
              for name, address, size in reads}
    require(owner.record.get('normal_return') and not owner.record.get('dram_lost'),
            'DRAM restoration requires a verified normal return.')
    thermal_rows_error = None
    if 'thermal' in geo:
        # The rows are in ledger DRAM that the OS took at run time, so their address comes from the copied table head;
        # the OS sizes the table, and the runner checks only that it lies in DRAM below 4 GiB.
        try:
            name, address, size = records.thermal_capture.rows_capture(geo['thermal'], copied)
            copied[name] = owner.read(address, size, out/(name + '.bin'))
        except (ValueError, struct.error) as error:
            thermal_rows_error = str(error)
    # The published result record is in ledger DRAM that the OS took at admission; the fixed record names it.
    published_error = None
    try:
        location = records.host.published_location(copied['output-record'], plan['epoch'], plan['generation'])
        if location is not None:
            copied['result-record'] = owner.read(location[0], location[1], out/'result-record.bin')
    except (ValueError, struct.error) as error:
        published_error = str(error)
    if 'device-ranges-head' in copied:
        # The first page of the published list is in DRAM that the OS chose at run time, so its address comes from the copied head.
        head = struct.unpack('<Q', copied['device-ranges-head'])[0]
        if head:
            records.require_listable_head(head)   # a ValueError naming the head, as every runner requirement
            copied['device-ranges-page'] = owner.read(head, 4096, out/'device-ranges-page.bin')
    if hasattr(records, 'mandatory_return'):
        decoded = records.mandatory_return(copied, geo, plan['epoch'], plan['generation'],
                                           failure_return=bool(owner.record.get('failure_return')))
    else:
        require('npu_stop' not in geo, 'NPU retirement parser is missing.')
        decoded = records.decode_return_report(copied['return-report'], plan['epoch'])
    if hasattr(records, 'decode_published'):
        try:
            decoded.update(records.decode_published(copied, geo))
        except (ValueError, struct.error) as error:     # a malformed publication does not hide the native retirement
            decoded['device_ranges_error'] = str(error)
    owner.record['native_retirement_validated'] = True
    owner.journal()
    try:
        valid, payload = True, b''
        if 'npu_stop' in decoded:
            decoded['npu_capture_sha256'] = hashlib.sha256(copied['npu-stop']).hexdigest()
            try:
                decoded['npu_report'] = records.npu_capture.decode(
                    copied['npu-stop'], plan['epoch'], decoded['npu_stop'].get('generation', plan['generation']),
                    never_started=decoded['npu_stop']['finished'] == 2)
                valid = not (decoded['npu_report']['mismatches'] or decoded['npu_report']['refused'])
                decoded['npu_capture_status'] = 'decoded'
            except (ValueError, KeyError, struct.error) as error:
                valid = False
                decoded.update(npu_capture_status='malformed', npu_error=str(error))
        if 'radio_result' in geo and not any(copied['radio-descriptor']):
            # Every OS image links the radio owner, an optional service: a run whose application never opened it
            # publishes no radio result, and its descriptor stays all zero.
            decoded['radio_capture_status'] = 'not-started'
        elif 'radio_result' in geo:
            # The record is as long as its scan list: read it whole from where the descriptor says.
            decoded['radio_descriptor_sha256'] = hashlib.sha256(copied['radio-descriptor']).hexdigest()
            try:
                channel = load('radio_result_channel', ROOT/'tools/radio_result_channel.py')
                layout = memory_layout.record()
                ledger_records = tuple((low, min(high, RUNNER_DRAM[1]))
                                       for low, high in (layout['slot1_area'], layout['upper_area']))
                tree = args.host_tree if getattr(args, 'session_revision', None) else ROOT
                decoded['radio'], raw_radio = channel.read_record(
                    lambda address, size, name: owner.read(address, size, out/(name + '.bin')),
                    copied['radio-descriptor'], records.RAM, ledger_ranges=ledger_records,
                    radio=load('capture_radio_decoder', tree/'tools/radio_result.py'),
                    entropy=load('capture_entropy_decoder', tree/'tools/ce_probe_result.py'))
                decoded['radio_capture_sha256'] = hashlib.sha256(raw_radio).hexdigest()
                decoded['radio_capture_status'] = 'decoded'
            except (ValueError, KeyError, struct.error) as error:
                valid = False
                decoded.update(radio_capture_status='malformed', radio_error=str(error))
        if 'cpu_rails' in geo:
            decoded['cpu_rail_capture_sha256'] = hashlib.sha256(copied['cpu-rails']).hexdigest()
            try:
                decoded['cpu_rails'] = records.decode_rails(copied['cpu-rails'])
            except (ValueError, KeyError, struct.error) as error:
                valid = False
                decoded['cpu_rail_error'] = str(error)
        if 'cpu_clock' in geo:
            try:
                decoded['cpu_clock'] = records.decode_clock(*(copied['cpu-clock-' + name.replace('_', '-')]
                                                              for name in ('record', 'dsu_mhz', 'pattern_bits', 'parked_max_us')))
            except (ValueError, KeyError, struct.error) as error:
                valid = False
                decoded['cpu_clock_error'] = str(error)
        decoded['output_capture_sha256'] = hashlib.sha256(copied['output-record']).hexdigest()
        try:
            application = (load('capture_application_layout', args.host_tree/'apps/os/host.py')
                           if getattr(args, 'session_revision', None) else records.host)
            if owner.record.get('failure_return'):
                # The image returned after its first failure. The record is
                # the failure result, never an application result.
                valid = False
                try:
                    decoded['failure'], payload = application.decode_failure(
                        copied['output-record'], plan['epoch'], plan['generation'])
                    decoded['output_capture_status'] = 'failure'
                except (ValueError, KeyError, struct.error) as error:
                    decoded.update(output_capture_status='failure-record-absent', output_error=str(error))
            else:
                require('result-record' in copied, published_error or 'The fixed result record publishes no record.')
                payload = application.decode_result(copied['result-record'], plan['epoch'], plan['generation'])
                decoded['output_capture_status'] = 'decoded'
        except (ValueError, KeyError, struct.error) as error:
            valid = False
            decoded.update(output_capture_status='malformed', output_error=str(error))
        if 'gpu_receipt' in geo:
            decoded['gpu_capture_sha256'] = hashlib.sha256(copied['gpu-report']).hexdigest()
            try:
                decoded['gpu'] = records.gpu_capture.decode_captured(copied['gpu-report'], geo['gpu_receipt'],
                    plan['epoch'], plan['generation'],
                    failure_return=bool(owner.record.get('failure_return') and decoded.get('failure')))
                require(args.kind != 'gpu-return' or decoded['gpu'].get('gpu_bisect') or
                        decoded['gpu'].get('completed_gpu_work'),
                        'GPU kind requires completed GPU work or an image-bound diagnostic receipt.')
                decoded['gpu_capture_status'] = 'decoded'
            except (ValueError, KeyError, struct.error) as error:
                valid = False
                decoded.update(gpu_capture_status='malformed', gpu_error=str(error))
        if 'thermal' in geo:
            decoded['thermal_capture_sha256'] = {name: hashlib.sha256(raw).hexdigest()
                                                 for name, raw in copied.items() if name.startswith(('thermal-', 'owner-wakes-'))}
            try:
                decoded['thermal'] = records.thermal_capture.decode(geo['thermal'], copied,
                                                                    plan['epoch'], plan['generation'])
                decoded['thermal_capture_status'] = 'decoded'
                if decoded['thermal'].get('classification') != 'complete':
                    valid = False
                    decoded['thermal_error'] = 'Thermal window is '+str(decoded['thermal'].get('classification'))
            except (ValueError, KeyError, struct.error) as error:
                valid = False
                decoded.update(thermal_capture_status='malformed', thermal_error=thermal_rows_error or str(error))
        else:
            decoded['thermal_capture_status'] = 'absent'
        return {'valid': valid, 'payload': payload, 'report': decoded}
    finally:
        require(plan['preserve_regions'] == preservation_regions(plan),
                'Preservation plan changed after launch.')
        if preserving(args):
            restore_dram(owner, plan['dram_backups'], plan['preserve_regions'])
            owner.record.update(dram_restored=True, dram_dirty=False)
            owner.journal()





def rail_result(values, log):
    dev = load("board_rail_result", ROOT/"tools/board_state.py")
    result = dev.helper_report({"complete": True, "transport_failed": False, "mode": "kernel",
        "result": dict(zip(("magic","stage","status"), values[:3]))}, log)
    require(result["complete"], "Rail helper refused or did not complete normally: "+result.get("reason", ""))
    return dict(result, boot_clock_domains=3, already_normalized=not result["written"])


class RailRestoreRefused(ValueError):
    """The post-ROM rail helper refused or did not complete, and the rails are not shown to be at the restore target."""

    def __init__(self, message, record):
        super().__init__(message)
        self.record = record


def rail_log_facts(log):
    """The supplies and clock rows the helper printed from its own readbacks: {'supply': {...}, 'rows': {...}}."""
    supply = re.findall(r'^SUPPLY (.+)$', log, re.M)
    fields = dict(x.split('=') for x in supply[0].split()) if len(supply) == 1 else {}
    return {'supply': {k: int(v, 0) for k, v in fields.items()}, 'refused': re.findall(r'^REFUSED (.+)$', log, re.M),
            'operations': len(re.findall(r'^VOLT ', log, re.M))}


def post_rail_outcome(values, log):
    """The pinned rail helper after a return: both CPU rails at 800 mV, lowered or already there (the helper writes
    no rail already at 800 mV); otherwise RailRestoreRefused with the helper's facts."""
    try:
        return dict(rail_result(values, log), outcome='restored')
    except ValueError as error:
        raise RailRestoreRefused(str(error), {'outcome': 'refused', 'reason': str(error), 'facts': rail_log_facts(log)})


