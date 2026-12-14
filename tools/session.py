#!/usr/bin/env python3
"""Build and check the typed board session of a SunstoneOS image, with no device access and no old queue entry.

    session.py build IMAGE --out DIR [--npu BOUNDS] [--large REGIONS] [--input FILE ...] [--output BYTES ...]
                             [--run-us N] [--return-reserve-us N] [--result-bytes N] [--device NAME ...] [--clock-grant]
                             [--decoder FILE] [--device-profile usb-host|usb-camera|usb-serial|radio-scan|audio-i2s] [--lifetime-seconds N]
    session.py check DIR_OR_SESSION [--image IMAGE] [--admit [--lifetime returning|resident]] [--json]

build writes the complete session of IMAGE to DIR/template/session.bin, the input files to DIR/template/input-N.bin, and DIR/session.json, which
records what each field came from. The template is what `board.py submit --template DIR/template` takes; the runner draws a fresh epoch,
generation and lease and re-derives the live thermal fields when it launches; it keeps the run description. --decoder copies the application's
decoder (for example the one apps/npu-graphs/host.py writes) to DIR/decoder.py, the file that `board.py submit --decoder` takes. Every field is
read from the command line, the image or tools/session-facts.json:

  image identity                    the image's build ID (tools/check-a733-smp.py), in the board prefix and the session header
  run description                   the inputs (--input FILE, repeated), the outputs (--output BYTES, repeated), --run-us, --return-reserve-us
                                    and --result-bytes, the most bytes ss_finish publishes (docs/designs/application-manifest-removal.md,
                                    "The harness separates from the application"). The host places each input and output
                                    (apps/os/host.py run_description); without the options run_us is 0, the return reserve 5 s
                                    and the result 48 bytes
  large regions                     --large REGIONS, a JSON list of the regions the card loader fills or the memory it hands over
                                    (tools/sunstone_abi.py large_records); the application names each by its place in the list
  devices, flags, workload          --device NAME for each class to grant, each granted when the session can grant it: the GPU, when the
                                    image links the GPU service. It has no session record, so the bit and the image's service are the whole
                                    grant. --device-profile radio-scan selects the passive scan producer and its pinned sources.
                                    A USB host class (usb-storage, usb-keyboard, usb-mouse, usb-serial, usb-camera) is granted when
                                    the image links the USB host service and the class's entry point, and puts the usb-host board
                                    facts (tools/session-facts.json) over the control or NPU records; --device-profile usb-host,
                                    usb-camera or usb-serial names the same. audio-i2s outside the fixture profile needs
                                    --capture-samples. Other classes need facts
                                    this file does not pin (see DEVICE_FACTS); an optional one is left out
                                    and named in session.json, a required one is an error that names what is missing.
                                    --device-profile audio-i2s uses the I2S capture fixture's linked DMA0 profile. The session
                                    requests a live Secure EL3 handoff from this boot. It carries no external DMA0 authority
  which service records             the thermal record always; the CPU clock grant only with --clock-grant (and --perf); the NPU service
                                    with --npu, which an application that uses the NPU needs (its image links an NPU entry point,
                                    NPU_ENTRY_POINTS in tools/sunstone_abi.py; the NPU is a service, not a device bit); the I2S
                                    owner's with audio-i2s. No DMA record: the OS owns DMA0 and runs the RAM-copy
                                    service in every session (apps/os/dma-open.c)
  NPU bounds                        --npu BOUNDS, a JSON object (npu_bounds): slots, in_flight, graphs, links, graph_bytes,
                                    tensor_bytes, sequences, observe and graph_input. Admission reserves the NPU's memory for them;
                                    ss_npu_queue_open asks for a depth and sequences within them
                                    (docs/designs/application-manifest-removal.md, stage 6)
  NPU pool request                  --npu-pool BASE:BYTES (default 0:0: the allocator chooses)
  session lifetime                  --lifetime-seconds N, or the lifetime tools/session_lifetime.py derives from the run description's
                                    run_us and return reserve; the OS admission refuses a lifetime those deadlines do not fit
  board and evidence facts          tools/session-facts.json: the board prefix, thermal and grant records and the NPU authority words of
                                    the profile the image needs ("npu" for an application that uses the NPU, "usb-host" for a USB
                                    host device profile, else "control"); a profile with a base takes the base's records and replaces
                                    the fields it names
  passive radio scan               --device-profile radio-scan requires the radio declaration and linked scan service. The existing
                                    runner producer supplies the profile and four verified firmware uploads. session.json records
                                    their addresses, sizes and hashes; no association input is read

A field that none of these determines is an error that names it; nothing is guessed. The encoder and decoder are apps/os/host.py, the code the
runner (tools/board_images.py), the producer (apps/os/prepare.py) and the host admission use. check decodes a session with that decoder and
prints its fields; with --image it also compares them with the image, and with --admit it runs the image's own EL3 admission on the session
(tools/host_admission.py) and prints the verdict.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import secrets
import shutil
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
FACTS = ROOT / 'tools/session-facts.json'
SCHEMA = 'sunstone-session-v1'


class SessionError(ValueError):
    """A field of the session cannot be determined or does not hold; the message names it."""


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def records():
    """apps/os/host.py: the session encoder and decoder that the runner, the producer and the host admission share."""
    return load('session_tool_records', ROOT / 'apps/os/host.py')


# struct a733_board_session (include/a733_board_application.h), os_session's thermal tail (apps/os/os.h), a733_cpu_clock_grant_record
# (include/a733_cpu_clock.h) and os_npu_session (apps/os/npu-session.h), little endian, as (name, struct format).
PREFIX = [('magic', 'Q'), ('version', 'Q'), ('bytes', 'Q'), ('epoch', 'Q'), ('generation', 'Q'), ('lease', 'Q'),
          ('image', '32s'), ('qualification', '32s'), ('minimum_reload_us', 'Q'), ('maximum_recovery_us', 'Q'), ('guard_us', 'Q'),
          ('reset_by_us', 'Q'), ('rtc_control', 'I'), ('rtc_divider', 'I'), ('rtc_source', 'I'), ('lifetime_seconds', 'I'),
          ('deadline_us', 'Q'), ('reload_before_ticks', 'Q'), ('reload_after_ticks', 'Q'), ('topology', 'Q'), ('cold_master', 'Q'),
          ('memory_authority', 'Q'), ('recovery_authority', 'Q'), ('wiring', '32s'), ('memory', '32s'), ('recovery', '32s'),
          ('sid_authority', 'Q'), ('sid_evidence', '32s'), ('radio_profile_address', 'Q'), ('radio_profile_bytes', 'Q'),
          ('radio_profile_digest', '32s'), ('workload', 'I'), ('usb_topology', 'I'), ('latch_identity', 'Q'), ('latch_owner', 'Q'),
          ('latch_known_mask', 'I'), ('latch_value', 'I'), ('latch_m_identity', 'Q'), ('latch_m_owner', 'Q'),
          ('latch_m_known_mask', 'I'), ('latch_m_value', 'I'), ('pmic_owner', 'Q'), ('usb0_owner', 'Q'), ('typec_owner', 'Q'),
          ('usb2_owner', 'Q'), ('fabric', '3I'), ('fabric_hz', '3I'), ('usb_supply_uv', '5I'), ('usb0_cold_reference', 'I'),
          ('usb2_revision', 'I'), ('pck_client', 'I'), ('source_min_mv', 'I'), ('source_max_mv', 'I'), ('source_ma', 'I'),
          ('zero_threshold_max_mv', 'I'), ('fusb_device_id', 'I'), ('pmic_pins', '6s'), ('typec_pins', '12s'), ('reserved', '6s'),
          ('_pad', '4x')]
THERMAL = [('magic', 'Q'), ('version', 'Q'), ('bytes', 'Q'), ('thermal_owner', 'Q'), ('thermal_authority', 'Q'),
           ('thermal_initial', '32s'), ('thermal_electrical', '32s'), ('thermal_clocks', '32s'), ('thermal_supervision', '32s'),
           ('apb1', 'I'), ('apb1_hz', 'I'), ('configure_adc_clock', 'B'), ('alarm_mask', 'B'), ('critical_mask', 'B'),
           ('reserved0', 'B'), ('limits', '15H'), ('reserved', '2s'), ('cpu_critical_millicelsius', 'I')]
GRANT = [('magic', 'Q'), ('version', 'Q'), ('bytes', 'Q'), ('owner', 'Q'), ('epoch', 'Q'), ('generation', 'Q'), ('clusters', 'I'),
         ('max_mhz', '2I'), ('unused', 'I'), ('perf', 'I'), ('reserved', '28s')]
# The NPU record's two identity words and five digests are reserved and written as zero (apps/os/npu-session.h).
NPU = [('magic', 'Q'), ('version', 'Q'), ('bytes', 'Q'), ('owner', 'Q'), ('_reserved_identities', '16x'),
       ('pck_client', 'I'), ('flags', 'I'), ('sequences', 'I'), ('graph_region', 'I'), ('pool_base', 'Q'), ('pool_bytes', 'Q'),
       ('_reserved_digests', '160x'),
       ('slots', 'I'), ('in_flight', 'I'), ('graphs', 'I'), ('links', 'I'), ('graph_bytes', 'I'), ('tensor_bytes', 'I')]
AUDIO = [('magic', 'Q'), ('version', 'Q'), ('bytes', 'Q'), ('evidence', '32s'),
         ('fabric', '3I'), ('rate_hz', '3I'), ('expected_cpu', 'I'), ('expected_mcu', 'I'),
         ('desired_cpu', 'I'), ('desired_mcu', 'I'), ('route_change_mask', 'I'), ('_pad0', '4x'),
         ('owner', 'Q'), ('handoff', 'Q'), ('deadline_us', 'Q'), ('dma_cold', 'I'), ('_pad1', '4x'),
         ('controller', 'Q'), ('dma_evidence', 'Q'), ('established', 'I'), ('owned_channels', 'H'),
         ('service_channels', 'H'), ('audio_cold', 'I'), ('capture_samples', 'I'),
         ('inherited', '9s'), ('reserved', '7s')]
LAYOUTS = {'prefix': (PREFIX, 592), 'thermal': (THERMAL, 216), 'cpu_grant': (GRANT, 96), 'npu': (NPU, 264),
           'audio': (AUDIO, 184)}
AUDIO_RETURN_MAGIC = 0x31524f4944554153  # OS_AUDIO_RETURN_MAGIC (apps/os/audio-return.h)
SESSION_MAGIC, SESSION_VERSION = 0x4153373342535332, 2          # the board prefix (apps/board/prepare.py SESSION_MAGIC)
GRANT_MAGIC = 0x4153373343505531                                # A733_CPU_CLOCK_GRANT_MAGIC
OS_MAGIC = 0x415337334f534131                                   # the thermal record's magic (A733_OS_SESSION_MAGIC)
# What each record takes from the image or the build rather than from the facts file.
DERIVED = {'prefix': {'magic', 'version', 'bytes', 'epoch', 'generation', 'lease', 'image', 'lifetime_seconds', '_pad'},
           'thermal': {'magic', 'version', 'bytes'},
           'cpu_grant': {'magic', 'version', 'bytes', 'epoch', 'generation', 'clusters', 'max_mhz', 'unused', 'perf', 'reserved'},
           'npu': {'magic', 'version', 'bytes', 'flags', 'sequences', 'graph_region', 'pool_base', 'pool_bytes',
                   'slots', 'in_flight', 'graphs', 'links', 'graph_bytes', 'tensor_bytes'}}
# The audio record outside the fixture profile: everything but the owner and the inherited pins (build_session).
DERIVED['audio'] = {name for name, _ in AUDIO if not name.startswith('_')} - {'owner', 'inherited'}
NPU_BOUNDS = ('slots', 'in_flight', 'graphs', 'links', 'graph_bytes', 'tensor_bytes')
REVIEWED = ROOT / 'tools/cpu-reviewed-points.json'
# Device classes a session can grant, and the symbol that shows the image links the service behind each. The GPU, G2D and video
# decoder have no session extent; the decoder (apps/os/host.py) and the EL3 admission (apps/os/session.c) check only the bit, the
# workload word of the board prefix (2 for a session without USB storage, which the control profile carries) and, in the image, that
# the service is linked.
GRANTABLE = {'gpu': 'os_gpu_queue_start_entry', 'usb-device': 'board_usb0_task', 'g2d': 'os_g2d_start',
             'video-decode': 'os_video_decode_start', 'video-encode': 'os_video_encode_start',
             'bluetooth': 'os_bluetooth_start',
             # Card writes within the bounds that are the session's first input (apps/os/sd_owner.c write_granted); the
             # runner admits them with the coordinator's approval record (tools/storage_bounds.py).
             'card-write': 'os_card_write_session_gate'}
DEVICE_PROFILES = {
    'usb-host': ('usb-keyboard', ('os_usb_service_init', 'os_usb_quiesce_start')),
    'usb-camera': ('usb-camera', ('os_usb_service_init', 'os_usb_quiesce_start', 'ss_usb_camera_acquire')),
    'usb-serial': ('usb-serial', ('os_usb_service_init', 'os_usb_quiesce_start', 'ss_usb_serial_identity')),
    'radio-scan': ('radio', ('os_radio_start', 'os_radio_result_descriptor')),
    'audio-i2s': ('audio-i2s', ('os_audio_return_profile', 'os_audio_return_prepare', 'os_audio_return_restore',
                              'os_audio_return_pin_profile')),
}
# The radio owner owns the AIC8800 module for each of its clients: the radio-scan profile serves the Wi-Fi station (the radio
# device) or, without it, the Bluetooth controller alone (the bluetooth device), with the station off. A profile whose
# selection is listed here may be chosen by any of these devices instead of its own.
PROFILE_ALTERNATIVES = {
    'radio-scan': ('bluetooth',),
}
# The USB host classes, each served by the USB host service and, for some, a class entry point. A session that grants any
# of them takes the usb-host board facts (tools/session-facts.json profiles_comment['usb-host']) over its control or NPU
# records, and workload 0 (apps/os/session.c), with or without a USB device profile; a USB profile only names one class.
USB_HOST_SERVICE = ('os_usb_service_init', 'os_usb_quiesce_start')
USB_HOST_CLASSES = {'usb-storage': ('ss_storage_read',), 'usb-keyboard': (), 'usb-mouse': (),
                    'usb-serial': ('ss_usb_serial_identity',), 'usb-camera': ('ss_usb_camera_acquire',)}
# The I2S capture service every OS image links (apps/os/capture.c); outside the returning fixture's profile a session grants
# audio-i2s with an AUDIO record that tools/session-facts.json and --capture-samples complete (describe, build_session).
CAPTURE_SERVICE = 'os_capture_start'
RADIO_SCAN_SOURCES = ('tools/radio_scan_prepare.py', 'docs/designs/radio-vendor-power-sequence.md')
# What the other classes need and the facts file does not pin: a grant of any of them is refused or left out.
DEVICE_FACTS = {'audio-i2s': 'a capture length (--capture-samples) unless the session selects --device-profile audio-i2s',
                'audio-headset': 'nothing: the headset library is retired; a headset is a Hands-Free peer of --device bluetooth',
                'radio': 'an explicit scan-only profile or association admission'}


def devices_for(devices, symbols, names, device_profile=None):
    """The granted bits for the classes named in devices and the symbols of the image.

    names maps each class to its bit (tools/sunstone_abi.py DEVICES). A named class is granted when the facts allow it and the
    image links its service; otherwise the name is an error that says what is missing."""
    selected = DEVICE_PROFILES.get(device_profile)
    if device_profile is not None and selected is None:
        raise SessionError('device profile: unsupported selection %s' % device_profile)
    choices = (selected[0], *PROFILE_ALTERNATIVES.get(device_profile, ())) if selected else ()
    if selected and not set(choices) & set(devices):
        raise SessionError('device profile: %s requires --device %s' % (device_profile, ' or '.join(choices)))
    if 'bluetooth' in devices and device_profile != 'radio-scan':
        raise SessionError('devices: bluetooth runs on the radio owner, whose profile --device-profile radio-scan supplies')
    granted = 0
    for name in sorted(set(devices)):
        required_symbols = (selected[1] if selected and name == selected[0] else (GRANTABLE[name],) if name in GRANTABLE else
                            (CAPTURE_SERVICE,) if name == 'audio-i2s' else
                            (*USB_HOST_SERVICE, *USB_HOST_CLASSES[name]) if name in USB_HOST_CLASSES else ())
        if selected and name in choices[1:] and selected[0] not in devices:
            required_symbols = (*required_symbols, *selected[1])
        missing = [symbol for symbol in required_symbols if symbol not in symbols]
        if required_symbols and not missing:
            granted |= names[name]
            continue
        reason = ('the image links no %s service (symbol %s)' % (name, ', '.join(missing)) if required_symbols
                  else 'tools/session-facts.json pins no facts for %s' % DEVICE_FACTS.get(name, 'it'))
        raise SessionError('devices: %s cannot be granted: %s' % (name, reason))
    return granted




def quiesce_actors(plan):
    """Owner names required by the session records, granted devices and card inputs.

    This is an inventory, not launch admission. A synthetic plan can cover an
    OS grant whose hardware facts the session builder cannot yet supply.
    """
    tool = load('session_quiesce_abi', ROOT / 'tools/sunstone_abi.py')
    grants = {row[0] for row in tool.os_service_rows('OS_GRANT_ROWS')}
    by_record = {extent.removeprefix('SS_EXTENT_').lower(): grant
                 for grant, extent, *_ in tool.os_service_rows('OS_RECORD_ROWS')}
    by_record.update({name.lower(): name for name in grants})
    # STATION names the radio owner's Wi-Fi station (apps/os/os-services.h): no task of its own, the radio owner quiesces it.
    if 'STATION' in grants:
        by_record['station'] = 'RADIO'
    # No terminal or USB0 owner: the stop parks the cores itself, and USB0 serves until the stop's reset (apps/os/cpu-return.c).
    actors = {'THERMAL_OWNER', 'PMIC_OWNER'}
    # The RAM-copy service on the DMA0 the OS owns runs in every session but the returning I2S fixture's (os_dma_owned).
    if plan.get('device_profile') != 'audio-i2s':
        actors.add('DMA')
    for record in plan.get('services', ()):
        if record == 'thermal':
            continue
        if record not in by_record:
            raise SessionError('quiesce: no service grant for record %s' % record)
        if by_record[record] != 'USB0':
            actors.add(by_record[record])
    # The retired headset device (bit 3) has no owner; the session decode refuses it (apps/os/host.py).
    # card-write grants the SD owner's write path (apps/os/sd_owner.c), whose quiesce is STORAGE's.
    device_owners = {'audio-i2s': 'AUDIO', 'audio-headset': None, 'usb-device': None, 'card-write': 'STORAGE'}
    devices = plan.get('devices', 0)
    known_devices = 0
    for bit in tool.DEVICES.values():
        known_devices |= bit
    if devices & ~known_devices:
        raise SessionError('quiesce: unknown granted device bits %#x' % (devices & ~known_devices))
    for name, bit in tool.DEVICES.items():
        if not devices & bit:
            continue
        owner = device_owners.get(name, 'USB' if name.startswith('usb-') else name.upper().replace('-', '_'))
        if owner:
            actors.add(owner)
    workload = plan.get('workload', plan.get('prefix', {}).get('workload', 2))
    if workload in (0, 1, 4):
        actors.add('USB')
    # The radio owner runs for either client of the module, the Wi-Fi station (radio) or the Bluetooth controller.
    if workload in (1, 3) or devices & tool.DEVICES['bluetooth']:
        actors.add('RADIO')
    if (plan.get('storage') or {'os_sd_owner_task', 'os_sd_quiesce_register'} & set(plan.get('symbols', {})) or
            any(row.get('source_bytes', 0) for row in plan.get('large', ()))):
        actors.add('STORAGE')
    return sorted(actors)


def width(fmt):
    return struct.calcsize('<' + fmt)


for _name, (_layout, _size) in LAYOUTS.items():
    assert sum(width(f) for _, f in _layout) == _size, _name


def offset(kind, name):
    """The byte offset of field NAME in record KIND, from its layout above."""
    at = 0
    for field, fmt in LAYOUTS[kind][0]:
        if field == name:
            return at
        at += width(fmt)
    raise KeyError('%s has no field %s' % (kind, name))


def count(fmt):
    return int(fmt[:-1]) if fmt[:-1].isdigit() and fmt[-1] != 's' and fmt[-1] != 'x' else 1


def pack(kind, values):
    """The bytes of one record from a dictionary of named values; a missing or unexpected name is an error naming it."""
    layout, size = LAYOUTS[kind]
    names = {name for name, fmt in layout if not name.startswith('_')}
    for name in sorted(names - set(values)):
        raise SessionError('%s field %s is not determined: no source gives it a value' % (kind, name))
    for name in sorted(set(values) - names):
        raise SessionError('%s has no field %s' % (kind, name))
    out = bytearray()
    for name, fmt in layout:
        if name.startswith('_'):
            out += bytes(width(fmt))
            continue
        value = values[name]
        if fmt[-1] == 's':
            data = bytes.fromhex(value) if isinstance(value, str) else bytes(value)
            if len(data) != width(fmt):
                raise SessionError('%s field %s is %d bytes, not %d' % (kind, name, len(data), width(fmt)))
            out += data
        else:
            items = value if isinstance(value, (list, tuple)) else [value]
            if len(items) != count(fmt):
                raise SessionError('%s field %s takes %d values' % (kind, name, count(fmt)))
            try:
                out += struct.pack('<%d%s' % (count(fmt), fmt[-1]), *items)
            except struct.error as error:
                raise SessionError('%s field %s: %s' % (kind, name, error)) from None
    assert len(out) == size
    return bytes(out)


def unpack(kind, raw):
    """The named values of one record; byte fields as hex strings, arrays as lists."""
    layout, size = LAYOUTS[kind]
    if len(raw) != size:
        raise SessionError('%s record is %d bytes, not %d' % (kind, len(raw), size))
    result, at = {}, 0
    for name, fmt in layout:
        n = width(fmt)
        if not name.startswith('_'):
            if fmt[-1] == 's':
                result[name] = bytes(raw[at:at + n]).hex()
            else:
                values = struct.unpack_from('<%d%s' % (count(fmt), fmt[-1]), raw, at)
                result[name] = list(values) if count(fmt) > 1 else values[0]
        at += n
    return result


def facts(path=FACTS):
    """tools/session-facts.json: {'profiles': {name: {record: {field: value}}}}, each record holding exactly the fields not derived."""
    data = json.loads(Path(path).read_text())
    if data.get('schema') != 'sunstone-session-facts-v1':
        raise SessionError('%s is not a session facts file' % path)
    return data


def resolved_profile(data, name):
    """A profile's records; a profile with a base takes the base's records and replaces the fields it names."""
    profiles = data['profiles']
    profile = profiles.get(name)
    if profile is None:
        raise SessionError('profile: tools/session-facts.json has no profile %s' % name)
    if 'base' not in profile:
        return profile
    base = profiles.get(profile['base'])
    if base is None or 'base' in base:
        raise SessionError('profile: %s names base %s, which is not a profile without a base' % (name, profile['base']))
    kinds = (set(base) | set(profile)) - {'base'}
    return {kind: {**base.get(kind, {}), **profile.get(kind, {})} for kind in kinds}


def layered_profile(data, name):
    """A profile's records; BASE+OVERLAY takes BASE's records under the fields OVERLAY itself names (not its base's)."""
    if '+' not in name:
        return resolved_profile(data, name)
    base, overlay = name.split('+', 1)
    records, own = resolved_profile(data, base), data['profiles'].get(overlay)
    if own is None:
        raise SessionError('profile: tools/session-facts.json has no profile %s' % overlay)
    kinds = (set(records) | set(own)) - {'base'}
    return {kind: {**records.get(kind, {}), **own.get(kind, {})} for kind in kinds}


def profile_values(profile, kind, derived):
    """The full value dictionary of a record: the profile's facts and the derived fields, refusing an overlap."""
    given = dict(profile.get(kind, {}))
    clash = set(given) & set(derived)
    if clash:
        raise SessionError('%s fields %s are derived from the image, not facts' % (kind, ', '.join(sorted(clash))))
    return {**given, **derived}


def read_symbols(image):
    """{name: (address, size)} of the defined symbols and an ELF reader for their file bytes."""
    from elftools.elf.elffile import ELFFile
    elf = ELFFile(open(image, 'rb'))
    table = elf.get_section_by_name('.symtab')
    if table is None:
        raise SessionError('%s has no symbol table' % image)
    return {s.name: (int(s['st_value']), int(s['st_size'])) for s in table.iter_symbols() if s['st_shndx'] != 'SHN_UNDEF'}, elf


def symbol_bytes(elf, symbols, name):
    address, size = symbols[name]
    for segment in elf.iter_segments():
        if segment['p_type'] == 'PT_LOAD' and segment['p_vaddr'] <= address and address + size <= segment['p_vaddr'] + segment['p_filesz']:
            offset = address - segment['p_vaddr']
            return segment.data()[offset:offset + size]
    raise SessionError('symbol %s has no bytes in the image file' % name)


def npu_bounds(source):
    """The session's NPU bounds from SOURCE, a JSON file or a dictionary (docs/designs/application-manifest-removal.md, stage 6).

    slots, in_flight and graphs are at least 1; links, graph_bytes, tensor_bytes and sequences default to 0. sequences are the
    joined sequences the application may register; they run on the ring, so they need in_flight above 1. observe (default false)
    sets OS_NPU_OBSERVE. graph_input names the run-description input (0 is the first --input) that holds the compiled graphs
    behind an index (apps/os/npu-graph-index.h); the record's graph_region is its number plus one, since the grant lists the
    run's inputs first. Returns the record's words: the six bounds, sequences, flags and graph_region."""
    raw = json.loads(Path(source).read_text()) if not isinstance(source, dict) else dict(source)
    extra = set(raw) - set(NPU_BOUNDS) - {'sequences', 'observe', 'graph_input'}
    if extra:
        raise SessionError('npu bounds: unknown keys %s' % sorted(extra))
    values = {k: raw.get(k, 0) for k in NPU_BOUNDS + ('sequences',)}
    if not all(type(v) is int and 0 <= v < 1 << 32 for v in values.values()):
        raise SessionError('npu bounds: every count is an integer below 2^32')
    if not (values['slots'] and values['in_flight'] and values['graphs']):
        raise SessionError('npu bounds: slots, in_flight and graphs are at least 1')
    if values['sequences'] and values['in_flight'] < 2:
        raise SessionError('npu bounds: sequences run on the ring, which needs in_flight above 1')
    if raw.get('observe', False) not in (True, False):
        raise SessionError('npu bounds: observe is true or false')
    graph_region = 0
    if 'graph_input' in raw:
        if type(raw['graph_input']) is not int or raw['graph_input'] < 0:
            raise SessionError('npu bounds: graph_input is the number of a run-description input')
        if values['graphs'] != values['slots']:
            raise SessionError('npu bounds: graphs taken from graph_input fill one slot each, so graphs equals slots')
        graph_region = raw['graph_input'] + 1
    return {**values, 'flags': 1 if raw.get('observe', False) else 0, 'graph_region': graph_region}


def describe(image, npu=None, host=None, clock_grant=False, perf=None, device_profile=None, devices=(), large=None,
             capture_samples=None):
    """Everything about IMAGE that the session depends on, or a SessionError naming the field that cannot be determined."""
    host = host or records()
    image = Path(image)
    info = host.image_info(image)
    if info['application'] is None:
        raise SessionError('image: %s has no application, so it is not a typed-session OS image' % image)
    symbols, elf = read_symbols(image)
    if 'ss_result_record' not in symbols or 'os_cpu_return_watchdog' not in symbols:
        raise SessionError('image: %s is not a returning OS image (no ss_result_record or os_cpu_return_watchdog)' % image)
    names = host.abi.DEVICES
    unknown = [name for name in devices if name not in names]
    if unknown:
        raise SessionError('devices: unknown class %s (tools/sunstone_abi.py DEVICES)' % ', '.join(unknown))
    granted = devices_for(devices, symbols, names, device_profile)
    plan = {'image': str(image), 'application': info['application'], 'devices': granted,
            'flags': host.BIND_SID, 'services': ['thermal'], 'symbols': symbols, 'elf': elf}
    if large is not None:
        items = json.loads(Path(large).read_text()) if not isinstance(large, list) else large
        try:
            plan['large_records'] = host.abi.large_records(items)
        except (KeyError, TypeError, ValueError) as error:
            raise SessionError('large regions: %s' % error) from None
        plan['large'] = items
    if clock_grant or perf:
        # A CPU clock grant is written only on request: the harness decides it. The maxima are the reviewed points; the
        # runner's approval policy sees the record.
        plan['services'].append('cpu_grant')
        plan['perf'] = {'high': 1, 'low': 2}[perf] if perf else 0
    if info['npu'] != (npu is not None):
        raise SessionError('npu: the application of %s %s the NPU (%s), and the session %s NPU bounds (--npu)' % (
            image, 'uses' if info['npu'] else 'does not use', ' or '.join(host.abi.NPU_ENTRY_POINTS),
            'states no' if npu is None else 'states'))
    if npu is not None:
        plan['services'].append('npu')
        plan['npu'] = npu_bounds(npu)
        plan['npu_from'] = str(npu) if not isinstance(npu, dict) else 'given'
    plan['usb_host'] = any(granted & names[name] for name in USB_HOST_CLASSES)
    plan['profile'] = board_profile_name(plan)
    if device_profile == 'audio-i2s':
        if granted != names['audio-i2s'] or not clock_grant or perf or npu is not None or large is not None:
            raise SessionError('audio-i2s: use only the I2S device, the reviewed CPU clock grant and no large regions')
        if symbol_bytes(elf, symbols, 'os_audio_return_pin_profile') != bytes((5, 6, 8)):
            raise SessionError('audio-i2s: the owner must take live PB5, PB6 and PB8 state')
        if not any(symbol.name == 'a733_i2s_fault_observed' and symbol['st_info']['bind'] == 'STB_GLOBAL' and
                   symbol['st_shndx'] != 'SHN_UNDEF' for symbol in elf.get_section_by_name('.symtab').iter_symbols()):
            raise SessionError('audio-i2s: the owner must link the native fault recorder')
        declaration = symbol_bytes(elf, symbols, 'os_audio_return_profile')
        if len(declaration) != 24:
            raise SessionError('audio-i2s: the image has no valid capture profile')
        magic, owner, frames = struct.unpack('<3Q', declaration)
        if magic != AUDIO_RETURN_MAGIC or not owner or not 0 < frames < 1 << 32:
            raise SessionError('audio-i2s: the image has no valid capture profile')
        if capture_samples is not None:
            raise SessionError('audio-i2s: the fixture image declares its capture length; --capture-samples is for other sessions')
        plan['services'].append('audio')
        plan['audio'] = {'owner': owner, 'capture_samples': frames}
    elif granted & names['audio-i2s']:
        # Capture in any other session: the I2S owner's record (build_session). The length bounds the one capture
        # buffer the OS reserves at admission (os_audio_capture_memory, 4 bytes a frame); ss_capture_open checks it
        # against the application's format, which the session does not know.
        if capture_samples is None or not 0 < capture_samples < 1 << 32:
            raise SessionError('audio-i2s: a capture session needs --capture-samples N, 0 < N < 2^32')
        plan['services'].append('audio')
        plan['audio'] = {'capture_samples': capture_samples}
    elif capture_samples is not None:
        raise SessionError('audio-i2s: --capture-samples needs --device audio-i2s')
    selection = (DEVICE_PROFILES[device_profile][0], *PROFILE_ALTERNATIVES.get(device_profile, ())) if device_profile else ()
    if device_profile and any(granted & names[name] for name in selection):
        # The NPU beside the radio owner is measured with the Bluetooth controller alone; apps/os/grants.c refuses it
        # beside the Wi-Fi station. The NPU beside a USB host class has no refusal there: the session takes the NPU
        # records with the usb-host prefix facts (board_profile_name).
        if 'npu' in plan['services'] and device_profile == 'radio-scan' and granted & names['radio']:
            raise SessionError('device profile: radio-scan has no reviewed NPU combination with the Wi-Fi station')
        plan['device_profile'] = device_profile
    return plan


def run_of(inputs, host, outputs=(), run_us=None, return_reserve_us=None, result_bytes=None):
    """The run description (apps/os/host.py run_description) from the command line."""
    options = {k: v for k, v in (('run_us', run_us), ('return_reserve_us', return_reserve_us),
                                 ('result_bytes', result_bytes)) if v is not None}
    try:
        return host.run_description([Path(p).read_bytes() for p in inputs], outputs, **options)
    except ValueError as error:
        raise SessionError('run description: %s' % error) from None


def board_profile_name(plan):
    """The board profile of a plan: the NPU's records with the NPU, else the control profile's, under the usb-host prefix
    facts when the session grants a USB host class or selects a USB device profile ('usb-host' over control,
    'npu+usb-host' over the NPU's)."""
    base = 'npu' if 'npu' in plan.get('services', ()) else 'control'
    name = plan.get('device_profile')
    if not (plan.get('usb_host') or name in DEVICE_PROFILES and DEVICE_PROFILES[name][0] in USB_HOST_CLASSES):
        return base
    return 'usb-host' if base == 'control' else base + '+usb-host'


def device_profile_facts(plan, data):
    """Select the board facts and validate the sources of an explicit device profile."""
    name = plan.get('device_profile')
    plan['profile'] = board_profile_name(plan)
    if name in (None, 'audio-i2s'):
        return {}
    selected = data.get('device_profiles', {}).get(name)
    if not selected:
        raise SessionError('device profile: tools/session-facts.json pins no reviewed facts for %s' % name)
    expected = 'control' if name == 'radio-scan' else 'usb-host'
    if selected.get('board_profile') != expected:
        raise SessionError('device profile: %s requires board profile %s' % (name, expected))
    if name == 'radio-scan':
        sources = selected.get('sources', {})
        if set(sources) != set(RADIO_SCAN_SOURCES):
            raise SessionError('radio-scan: the producer and reference source hashes are required')
        for source in RADIO_SCAN_SOURCES:
            if hashlib.sha256((ROOT / source).read_bytes()).hexdigest() != sources[source]:
                raise SessionError('radio-scan: source hash differs for %s' % source)
    # The radio profile's own records are the radio's; the board records are the plan's (board_profile_name): the NPU's
    # beside the NPU, under the usb-host prefix facts beside a USB host class.
    return selected


def build_session(plan, fact_file=FACTS, host=None, entropy=secrets.randbits):
    """The session bytes for a described image, and the identity words it carries."""
    host = host or records()
    base = load('session_tool_image', ROOT / 'tools/check-a733-smp.py')
    _, address, identity = base.image_parts(Path(plan['image']))
    data = facts(fact_file)
    selected = device_profile_facts(plan, data)
    profile = layered_profile(data, plan['profile'])
    epoch, generation, lease = [entropy(62) | 1 for _ in range(3)]
    prefix = pack('prefix', profile_values(profile, 'prefix', {
        'magic': SESSION_MAGIC, 'version': SESSION_VERSION, 'bytes': 592, 'epoch': epoch, 'generation': generation,
        'lease': lease, 'image': identity, 'lifetime_seconds': plan['lifetime_seconds']}))
    if plan.get('device_profile') == 'radio-scan':
        scan = load('session_tool_radio_scan', ROOT / RADIO_SCAN_SOURCES[0])
        prefix = bytearray(prefix)
        try:
            # Without the radio device the station stays off whatever stage the profile names (board_radio_station,
            # apps/os/radio.c), so one profile serves both.
            _, plan['uploads'] = scan.apply(prefix, bytes.fromhex(selected['sources'][RADIO_SCAN_SOURCES[1]]), stage_limit=0,
                                              image=Path(plan['image']).read_bytes())
        except (OSError, ValueError) as error:
            raise SessionError('radio-scan: %s' % error) from None
        prefix = bytes(prefix)
        plan['device_profile_sources'] = selected['sources']
    services = {}
    size = 592 + sum(LAYOUTS[k][1] for k in plan['services'])
    thermal = profile_values(profile, 'thermal', {'magic': OS_MAGIC, 'version': 1, 'bytes': size})
    services[host.THERMAL] = pack('thermal', thermal)
    if 'cpu_grant' in plan['services']:
        points = json.loads(REVIEWED.read_text())['points']
        grant = profile_values(profile, 'cpu_grant', {'magic': GRANT_MAGIC, 'version': 1, 'bytes': 96,
                                                      'epoch': epoch, 'generation': generation, 'clusters': 3,
                                                      'max_mhz': [points['cpu-l'][0], points['cpu-b'][0]],
                                                      'unused': 0, 'perf': plan.get('perf', 0),
                                                      'reserved': bytes(28)})
        if not grant['clusters']:
            grant['epoch'] = grant['generation'] = 0       # a record that grants nothing names no session
        services[host.CPU_GRANT] = pack('cpu_grant', grant)
    if 'npu' in plan['services']:
        npu = profile_values(profile, 'npu', {
            'magic': host.SERVICE_MAGIC[host.NPU], 'version': host.SERVICE_VERSION[host.NPU], 'bytes': host.SERVICE_BYTES[host.NPU],
            'pool_base': plan['npu_pool_request'][0], 'pool_bytes': plan['npu_pool_request'][1], **plan['npu']})
        services[host.NPU] = pack('npu', npu)
    if 'audio' in plan['services'] and plan.get('device_profile') != 'audio-i2s':
        # The I2S owner in a resident or FEL session (apps/os/admission.c, OS_GRANT_AUDIO): its owner token, the capture
        # length, the audio parent's cold start (audio_cold 1, as the fixture's) and the PB5, PB6 and PB8 configurations
        # the pin owner expects (tools/session-facts.json, audio; drivers/pinctrl/a733_pins.c refuses a difference). The
        # record names no DMA0 configuration: the OS owns DMA0 from startup (apps/os/dma-open.c) and the stream takes
        # channel 0 of the handoff the OS derives, so every DMA0 field but the owner is zero.
        audio = profile_values(profile, 'audio', {
            'magic': host.SERVICE_MAGIC[host.AUDIO], 'version': host.SERVICE_VERSION[host.AUDIO],
            'bytes': host.SERVICE_BYTES[host.AUDIO], 'evidence': identity,
            'fabric': [0, 0, 0], 'rate_hz': [0, 0, 0], 'expected_cpu': 0, 'expected_mcu': 0,
            'desired_cpu': 0, 'desired_mcu': 0, 'route_change_mask': 0, 'handoff': 0, 'deadline_us': 0,
            'dma_cold': 0, 'controller': 0, 'dma_evidence': 0, 'established': 0,
            'owned_channels': 0, 'service_channels': 0, 'audio_cold': 1, 'reserved': bytes(7), **plan['audio']})
        services[host.AUDIO] = pack('audio', audio)
    elif 'audio' in plan['services']:
        # EL3 enables just the DMA0 leaf gates, grants its RX channel and
        # verifies the route in this boot. EL1 adopts the sealed board lease.
        values = unpack('prefix', prefix)
        services[host.AUDIO] = pack('audio', {
            'magic': host.SERVICE_MAGIC[host.AUDIO], 'version': host.SERVICE_VERSION[host.AUDIO],
            'bytes': host.SERVICE_BYTES[host.AUDIO], 'evidence': identity,
            'fabric': values['fabric'], 'rate_hz': values['fabric_hz'], 'expected_cpu': 1, 'expected_mcu': 0,
            'desired_cpu': 1, 'desired_mcu': 0, 'route_change_mask': 0, **plan['audio'],
            'handoff': 0, 'deadline_us': 0, 'dma_cold': 0, 'controller': 0x04601000, 'dma_evidence': 0,
            'established': 0x3f, 'owned_channels': 0xffff, 'service_channels': 1,
            'audio_cold': 1, 'inherited': bytes(9), 'reserved': bytes(7)})
    if plan.get('large_records'):
        services[host.LARGE] = plan['large_records']
    if plan.get('time_server'):
        server, port = plan['time_server']
        services[host.TIME] = bytes(server) + struct.pack('<HH', port, 0)
    ordered = {k: services[k] for k in (host.THERMAL, host.CPU_GRANT, host.NPU, host.AUDIO, host.LARGE, host.TIME) if k in services}
    try:
        raw = host.session_bytes(prefix, ordered, plan['run'], plan['devices'], plan['flags'],
                                 capacity=host.session_capacity(plan['symbols']))
    except ValueError as error:
        raise SessionError('session: the decoder refuses it: %s' % error) from None
    return raw, {'epoch': epoch, 'generation': generation, 'lease': lease, 'address': address, 'identity': identity.hex()}


def time_server(text):
    """--time-server ADDRESS:PORT: the time client's declared server (include/sunstone_session.h ss_time_server_fact)."""
    address, _, port = text.rpartition(':')
    try:
        octets = bytes(int(part, 10) for part in address.split('.'))
        port = int(port, 10)
    except ValueError:
        octets, port = b'', 0
    if len(octets) != 4 or not 0 < port < 65536:
        raise SessionError('time server: give ADDRESS:PORT, a dotted IPv4 address and a UDP port')
    return octets, port


def build(image, out, npu=None, inputs=(), decoder=None, fact_file=FACTS, npu_pool=(0, 0),
          clock_grant=False, perf=None, device_profile=None, lifetime_seconds=None, outputs=(), run_us=None,
          return_reserve_us=None, result_bytes=None, devices=(), large=None, time=None, capture_samples=None):
    """Write OUT/template/session.bin, input files and session.json; returns the record. time is the declared time
    server, (address bytes, port); the record keeps its port only, since the address is the local network's."""
    host = records()
    plan = describe(image, npu, host, clock_grant, perf, device_profile, devices, large, capture_samples)
    if time is not None:
        if not plan['devices'] & host.abi.DEVICES['radio']:
            raise SessionError('time server: the session must grant the radio device')
        plan['time_server'] = time
    run_us = storage_run_us(plan, run_us)
    if plan.get('device_profile') == 'audio-i2s' and (inputs or outputs):
        raise SessionError('audio-i2s: the fixture takes no run inputs or external output buffers')
    if plan['devices'] & host.abi.DEVICES['card-write'] and not inputs:
        # apps/os/session.c refuses the grant without an input extent: the bounds are the first input.
        raise SessionError('devices: card-write needs the card\'s write bounds as the first --input')
    plan['run'] = run_of(inputs, host, outputs, run_us, return_reserve_us, result_bytes)
    plan['lifetime_seconds'] = session_lifetime(plan['run'], lifetime_seconds)
    plan['npu_pool_request'] = tuple(npu_pool)
    values = [data for _, data in plan['run']['inputs']]
    raw, ids = build_session(plan, fact_file, host)
    out = Path(out)
    template = out / 'template'
    template.mkdir(parents=True, exist_ok=True)
    (template / 'session.bin').write_bytes(raw)
    for number, data in enumerate(values):
        (template / ('input-%d.bin' % number)).write_bytes(data)
    record = {'schema': SCHEMA, 'image': str(Path(image).resolve()), 'image_sha256': hashlib.sha256(Path(image).read_bytes()).hexdigest(),
              'application': plan['application'], 'profile': plan['profile'],
              'facts': str(Path(fact_file).resolve().relative_to(ROOT)) if Path(fact_file).resolve().is_relative_to(ROOT) else str(fact_file),
              'facts_sha256': hashlib.sha256(Path(fact_file).read_bytes()).hexdigest(),
              'services': plan['services'], 'quiesce_actors': quiesce_actors(plan), 'devices': plan['devices'], 'flags': plan['flags'], 'session_bytes': len(raw),
              'session_sha256': hashlib.sha256(raw).hexdigest(), 'lifetime_seconds': plan['lifetime_seconds'], **ids,
              'inputs': [{'file': 'template/input-%d.bin' % i, 'address': a, 'bytes': len(v), 'sha256': hashlib.sha256(v).hexdigest()}
                         for i, (a, v) in enumerate(plan['run']['inputs'])],
              'outputs': [{'address': a, 'bytes': n} for a, n in plan['run']['outputs']],
              **{k: plan['run'][k] for k in ('run_us', 'return_reserve_us', 'result_bytes')}}
    if plan.get('large'):
        record['large'] = plan['large']
    if plan.get('time_server'):
        record['time_server_port'] = plan['time_server'][1]
    if 'npu' in plan['services']:
        record['npu'] = plan['npu']
        record['npu_from'] = plan['npu_from']
    # The RAM-copy service runs in every session the OS owns DMA0 in, on channel 1 (apps/os/dma.c); it has no record.
    record['dma'] = {'service_channels': 0x2, 'dma_authority': 'image EL3 (apps/os/dma-open.c)'} \
        if plan.get('device_profile') != 'audio-i2s' else None
    if 'audio' in plan['services']:
        fixture = plan.get('device_profile') == 'audio-i2s'
        record['audio'] = {**plan['audio'], 'dma_service_channels': 1,
                           'dma_authority': 'live-secure-el3' if fixture else 'image EL3 (apps/os/dma-open.c)'}
    if plan.get('device_profile'):
        record['device_profile'] = plan['device_profile']
        record['device_profile_sources'] = plan.get('device_profile_sources', {})
    if plan.get('uploads'):
        record['uploads'] = []
        for address, name, data in plan['uploads']:
            (template / name).write_bytes(data)
            record['uploads'].append({'file': 'template/' + name, 'address': address, 'bytes': len(data),
                                      'sha256': hashlib.sha256(data).hexdigest()})
    for name, source, target in (('decoder', decoder, 'decoder.py'),):
        if source:
            shutil.copyfile(source, out / target)
            record[name] = {'file': target, 'source': str(Path(source).resolve()), 'sha256': hashlib.sha256((out / target).read_bytes()).hexdigest()}
    (out / 'session.json').write_text(json.dumps(record, indent=2) + '\n')
    return record


def storage_run_us(plan, run_us):
    """Use the caller's deadline or the measured default for the write test."""
    if run_us is not None or plan.get('application') != 'storage-write':
        return run_us
    module = load('session_tool_storage', ROOT / 'tools/storage_session.py')
    try:
        return module.required_run_us(plan['application'])[0]
    except module.StorageSessionError as error:
        raise SessionError('storage session: %s' % error) from None


def session_lifetime(run, seconds=None):
    """The session's lifetime in seconds: the given one, or the one tools/session_lifetime.py derives from the run description's
    deadlines. A given lifetime must hold the startup and setup allowance, the run and the return reserve; the derived one also
    has the floor."""
    lifetime = load('session_tool_lifetime', ROOT / 'tools/session_lifetime.py')
    deadlines = (run['run_us'], run['return_reserve_us'])
    try:
        if seconds is None:
            return lifetime.derive(*deadlines)
        needed = lifetime.required_seconds(*deadlines)
        if seconds < needed:
            raise lifetime.LifetimeError('lifetime_range', 'the lifetime of %d s is shorter than the %d s the run needs '
                                         '(startup, setup, run_us and return_reserve_us)' % (seconds, needed))
        lifetime.check(*deadlines, seconds)
    except lifetime.LifetimeError as error:
        raise SessionError('lifetime: %s' % error) from None
    return seconds


def find_session(path):
    path = Path(path)
    for candidate in (path, path / 'template/session.bin', path / 'session.bin'):
        if candidate.is_file() and candidate.suffix == '.bin':
            return candidate
    raise SessionError('no session.bin at %s (looked in template/ and the directory itself)' % path)


def inspect(raw, image=None, host=None):
    """Decode a session and return its fields; with an image, also compare them with it and list the disagreements."""
    host = host or records()
    raw = bytes(raw)
    identity = None
    if image:
        identity = load('session_tool_image', ROOT / 'tools/check-a733-smp.py').image_parts(Path(image))[2].hex()
    try:
        decoded = host.session_decode(raw, identity, capacity=host.session_capacity(host.image_info(image)['symbols'])
                                      if image else host.STAGING_BYTES)
    except ValueError as error:
        raise SessionError('decode: %s' % error) from None
    prefix = unpack('prefix', raw[:592])
    report = {'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest(), 'prefix': {k: prefix[k] for k in (
        'epoch', 'generation', 'lease', 'image', 'qualification', 'workload', 'usb_topology', 'lifetime_seconds')},
        'identity': decoded['identity'], 'devices': decoded['devices'], 'flags': decoded['flags'], 'extents': {}}
    problems = []
    names = {host.THERMAL: 'thermal', host.CPU_GRANT: 'cpu_grant', host.NPU: 'npu', host.AUDIO: 'audio'}
    for kind, data in decoded['extents'].items():
        if kind in names:
            report['extents'][names[kind]] = unpack(names[kind], data)
        elif kind == host.INPUTS:
            report['extents']['inputs'] = [{'address': a, 'bytes': n, 'sha256': d.hex()}
                                           for a, n, d in struct.iter_unpack(host.INPUT.format, data)]
        elif kind == host.OUTPUTS:
            report['extents']['outputs'] = [{'address': a, 'bytes': n} for a, n in struct.iter_unpack(host.OUTPUT.format, data)]
        elif kind == host.RUN_FACT:
            report['extents']['run'] = dict(zip(('run_us', 'return_reserve_us', 'result_bytes'), host.RUN.unpack(data)))
        else:
            report['extents']['kind %d' % kind] = {'bytes': len(data)}
    grant = report['extents'].get('cpu_grant')
    if grant and grant['clusters'] and (grant['epoch'], grant['generation']) != (prefix['epoch'], prefix['generation']):
        problems.append('cpu_grant: epoch and generation differ from the board prefix')
    if image:
        symbols, elf = read_symbols(image)
        base = load('session_tool_image', ROOT / 'tools/check-a733-smp.py')
        _, address, identity = base.image_parts(Path(image))
        report['address'] = address
        if bytes.fromhex(prefix['image']) != identity:
            problems.append('prefix image: %s differs from the image build ID %s' % (prefix['image'], identity.hex()))
        npu = report['extents'].get('npu')
        uses = host.abi.uses_npu(symbols)
        if uses and not npu:
            problems.append('npu: the application uses the NPU and the session has no NPU record')
        if npu and not uses:
            problems.append('npu: the session has an NPU record and the application does not use the NPU')
        if npu and uses:
            if bool(npu['pool_base']) != bool(npu['pool_bytes']):
                problems.append('npu pool request: base %#x and bytes %#x are both set or both zero' % (npu['pool_base'], npu['pool_bytes']))
    report['problems'] = problems
    return report


def admit(image, raw, build=None, lifetime='returning'):
    """The image's own EL3 admission on the session and the launch contract the runner would send; returns its verdict dictionary.

    The admission code is compiled from the image's own source tree, the one its CMake build directory was configured from
    (tools/host_admission.py refuses a tree that has moved or an image that is not that build's). lifetime selects the contract the
    admission is run with: an image that admits only the resident lifetime is refused under the returning one. An image under its build directory
    needs no argument; build names the directory for an image copied away from it. A queued copy finds the harness built at submission."""
    import re
    located = None
    if build:
        home = re.search(r'^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$', (Path(build) / 'CMakeCache.txt').read_text(), re.M)
        located = (Path(build).resolve(), Path(home.group(1)))
    from_prepare = load('session_tool_prepare', ROOT / 'apps/os/prepare.py')
    admission = load('session_tool_admission', ROOT / 'tools/host_admission.py')
    base = load('session_tool_image', ROOT / 'tools/check-a733-smp.py')
    _, address, identity = base.image_parts(Path(image))
    _, contract = from_prepare.request_bytes(address, identity, raw)
    try:
        return admission.preflight(Path(image), raw, contract, build=located, lifetime=lifetime)
    except admission.AdmissionRefused as error:
        return {'admitted': False, 'refusal': str(error), 'detail': error.detail, 'term': error.term, 'sub': error.sub}
    except admission.Unavailable as error:
        raise SessionError('admission: not decided: %s' % error) from None


def show(report, stream=sys.stdout):
    p = report['prefix']
    print('session %d bytes sha256 %s' % (report['bytes'], report['sha256']), file=stream)
    print('epoch %#x generation %#x lease %#x' % (p['epoch'], p['generation'], p['lease']), file=stream)
    print('image identity %s' % p['image'], file=stream)
    print('session identity %s' % report['identity'], file=stream)
    print('devices %#x flags %d workload %d' % (report['devices'], report['flags'], p['workload']), file=stream)
    print('lifetime %d s' % p['lifetime_seconds'], file=stream)
    for name, value in report['extents'].items():
        if name == 'inputs':
            for i, item in enumerate(value):
                print('input %d: %d bytes at %#x sha256 %s' % (i, item['bytes'], item['address'], item['sha256']), file=stream)
        elif name == 'outputs':
            for i, item in enumerate(value):
                print('output %d: %d bytes at %#x' % (i, item['bytes'], item['address']), file=stream)
        elif name == 'run':
            print('run: run_us %d return_reserve_us %d result_bytes %d' % (value['run_us'], value['return_reserve_us'],
                                                                         value['result_bytes']), file=stream)
        elif name == 'npu':
            print('npu: flags %#x pool request %#x+%#x declaration slots %d in_flight %d graphs %d links %d '
                  'graph_bytes %d tensor_bytes %d sequences %d' % (value['flags'], value['pool_base'],
                                                      value['pool_bytes'], value['slots'], value['in_flight'], value['graphs'],
                                                      value['links'], value['graph_bytes'], value['tensor_bytes'],
                                                      value['sequences']), file=stream)
        elif name == 'cpu_grant':
            print('cpu_grant: clusters %d max_mhz %s perf %d epoch %#x generation %#x' % (
                value['clusters'], value['max_mhz'], value['perf'], value['epoch'], value['generation']), file=stream)
        elif name == 'thermal':
            print('thermal: owner %#x apb1 %d (%d Hz) size field %d' % (value['thermal_owner'], value['apb1'], value['apb1_hz'], value['bytes']),
                  file=stream)
        else:
            print('%s: %s' % (name, value), file=stream)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0], formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    b = commands.add_parser('build', help='write the session template of an image')
    b.add_argument('image', type=Path)
    b.add_argument('--out', type=Path, required=True, help='output directory; template/session.bin goes under it')
    b.add_argument('--npu', type=Path, metavar='BOUNDS',
                   help='the NPU bounds, a JSON object (npu_bounds); required exactly when the application uses the NPU')
    b.add_argument('--input', type=Path, action='append', default=[], help='an input\'s content, in run-description order (repeat)')
    b.add_argument('--output', type=lambda x: int(x, 0), action='append', default=[], metavar='BYTES',
                   help='an output of BYTES, which admission zeroes and the host reads back, in run-description order (repeat)')
    b.add_argument('--large', type=Path, metavar='REGIONS',
                   help='the large regions, a JSON list (tools/sunstone_abi.py large_records), in the order the application names them')
    b.add_argument('--run-us', type=int, help='the run bound from the start of the main task (default 0: the session bounds it)')
    b.add_argument('--return-reserve-us', type=int, help='the time the CPU return keeps before the session deadline (default 5 s)')
    b.add_argument('--result-bytes', type=int, help='the most bytes ss_finish publishes (default 48, the failure record)')
    b.add_argument('--device', action='append', default=[], metavar='NAME', help='a device class to grant (repeat)')
    b.add_argument('--clock-grant', action='store_true', help='grant the CPU clock at the reviewed points')
    b.add_argument('--perf', choices=('high', 'low'), help='with --clock-grant: the performance-mode service and its boot mode')
    b.add_argument('--decoder', type=Path, help='the application decoder, copied to OUT/decoder.py')
    b.add_argument('--device-profile', choices=tuple(DEVICE_PROFILES),
                   help='a requested USB, passive radio or returning I2S device profile; requires its linked service')
    b.add_argument('--lifetime-seconds', type=int, metavar='N',
                   help='the session lifetime in seconds (default: derived from the run by tools/session_lifetime.py)')
    b.add_argument('--npu-pool', type=lambda text: tuple(int(x, 0) for x in text.split(':')), default=(0, 0), metavar='BASE:BYTES',
                   help='a placement request for the NPU reservation (default 0:0, the allocator chooses; the ledger refuses an extent that is not free)')
    b.add_argument('--capture-samples', type=int, metavar='N',
                   help='with --device audio-i2s outside the fixture profile: the capture length in frames the OS reserves')
    b.add_argument('--time-server', metavar='ADDRESS:PORT',
                   help='the time client\'s declared server, tried after DHCP option 42\'s (needs --device radio)')
    c = commands.add_parser('check', help='decode a session and print its fields')
    c.add_argument('path', type=Path, help='a build directory, or a session.bin')
    c.add_argument('--image', type=Path, help='compare the session with this image; default: the image session.json names')
    c.add_argument('--admit', action='store_true', help='run the image\'s EL3 admission on the session (needs the image)')
    c.add_argument('--build', type=Path, help='the CMake build directory of an image that was copied away from it (for --admit)')
    c.add_argument('--lifetime', choices=('returning', 'resident'), default='returning',
                   help='the lifetime contract --admit runs the admission with (default returning); a resident-only image needs resident')
    c.add_argument('--json', action='store_true', help='print the fields as JSON')
    args = parser.parse_args(argv)
    try:
        if args.command == 'build':
            record = build(args.image, args.out, args.npu, args.input, args.decoder,
                           npu_pool=args.npu_pool, clock_grant=args.clock_grant, perf=args.perf, device_profile=args.device_profile,
                           lifetime_seconds=args.lifetime_seconds, outputs=args.output, run_us=args.run_us,
                           return_reserve_us=args.return_reserve_us, result_bytes=args.result_bytes, devices=args.device,
                           large=args.large, time=time_server(args.time_server) if args.time_server else None,
                           capture_samples=args.capture_samples)
            print('wrote %s (%d bytes, profile %s, services %s)' % (args.out / 'template/session.bin', record['session_bytes'],
                                                                   record['profile'], ', '.join(record['services'])))
            print('submit with: board.py submit %s --template %s%s%s ...' % (
                args.image, args.out / 'template', ' --decoder %s' % (args.out / 'decoder.py') if args.decoder else '', ''))
            return 0
        session = find_session(args.path)
        image = args.image
        record = args.path / 'session.json' if args.path.is_dir() else None
        if image is None and record and record.is_file():
            image = Path(json.loads(record.read_text())['image'])
        raw = session.read_bytes()
        report = inspect(raw, image)
        if args.admit:
            if image is None:
                raise SessionError('admit: --admit needs the image (--image, or a directory with session.json)')
            report['admission'] = admit(image, raw, args.build, args.lifetime)
        if args.json:
            print(json.dumps(report, indent=2, sort_keys=True))
        else:
            show(report)
            for problem in report['problems']:
                print('problem: %s' % problem)
            if 'admission' in report:
                print('admitted: %s' % str(report['admission']['admitted']).lower())
                if not report['admission']['admitted']:
                    print('refused: %s' % report['admission'].get('refusal'))
        failed = report['problems'] or ('admission' in report and not report['admission']['admitted'])
        return 1 if failed else 0
    except (SessionError, ValueError, OSError, KeyError) as error:
        print('session: %s' % error, file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
