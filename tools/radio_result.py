#!/usr/bin/env python3
"""Decode the radio service's result record (include/a733_radio_result.h)."""
import struct
import sys

MAGIC = b'733RADR1'
HEAD_BYTES = 232
AP_BYTES = 44
STAGES = ['none', 'rails-observed', 'guard-passed', 'powered', 'enumerated', 'firmware', 'identified',
          'scanned', 'associated']
RAILS = {0: 'dcdc1', 7: 'dcdc8', 19: 'bldo5', 20: 'cldo1'}


ASSOC_BYTES = 48
SCAN_COUNTS_BYTES = 16   # struct a733_radio_scan_counts, present when head flags bit 10 is set
RSN_BYTES = 16           # struct a733_radio_rsn, present when head flags bit 11 is set
FAULT_BYTES = 16         # struct aic8800_fault_site, present when head flags bit 12 is set
TRACE_BYTES = 32         # struct aic8800_transport_trace, present when head flags bit 13 is set
TRACE_BYTES_28 = 28      # the transport trace before version 10 added the dispatcher's line and the Wi-Fi parse state
ADDRESS_BYTES = 64       # struct aic8800_address_record, present when head flags bit 14 is set
DATA_BYTES = 36          # struct a733_radio_data, present when head flags bit 15 is set
TIMING_BYTES = 60        # struct a733_radio_timing, present when head flags bit 16 is set
FLOW_BYTES = 80          # struct a733_radio_flow, present when head flags bit 17 is set
STATION_BYTES = 128      # struct a733_radio_station, present when head flags bit 18 is set; the last section
STATION_BYTES_96 = 96    # the station section before it carried rx_seen
PHASES_BYTES = 272       # struct a733_radio_phases, present when head flags bit 19 is set; after the station section
HOST_TIMEOUT_BYTES = 80  # struct a733_radio_host_timeout, present when head flags bit 21 is set; the last section
SCAN_SKIPS_BYTES = 24    # struct aic8800_wifi_scan_skips, present when head flags bit 20 is set; before the host timeout
QUEUE_BYTES = 548        # struct a733_radio_queue, present when head flags bit 22 is set; before the scan skips
QUEUE_SAMPLES = 64       # AIC8800_QUEUE_SAMPLES
# The event timeline (include/radio_timeline.h), present when head flags bit 23 is set; before the scan skips. Its
# length is in its trailer, which ends it.
TIMELINE_TRAILER = struct.Struct('<5I2H')
TIMELINE_GAP_HEAD = struct.Struct('<2I2B3H')
TIMELINE_EVENT = struct.Struct('<IBBH')
# enum radio_timeline_kind.
TIMELINE_KINDS = ('none', 'tx_start', 'tx_end', 'rx_status', 'rx_read', 'credit', 'sleep', 'wake', 'enqueue',
                  'dequeue', 'phase', 'net_submit', 'net_take', 'net_send', 'ip_event', 'echo_rx', 'echo_take',
                  'echo_reply', 'echo_write', 'echo_sent', 'echo_ip', 'echo_ip_ready', 'load_span', 'load_name',
                  'load_task', 'load_irq', 'load_irqs', 'load_ip', 'load_pass', 'load_passes', 'data_bytes', 'tcp_count', 'reorder_count', 'profile', 'sample', 'irq_run')
# A kept window's direction: a receive or transmit silence, an echo's time on the board, or the list of every echo event
# in the current-flow uploads.
TIMELINE_WINDOWS = ('receive', 'transmit', 'echo', 'echo_list')
# enum aic8800_wifi_skip (include/aic8800_wifi.h).
SKIP_REASONS = ('short', 'channel', 'elements', 'other')
EXCHANGE_PHASES = ('up_reference', 'up_current', 'down', 'stream')
WAIT_REASONS = ('nothing_queued', 'held_for_buffers', 'sd_request', 'queued_not_held')
# The radio owner runs on core 0, a Cortex-A55 at the approved CPU-L point (docs/cpu-start.md, docs/status/cpu-topology.md).
OWNER_CORE_MHZ = 1794
# Four data lines at 25 MHz (the radio's widened profile): the card's own rate, before any wait for the host.
SDIO_BYTES_PER_US = 12.5
# AIC8800_SITE file codes (include/aic8800_security.h).
SITE_FILES = {0: 'other', 1: 'aic8800_supplicant.c', 2: 'aic8800_supplicant_os.c', 3: 'aic8800_sae.c',
              4: 'aic8800_sdio_transport.c', 5: 'aic8800_security.c'}
# enum aic8800_security_stop_reason (include/aic8800_security.h).
STOP_REASONS = ['external', 'deadline', 'completion', 'clock', 'link', 'generation', 'confirmation']
TRANSPORT_ERRORS = ['none', 'host', 'timeout', 'setup', 'rx-bounds', 'unsupported-irq', 'message', 'firmware',
                    'runtime', 'wifi', 'data']
# Record versions this decoder reads (A733_RADIO_RESULT_VERSION). Admission refuses an image that writes another.
VERSIONS = (2, 3, 4, 5, 6, 7, 8, 9, 10)
RSN_CHECKS = ['passed', 'no-element', 'too-long', 'malformed', 'group-not-ccmp', 'pairwise-no-ccmp', 'mfp-required',
              'no-psk', 'other']
# Suite types under OUI 00-0F-AC (IEEE 802.11-2020 Table 9-149 and Table 9-151).
CIPHERS = {1: 'WEP-40', 2: 'TKIP', 4: 'CCMP-128', 5: 'WEP-104', 6: 'BIP-CMAC-128', 7: 'group-not-allowed',
           8: 'GCMP-128', 9: 'GCMP-256', 10: 'CCMP-256', 11: 'BIP-GMAC-128', 12: 'BIP-GMAC-256', 13: 'BIP-CMAC-256'}
AKMS = {1: '802.1X', 2: 'PSK', 3: 'FT-802.1X', 4: 'FT-PSK', 5: '802.1X-SHA256', 6: 'PSK-SHA256', 8: 'SAE',
        9: 'FT-SAE', 11: 'suite-B', 12: 'suite-B-192', 18: 'OWE', 24: 'SAE-EXT-KEY', 25: 'FT-SAE-EXT-KEY'}


def suites(mask, names):
    return [names.get(n, n) for n in range(32) if mask >> n & 1]
ASSOC_FIELDS = ('stage', 'link', 'status', 'supplicant', 'rsn', 'eapol_rx', 'eapol_tx', 'flags', 'candidates',
                'frequency_rssi', 'ms_connect', 'ms_authorized')


def flags_of(data):
    return struct.unpack_from('<I', data, 36)[0]


def record_length(head):
    """Total bytes of the record, from its first HEAD_BYTES bytes (read the rest, then call decode)."""
    if len(head) < HEAD_BYTES or head[:8] != MAGIC:
        raise ValueError('not a radio result record')
    version, total, head_bytes, ap_bytes = struct.unpack_from('<4I', head, 8)
    if version not in VERSIONS or head_bytes != HEAD_BYTES or ap_bytes != AP_BYTES or total < HEAD_BYTES:
        raise ValueError('unsupported radio result version')
    return total


def trace_size(data):
    """The transport trace's length in this record's version."""
    return TRACE_BYTES if struct.unpack_from('<I', data, 8)[0] >= 10 else TRACE_BYTES_28


def decode(data):
    """Return the record as plain data. The record's own length decides how much is read."""
    total = record_length(data)
    if len(data) < total:
        raise ValueError('radio result record is shorter than its header says')
    data = data[:total]
    host_timeout = None
    if flags_of(data) & 2097152:
        # The host timeout is the record's last section.
        if total < HEAD_BYTES + HOST_TIMEOUT_BYTES:
            raise ValueError('radio result host timeout section is longer than the record')
        total -= HOST_TIMEOUT_BYTES
        section = data[total:total + HOST_TIMEOUT_BYTES]
        host_timeout = {'profile': decode_profile(section)} if section[40:48] == PROFILE_MARK else \
            {'tcp_trace': decode_tcp_trace(section)} if section[40:48] == TCP_TRACE_MARK else \
            decode_host_timeout(section)
        data = data[:total]
    scan_skips = None
    if flags_of(data) & 1048576:
        if total < HEAD_BYTES + SCAN_SKIPS_BYTES:
            raise ValueError('radio result scan skips section is longer than the record')
        total -= SCAN_SKIPS_BYTES
        scan_skips = decode_scan_skips(data[total:total + SCAN_SKIPS_BYTES])
        data = data[:total]
    timeline = None
    if flags_of(data) & 8388608:
        if total < HEAD_BYTES + TIMELINE_TRAILER.size:
            raise ValueError('radio result timeline section is longer than the record')
        size = TIMELINE_TRAILER.unpack_from(data, total - TIMELINE_TRAILER.size)[0]
        if size < TIMELINE_TRAILER.size or total < HEAD_BYTES + size:
            raise ValueError('radio result timeline section is longer than the record')
        total -= size
        timeline = decode_timeline(data[total:total + size])
        data = data[:total]
    queue = None
    if flags_of(data) & 4194304:
        if total < HEAD_BYTES + QUEUE_BYTES:
            raise ValueError('radio result queue section is longer than the record')
        total -= QUEUE_BYTES
        queue = decode_queue(data[total:total + QUEUE_BYTES])
        data = data[:total]
    ap_count = struct.unpack_from('<I', data, 216)[0]
    tail = (ASSOC_BYTES if flags_of(data) & 512 else 0) + (SCAN_COUNTS_BYTES if flags_of(data) & 1024 else 0) + \
        (RSN_BYTES if flags_of(data) & 2048 else 0) + (FAULT_BYTES if flags_of(data) & 4096 else 0) + \
        (trace_size(data) if flags_of(data) & 8192 else 0) + (ADDRESS_BYTES if flags_of(data) & 16384 else 0) + \
        (DATA_BYTES if flags_of(data) & 32768 else 0) + (TIMING_BYTES if flags_of(data) & 65536 else 0) + \
        (FLOW_BYTES if flags_of(data) & 131072 else 0) + (STATION_BYTES if flags_of(data) & 262144 else 0) + \
        (PHASES_BYTES if flags_of(data) & 524288 else 0)
    station_bytes = STATION_BYTES
    if flags_of(data) & 262144 and total == HEAD_BYTES + ap_count * AP_BYTES + tail - STATION_BYTES + STATION_BYTES_96:
        station_bytes = STATION_BYTES_96
        tail += STATION_BYTES_96 - STATION_BYTES
    if total != HEAD_BYTES + ap_count * AP_BYTES + tail:
        raise ValueError('radio result length does not match its access point count')
    stage, failed, failure_stage, flags = struct.unpack_from('<4I', data, 24)
    # Records from images before flag bit 7 carry the same refusal in fail_site: stage 7 (guard) with a 0x4xx code.
    fail_site = struct.unpack_from('<I', data, 212)[0]
    if (fail_site & 0xffff) == 7 and (fail_site >> 24) == 4:
        flags |= 128
    if stage >= len(STAGES) or failure_stage > len(STAGES):
        raise ValueError('stage out of range')
    result = {
        'stage': STAGES[stage], 'stage_code': stage, 'failed': bool(failed),
        'failed_at': ('guard' if flags & 128 else STAGES[failure_stage] if failure_stage < len(STAGES) else None) if failed else None,
        'guard': {'asked': bool(flags & 1), 'observed': bool(flags & 2), 'refused': bool(flags & 128)},
        # The rails showed BLDO5 off, so the power-on writes were needed; they ran only if the stage reached 'powered'.
        'bldo5_needs_power_on': bool(flags & 4),
        'clean_failure': bool(flags & 256),
        'bldo5_already_on': bool(flags & 16),
        # Two shutdown paths: the orderly one reaches down with every step read back (bit 3); a failure runs the
        # failure shutdown instead (bits 5 and 6), so a failed run's orderly shutdown is always false.
        'orderly_shutdown': {'matched': bool(flags & 8)},
        'failure_shutdown': {'ran': bool(flags & 32), 'matched': bool(flags & 64)},
    }
    mod_g, val_g, mod_m, val_m = struct.unpack_from('<4I', data, 40)
    power = {0: 'invalid', 1: 'invalid', 2: '3.3V', 3: '1.8V'}
    result['pad_power'] = {'gpio_mod_sel': mod_g, 'gpio_val': val_g, 'sgpio_mod_sel': mod_m, 'sgpio_val': val_m,
                           'pg': power[(val_g >> 12) & 3], 'pm': power[(val_m >> 2) & 3]}
    rail_count, platform_stage, ocr, selected = struct.unpack_from('<4I', data, 88)
    rails = []
    for i in range(min(rail_count, 4)):
        rail, enable, selector, rflags, uv = struct.unpack_from('<4BI', data, 56 + 8 * i)
        rails.append({'rail': RAILS.get(rail, rail), 'enable_byte': enable, 'selector': selector,
                      'enabled': bool(rflags & 1), 'decoded': bool(rflags & 2), 'programmed_uv': uv})
    result['rails'] = rails
    result['platform_stage'] = platform_stage
    rca, functions, cccr, sdio, sd, caps, wide, hz = struct.unpack_from('<8I', data, 104)
    result['card'] = {'ocr': ocr, 'selected_ocr': selected, 'rca': rca, 'function_count': functions & 255,
                      'cccr_revision': cccr & 255, 'sdio_revision': sdio & 255, 'sd_revision': sd & 255,
                      'capabilities': caps,
                      'wide': bool(wide & 1), 'card_hz': hz, 's18a': bool(ocr & (1 << 24)),
                      'cccr_bus_speed': (wide >> 8) & 255, 'cccr_uhs_support': (wide >> 16) & 255,
                      'cccr_driver_strength': wide >> 24, 'functions': []}
    # The bus decision, in the bits above the revision and count bytes (a733_radio_result.h).
    mhz = [25, 50, 150, 200]
    result['bus'] = {
        'settled_mhz': mhz[(cccr >> 24) & 3] if hz else None, 'checks_work': bool(cccr & (1 << 26)),
        'tried_mhz': [m for i, m in enumerate(mhz) if cccr & (1 << (16 + i))],
        'passed_mhz': [m for i, m in enumerate(mhz) if cccr & (1 << (20 + i))],
        'window_200': {'start': (functions >> 8) & 255, 'width': (functions >> 16) & 255},
        'window_150': {'start': functions >> 24, 'width': (cccr >> 8) & 255},
        'first_failed_check': None if not (sdio >> 8) & 15 else {
            'point_mhz': mhz[(sdio >> 16) & 3], 'request': ((sdio >> 8) & 15) - 1,
            'error': (sdio >> 12) & 15, 'interrupts': (sd >> 8) & 0xffff}}
    for i in range(8):
        man, dev, cls, present = struct.unpack_from('<2H2B', data, 136 + 8 * i)
        if present:
            result['card']['functions'].append({'function': i, 'manufacturer': man, 'device': dev, 'class': cls})
    result['sdio'] = decode_sdio(b''.join(data[136 + 8 * i + 6:136 + 8 * i + 8] for i in range(8)))
    chip, sub, fw_flags, fail_site = struct.unpack_from('<4I', data, 200)
    fw_progress = struct.unpack_from('<I', data, 228)[0]
    result['identity'] = {'chip_word': chip, 'subrevision_word': sub}
    # Firmware engine progress (zero before it claims the module). The time is the clock at the last confirmation,
    # in milliseconds modulo 65536.
    states = ['new', 'verifying', 'validating', 'preparing', 'request', 'waiting', 'delay', 'start-confirmed', 'fault']
    phases = ['adid', 'patch', 'table', 'wifi-image', 'read-pointers', 'wifi-patch', 'start']
    result['firmware'] = {'state': states[fw_flags & 15] if (fw_flags & 15) < len(states) else fw_flags & 15,
                          'error': (fw_flags >> 4) & 15,
                          'phase': phases[(fw_flags >> 8) & 255] if ((fw_flags >> 8) & 255) < len(phases) else (fw_flags >> 8) & 255,
                          'last_confirmation_ms_mod_65536': fw_flags >> 16,
                          'image_bytes_sent': fw_progress & 0x7ffff, 'table_pairs_done': fw_progress >> 19} if fw_flags else None
    # fail_site: source line << 16 | 0x100 when the station decided the failure (the platform decided none) | stage.
    result['platform_failure'] = {'line': fail_site >> 16, 'stage': fail_site & 0xff,
                                  'source': 'station' if fail_site & 0x100 else 'platform'} if fail_site else None
    if fail_site & 0x100 and (fail_site & 0xff) != 1 and (fail_site >> 9) & 0x7f:
        # A live station fault (drivers/net/a733_radio.c): the transport error (0 when the dispatcher or
        # network decided) and the Wi-Fi error.
        transport = ['none', 'host', 'timeout', 'setup', 'rx-bounds', 'unsupported-irq', 'message', 'firmware',
                     'runtime', 'wifi', 'data']
        wifi = ['none', 'time', 'message', 'mac', 'version', 'status', 'result', 'transport']
        code = (fail_site >> 9) & 15
        result['platform_failure']['transport_error'] = transport[code] if code < len(transport) else code
        result['platform_failure']['wifi_error'] = wifi[(fail_site >> 13) & 7]
    elif fail_site & 0x100 and (fail_site >> 9) & 0x7f:
        # A refused transport adoption: bit 0 pointers/state, 1 config, 2 function count, 3 function 2 identity,
        # 4 function 1 manufacturer, 5 function 1 block size, 6 function 1 enable timeout.
        result['platform_failure']['refusal_groups'] = [i for i in range(7) if (fail_site >> 9) >> i & 1]
    if flags & 128:
        # A guard refusal: the 'line' is 0x400 | PG bits (GPIO_POW_VAL 13:12) << 4 | the unmet conditions.
        code = fail_site >> 16
        result['platform_failure']['guard_refusal'] = {
            'code': code, 'pg_bits': (code >> 4) & 3,
            'unmet': [name for bit, name in ((1, 'pg'), (2, 'dcdc1'), (4, 'bldo5'), (8, 'cldo1')) if code & bit]}
    reported, dropped = struct.unpack_from('<2I', data, 220)
    aps = []
    for i in range(ap_count):
        o = HEAD_BYTES + AP_BYTES * i
        n = data[o + 6]
        rssi = struct.unpack_from('<b', data, o + 7)[0]
        freq, channel, security = struct.unpack_from('<H2B', data, o + 8)
        if n or any(data[o + 12:o + AP_BYTES]):
            # The image records no SSID (a733_radio_report_ap); a record that carries one is refused before any
            # field of it reaches a result file.
            raise ValueError('An access point entry carries SSID bytes; the record must hold none')
        aps.append({'bssid': data[o:o + 6].hex(':'),
                    'frequency_mhz': freq, 'channel': channel, 'rssi_dbm': rssi})
    result['scan'] = {'listed': ap_count, 'reported': reported, 'dropped': dropped,
                      'aps': sorted(aps, key=lambda a: -a['rssi_dbm'])}
    if flags & 1024:
        # Records from images before flag bit 10 have only 'reported': the larger of the sightings and the firmware's
        # count, which cannot tell repeated BSSIDs from results that never became events.
        sightings, firmware, merges, set_aside = struct.unpack_from('<4I', data, HEAD_BYTES + ap_count * AP_BYTES)
        if sightings != 0xffffffff and ap_count != sightings - merges - dropped:
            raise ValueError('radio result scan counts do not match its access point count')
        result['scan'].update(sightings=sightings, firmware_reported=firmware, merges=merges, set_aside=set_aside)
    result['association'] = None
    if flags & 512:
        # Sections in order: scan counts (bit 10), association tail (bit 9), RSN summary (bit 11).
        at = HEAD_BYTES + ap_count * AP_BYTES + (SCAN_COUNTS_BYTES if flags & 1024 else 0)
        values = dict(zip(ASSOC_FIELDS, struct.unpack_from('<12I', data, at)))
        stages = ['none', 'candidate-found', 'entropy-ready', 'connecting', 'security-pending', 'securing', 'authorized']
        links = ['down', 'connecting', 'associated-open', 'security-pending', 'disconnecting', 'unresolved', 'secured']
        rssi = values['frequency_rssi'] >> 16
        result['association'] = {
            'stage': stages[values['stage']] if values['stage'] < len(stages) else values['stage'],
            'link': links[values['link']] if values['link'] < len(links) else values['link'],
            'status_code': values['status'], 'supplicant_state': values['supplicant'], 'rsn_state': values['rsn'],
            'eapol_received': values['eapol_rx'], 'eapol_sent': values['eapol_tx'],
            'entropy_unqualified': bool(values['flags'] & 1), 'ssid_matched': bool(values['flags'] & 2),
            'rsn_psk_ccmp': bool(values['flags'] & 4), 'target_built': bool(values['flags'] & 8),
            'entropy_ready': bool(values['flags'] & 16), 'credential_present': bool(values['flags'] & 32),
            'entropy_failed': bool(values['flags'] & 64), 'firmware_offers_5ghz': bool(values['flags'] & 128),
            'ssid_heard_on_5ghz': bool(values['flags'] & 256),
            'expected_width_mhz': (20, 40, 80, None)[(values['flags'] >> 9) & 3],
            'candidates': values['candidates'], 'frequency_mhz': values['frequency_rssi'] & 0xffff,
            'rssi_dbm': rssi - 65536 if rssi >= 32768 else rssi,
            'ms_connect_mod_65536': values['ms_connect'], 'ms_authorized_mod_65536': values['ms_authorized']}
        if values['flags'] & (1 << 11):
            result['association']['ce_entropy'] = {
                'blocks': (values['flags'] >> 12) & 31,
                'irqs': (values['flags'] >> 17) & 31,
                'wait_wakes': (values['flags'] >> 22) & 31,
                'wait_deadline_wakes': (values['flags'] >> 27) & 31,
            }
    result['rsn'] = None
    fault_bytes = FAULT_BYTES if flags & 4096 else 0
    trace_bytes = trace_size(data) if flags & 8192 else 0
    address_bytes = ADDRESS_BYTES if flags & 16384 else 0
    data_bytes = DATA_BYTES if flags & 32768 else 0
    timing_bytes = TIMING_BYTES if flags & 65536 else 0
    flow_bytes = FLOW_BYTES if flags & 131072 else 0
    station_bytes = station_bytes if flags & 262144 else 0
    phases_bytes = PHASES_BYTES if flags & 524288 else 0
    # The sections after the association tail are read back from the end of the record; the station answers and the
    # exchange's phases are last.
    total -= station_bytes + phases_bytes
    sections_end = total - flow_bytes - timing_bytes - data_bytes - address_bytes
    if flags & 2048:
        check, group, rsn_flags, parse, version, capabilities, pairwise, akm = struct.unpack_from(
            '<3BbHH2I', data, sections_end - trace_bytes - fault_bytes - RSN_BYTES)
        result['rsn'] = {
            'check': RSN_CHECKS[check] if check < len(RSN_CHECKS) else check,
            'element_found': bool(rsn_flags & 1), 'other_oui': bool(rsn_flags & 2), 'malformed': bool(rsn_flags & 4),
            'parse_result': parse, 'version': version,
            'group': 'absent' if group == 0xfe else 'other-oui' if group == 0xff else CIPHERS.get(group, group),
            'pairwise': suites(pairwise, CIPHERS) if rsn_flags & 8 else 'absent (CCMP-128)',
            'akm': suites(akm, AKMS) if rsn_flags & 16 else 'absent (802.1X)',
            'capabilities': capabilities, 'mfp_capable': bool(capabilities & 0x80), 'mfp_required': bool(capabilities & 0x40)}
    end = sections_end - trace_bytes
    result['fault_site'] = decode_fault_site(data[end - FAULT_BYTES:end]) if fault_bytes else None
    result['transport_trace'] = decode_transport_trace(data[end:sections_end]) if trace_bytes else None
    result['address'] = decode_address(data[sections_end:sections_end + address_bytes]) if address_bytes else None
    data_end = total - flow_bytes - timing_bytes
    result['data'] = decode_data(data[data_end - data_bytes:data_end]) if data_bytes else None
    result['timing'] = decode_timing(data[data_end:data_end + timing_bytes], result['data']) if timing_bytes else None
    result['flow'] = decode_flow(data[total - flow_bytes:total]) if flow_bytes else None
    result['station'] = decode_station(data[total:total + station_bytes]) if station_bytes else None
    at = total + station_bytes
    result['phases'] = decode_phases(data[at:at + phases_bytes]) if phases_bytes else None
    result['queue'] = queue
    result['scan_skips'] = scan_skips
    result['timeline'] = timeline
    result['host_timeout'] = host_timeout
    return result


def decode_queue(raw):
    """The transport's queue limit and its trajectory (struct a733_radio_queue in include/a733_radio_result.h): each
    sample is an update of the limit, with the host clock in ms modulo 65536, the limit in bytes, the marked frame's
    time in the chip in us, and whether a frame was held at the limit since the update before."""
    markers, confirmed, lost, holds, limit_min, limit_max, limit, sojourn_max, stride, count = \
        struct.unpack_from('<8I2H', raw)
    if count > QUEUE_SAMPLES:
        raise ValueError('radio result queue samples exceed the section')
    samples = []
    for i in range(count):
        ms, lim, sojourn, flags, _ = struct.unpack_from('<3H2B', raw, 36 + 8 * i)
        samples.append({'ms': ms, 'limit_bytes': lim * 64, 'sojourn_us': sojourn * 10, 'held': bool(flags & 1)})
    return {'markers': markers, 'confirmed': confirmed, 'lost': lost, 'holds': holds, 'limit_min': limit_min,
            'limit_max': limit_max, 'limit': limit, 'sojourn_max_us': sojourn_max, 'stride': stride,
            'samples': samples}


def decode_timeline_events(raw, count):
    """[microseconds since the timeline started, kind, a, b] per event (include/radio_timeline.h for a and b)."""
    out = []
    for i in range(count):
        us, kind, a, b = TIMELINE_EVENT.unpack_from(raw, i * TIMELINE_EVENT.size)
        out.append([us, TIMELINE_KINDS[kind] if kind < len(TIMELINE_KINDS) else kind, a, b])
    return out


def decode_timeline(raw):
    """The event timeline section: the longest silences and echoes kept, each with the events around it, the list of
    echo events, and the ring's last events. stream_origin_us is the frame stream's origin on the timeline, which tools/lan_peer.py aligns with its
    own clock (None before the stream)."""
    size, logged, silences, origin, tail, gaps, silence_ms = TIMELINE_TRAILER.unpack_from(raw, len(raw) - TIMELINE_TRAILER.size)
    at, kept = 0, []
    for _ in range(gaps):
        if at + TIMELINE_GAP_HEAD.size > len(raw):
            raise ValueError('radio result timeline gaps exceed the section')
        start, end, direction, phase, events, cut, _ = TIMELINE_GAP_HEAD.unpack_from(raw, at)
        at += TIMELINE_GAP_HEAD.size
        if at + events * TIMELINE_EVENT.size > len(raw):
            raise ValueError('radio result timeline gap events exceed the section')
        kept.append({'direction': TIMELINE_WINDOWS[direction] if direction < len(TIMELINE_WINDOWS) else direction,
                     'phase': EXCHANGE_PHASES[phase - 1] if 1 <= phase <= 4 else phase,
                     'start_us': start, 'end_us': end, 'silence_ms': round((end - start) / 1000, 3),
                     'cut': None if cut == 0xffff else cut,
                     'events': decode_timeline_events(raw[at:], events)})
        at += events * TIMELINE_EVENT.size
    if at + tail * TIMELINE_EVENT.size + TIMELINE_TRAILER.size != len(raw):
        raise ValueError('radio result timeline length does not match its contents')
    return {'logged': logged, 'silences': silences, 'silence_threshold_ms': silence_ms,
            'stream_origin_us': None if origin == 0xffffffff else origin,
            'gaps': sorted(kept, key=lambda g: -g['silence_ms']), 'tail': decode_timeline_events(raw[at:], tail),
            'interrupt_cost': decode_interrupt_cost(kept)}


RADIO_INTID = 194
IRQ_RUN_MAX = 65535
# The list holds this many events (RADIO_TIMELINE_ECHO_EVENTS); a full list has dropped the events logged after it filled.
LIST_EVENTS = 4096
PHASE_NAMES = ('outside',) + EXCHANGE_PHASES


def irq_run_bounds(bucket):
    """The microseconds [low, high) of an interrupt-to-running bucket (radio_irq_run_bucket in include/radio_timeline.h);
    the last bucket has no high bound."""
    if bucket < 4:
        return bucket, bucket + 1
    e, m = bucket // 4 + 1, bucket % 4
    return (4 + m) << (e - 2), (5 + m) << (e - 2) if bucket < 63 else None


def irq_run_quantile(buckets, total, fraction):
    """The bucket holding the given fraction of the wakes, as the [low, high) microseconds it spans."""
    seen = 0
    for bucket in sorted(buckets):
        seen += buckets[bucket]
        if seen >= fraction * total:
            return list(irq_run_bounds(bucket))
    return None


def decode_interrupt_cost(kept):
    """What the radio's interrupt cost in each exchange phase, from the event list (the head of direction 'echo_list'):

    - interrupts: the radio's interrupt (INTID 194) as the load sampler counted it, on whichever core it is routed to:
      how many, their total time in the handler and the time per interrupt, and how many a second;
    - owner_wake: the wakes the interrupt caused while the owner was blocked, by the time from the handler's stamp to the
      owner running, as the bucket [low, high) in microseconds that holds the median and the 99th percentile, and the
      longest time exactly. The stamp is taken in the handler, so the time omits the hardware's delivery to the core and
      any wait for the kernel's interrupt lock before the stamp.
    - core0_other_us: the time core 0 spent in all its other interrupts in the phase;
    - list_full: the list reached its capacity, so events of the later phases may be missing."""
    lists = [g for g in kept if g['direction'] == 'echo_list']
    if not lists:
        return None
    events = lists[0]['events']
    phases = {}
    for us, kind, a, b in events:
        if kind not in ('load_span', 'load_irq', 'load_irqs', 'irq_run'):
            continue
        phase = a
        row = phases.setdefault(phase, {'span_us': None, 'irq_us': {}, 'irq_count': {}, 'run': {}, 'run_max_us': None})
        if kind == 'load_span':
            row['span_us'] = us
        elif kind == 'load_irq':
            row['irq_us'][b] = us
        elif kind == 'load_irqs':
            row['irq_count'][b] = us
        elif b == IRQ_RUN_MAX:
            row['run_max_us'] = us
        else:
            row['run'][b] = us
    out = {}
    for phase, row in sorted(phases.items()):
        span = row['span_us']
        count, total_us = row['irq_count'].get(RADIO_INTID, 0), row['irq_us'].get(RADIO_INTID, 0)
        wakes = sum(row['run'].values())
        out[PHASE_NAMES[phase] if phase < len(PHASE_NAMES) else phase] = {
            'span_ms': round(span / 1000, 1) if span else None,
            'interrupts': {'count': count, 'per_s': round(count * 1e6 / span) if span else None,
                           'total_ms': round(total_us / 1000, 2),
                           'us_each': round(total_us / count, 2) if count else None,
                           'share_of_span': round(total_us / span, 4) if span else None},
            'owner_wake': {'wakes': wakes, 'p50_us': irq_run_quantile(row['run'], wakes, 0.5) if wakes else None,
                           'p99_us': irq_run_quantile(row['run'], wakes, 0.99) if wakes else None,
                           'max_us': row['run_max_us']},
            'core0_other_us': sum(v for k, v in row['irq_us'].items() if k != RADIO_INTID)}
    return {'phases': out, 'list_full': len(events) >= LIST_EVENTS}


def decode_scan_skips(raw):
    """The scan results the Wi-Fi worker skipped, by reason, and the last one's reason, frequency, band and length
    (struct aic8800_wifi_scan_skips in include/aic8800_wifi.h)."""
    *counts, frequency, length, band, reason = struct.unpack_from('<4I2H2B', raw)
    return {'by_reason': dict(zip(SKIP_REASONS, counts)),
            'last': {'reason': SKIP_REASONS[reason] if reason < len(SKIP_REASONS) else reason,
                     'frequency_mhz': frequency or None, 'band': None if band == 0xff else band, 'bytes': length}}


HOST_STATES = ['unprepared', 'preparing', 'ready', 'queued', 'active', 'done', 'fault', 'widening', 'quiescing',
               'quiesced']  # enum sunxi_sdio_state


# The diagnostic profile build (include/a733_radio_profile.h) carries its upload-phase profile in the host timeout
# section, marked by these bytes where a timeout keeps its lease time.
PROFILE_MARK = b'SSPROFL1'
PROFILE_REGIONS = ('entropy', 'service', 'tx_queue', 'requests', 'transport', 'observe', 'host_poll', 'host_done',
                   'admit', 'submit', 'completed', 'cmd53_write', 'cmd52')


def decode_profile(raw):
    """Each region's total microseconds, count and microseconds per count; ticks of the 24 MHz counter, stored /16."""
    out = {}
    for i, name in enumerate(PROFILE_REGIONS):
        at = i * 5 if i < 8 else 48 + (i - 8) * 5
        v = int.from_bytes(raw[at:at + 5], 'little')
        us, count = (v & 0x3fffff) * 16 / 24, v >> 22
        out[name] = {'us': round(us, 1), 'count': count, 'us_each': round(us / count, 2) if count else None}
    return out


# The diagnostic TCP trace build (SUNSTONE_NET_TCP_TRACE, apps/os/board-radio.c tcp_trace) carries the exchange
# connection's TCP state at the end of each upload phase, and samples of its bytes in flight and unsent, in the same way.
TCP_TRACE_MARK = b'SSTCPTR1'


def decode_tcp_trace(raw):
    """Per upload phase: cwnd and ssthresh in segments, smoothed and minimum RTT in ms, counts since the connection
    opened, and the owner-wait samples' count with mean and largest KiB in flight and written but unsent. Per exchange
    phase: receive reordering's holds given up since the connection opened, and the longest a filled gap waited."""
    out = {}
    for phase, at in (('up_reference', 0), ('up_current', 16)):
        cwnd, ssthresh, srtt, min_rtt, retrans, rto, tlp, recoveries, undone = struct.unpack_from('<5H2B2H', raw, at)
        n, flight, flight_max, unsent, unsent_max = struct.unpack_from('<5H', raw, 48 + at)
        out[phase] = {'cwnd': cwnd, 'ssthresh': ssthresh, 'srtt_ms': srtt / 10, 'min_rtt_ms': min_rtt / 10,
                      'retransmits': retrans, 'timeouts': rto, 'loss_probes': tlp, 'recoveries': recoveries,
                      'undone': undone, 'samples': n, 'in_flight_kib': {'mean': flight, 'max': flight_max},
                      'unsent_kib': {'mean': unsent, 'max': unsent_max}}
    for phase, at in zip(EXCHANGE_PHASES, (32, 36, 58, 74)):
        expired, fill_wait = struct.unpack_from('<2H', raw, at)
        out.setdefault(phase, {})['reorder'] = {'expired_holds_total': expired, 'fill_wait_max_ms': fill_wait / 10}
    out['reorder_flushes'] = struct.unpack_from('<H', raw, 62)[0]
    return out


def decode_host_timeout(raw):
    """The first bus request that reached its own deadline (struct a733_radio_host_timeout in
    include/a733_radio_platform.h): its times in microseconds and the controller's registers read at that moment.
    data_over says whether the transfer had in fact finished, so the timeout was found late rather than the card
    stalling; unseen_us is how long the controller driver had not polled before the check."""
    (submitted, deadline, at, seen, stop_deadline, transport_deadline, rint, status, idst, imask, tbc0, tbc1, chda,
     state) = struct.unpack('<6Q8I', raw)
    host = state & 255
    return {'submitted_us': submitted, 'deadline_us': deadline, 'at_us': at, 'seen_us': seen,
            'allowed_us': deadline - submitted if deadline >= submitted else None,
            'late_us': at - deadline if at >= deadline else None,
            'unseen_us': at - seen if at >= seen else None,
            'stop_deadline_us': stop_deadline or None, 'transport_deadline_us': transport_deadline or None,
            'host_state': HOST_STATES[host] if host < len(HOST_STATES) else host,
            'stop_requested': bool(state & 256), 'stop_phase': state >> 9 & 7,
            'response_seen': bool(state & 4096), 'dma_received': bool(state & 8192),
            'registers_read': bool(state & 16384), 'platform_stage': state >> 16,
            'rint': rint, 'command_done': bool(rint & 4), 'data_over': bool(rint & 8),
            'rint_errors': [name for bit, name in RINT_ERRORS.items() if rint >> bit & 1],
            'status': status, 'fifo_level': (status >> 17) & 0x7ff, 'idst': idst, 'imask': imask,
            'card_bytes': tbc0, 'fifo_bytes': tbc1, 'descriptor': chda}


def decode_phases(raw):
    """The local exchange's phases (struct a733_radio_phases): each phase's time split on the radio owner and its counts.
    owner_running is the window less the owner's blocked time; mbit_s counts the frames put on the bus at 1,460 bytes of
    TCP payload each, so it is an upper bound on the phase's goodput."""
    phases = {}
    for i, name in enumerate(EXCHANGE_PHASES):
        window, *rest = struct.unpack_from('<17I', raw, i * 68)
        waits, (sent, received, refused, holds_reserve, holds_cap) = rest[:4], rest[4:9]
        passes, station_polls, us_poll, us_station, _unused, us_net, transfers = rest[9:]
        if not window:
            phases[name] = None
            continue
        split = dict(zip(WAIT_REASONS, (round(w / 1000, 3) for w in waits)))
        split['owner_running'] = round((window - sum(waits)) / 1000, 3)
        phases[name] = {'window_ms': round(window / 1000, 3), 'ms': split,
                        'share': {k: round(v * 1000 / window, 3) for k, v in split.items()},
                        'sent': sent, 'received': received, 'refused': refused,
                        'holds_reserve': holds_reserve, 'holds_cap': holds_cap, 'transfers': transfers,
                        'frames_per_transfer': round(sent / transfers, 2) if transfers else None,
                        'sent_mbit_s': round(sent * 1460 * 8 / window, 2),
                        'owner': {'passes': passes, 'station_polls': station_polls, 'poll_ms': round(us_poll / 1000, 3),
                                  'station_ms': round(us_station / 1000, 3),
                                  'net_ms': round(us_net / 1000, 3),
                                  'us_per_pass': round(us_poll / passes, 1) if passes else None,
                                  'us_per_station_poll': round(us_station / station_polls, 1) if station_polls else None}}
    return phases


# hal_desc.h union rwnx_rate_ctrl_info formatModTx (hal_desc.h FORMATMOD_*).
TX_FORMATS = ['non-HT', 'non-HT-dup-OFDM', 'HT-MF', 'HT-GF', 'VHT', 'HE-SU', 'HE-MU', 'HE-ER']


def decode_rate_info(value):
    """The firmware's rate_info for a station's transmissions (hal_desc.h union rwnx_rate_ctrl_info)."""
    return {'format': TX_FORMATS[value >> 11 & 7], 'mcs': value & 127, 'bandwidth_mhz': 20 << (value >> 7 & 3),
            'gi_preamble': value >> 9 & 3, 'retries': value >> 29 & 7, 'raw': value}


def decode_station(raw):
    """The station section (struct a733_radio_station): the firmware's MM_GET_STA_INFO answers in order, and which
    followed the first upload, the stall probe and the second upload."""
    values = struct.unpack('<8I4B4b8I8H2I' + ('8I' if len(raw) == STATION_BYTES else ''), raw)
    rates, failed, (answers, first, stall, second), rssi = values[:4], values[4:8], values[8:12], values[12:16]
    drops, ids, indications, unlatched = values[16:24], values[24:32], values[32], values[33]
    seen = min(indications, 8)
    recent = [ids[(indications - seen + i) % 8] for i in range(seen)]
    count = min(answers, 4)
    kept = [{'number': answers - count + 1 + i, 'tx_rate': decode_rate_info(rates[i]), 'tx_failed': failed[i],
             'rx_rssi_dbm': rssi[i]} for i in range(count)]
    def pick(number): return next((k for k in kept if k['number'] == number), None)
    return {'answers': answers, 'after_first_upload': pick(first), 'stall_probe': pick(stall),
            'after_second_upload': pick(second), 'all': kept,
            'rx_dropped_by': dict(zip(RX_DROPS if len(raw) == STATION_BYTES else RX_DROPS_96, drops)),
            'rx_accepted_with': dict(zip(RX_SEEN, values[34:42])) if len(raw) == STATION_BYTES else None,
            'unclaimed_indications': indications, 'last_unclaimed_ids': ['%#06x' % i for i in recent],
            'rx_unlatched': {'found': unlatched & 0xffff, 'blocks_max': (unlatched >> 16) & 0xff,
                             'reads_k': unlatched >> 24}}


# aic8800_data.c enum rx_drop and enum rx_seen; RX_DROPS_96 the reasons of 96-byte station sections.
RX_DROPS = ['length', 'not-upload', 'mpdu-4addr-monitor', 'other-interface', 'header', 'subtype', 'payload', 'unused']
RX_SEEN = ['other-station', 'error-bit', 'other-decryption', 'protected-mismatch', 'address', 'port-closed',
           'unencrypted-on-secured', 'ethertype-below-1536']
RX_DROPS_96 = ['length', 'descriptor', 'header', 'subtype', 'ccmp-header', 'key-or-replay', 'port', 'payload']


FLOW_HOLDS = ['none', 'reserve', 'frame-cap']
OWNER_WAITS = ['nothing-queued', 'frame-held-for-buffers', 'sd-request', 'frame-queued']


def decode_flow(raw):
    """The radio owner's flow section (struct a733_radio_flow in include/a733_radio_result.h): the transport's
    flow-control counts, the adapter's queues and the owner's passes. Counts and times only."""
    (passes, passes_tx, passes_rx, reads, holds_reserve, holds_cap, expired, tx_refused, room_posts, in_use, before,
     hold_max, after, wait_max, stall_max, rx_gap_max, credit_last, credit_min, credit_pool, probe, reason, wait_reason,
     stall_reason, stall_credit, stall_depth, depth, last_wait, last_tx, last_rx, max_tx, max_rx,
     flags) = struct.unpack('<16I16B', raw)
    def name(names, value): return names[value] if value < len(names) else value
    return {'passes': {'all': passes, 'with_tx': passes_tx, 'with_rx': passes_rx, 'last_tx': last_tx,
                       'last_rx': last_rx, 'max_tx': max_tx, 'max_rx': max_rx},
            'credit': {'reads': reads, 'last': credit_last, 'lowest': credit_min, 'pool': credit_pool,
                       'holds_reserve': holds_reserve, 'holds_cap': holds_cap, 'last_hold': name(FLOW_HOLDS, reason),
                       'in_use': in_use & 255, 'in_use_max': in_use >> 8 & 255, 'cap': in_use >> 16 & 255,
                       'longest_hold_us': hold_max},
            'probe': None if not probe & 1 else {
                'before': [before >> 8 * i & 255 for i in range(4)], 'after': [after >> 8 * i & 255 for i in range(4)],
                'woke': bool(probe & 2), 'answered': bool(probe & 4), 'wake_reads': probe >> 3},
            'queues': {'depth': depth, 'refused': tx_refused, 'expired': expired,
                       'room_posts': room_posts, 'tcp_waits_for_room': bool(flags & 1)},
            'power': {'awake_at_setup': bool(flags & 2), 'awake_at_runtime_start': bool(flags & 4),
                      'wake_missed': bool(flags & 8), 'sleeps': in_use >> 24},
            'owner': {'longest_wait_us': wait_max, 'longest_wait_with': name(OWNER_WAITS, wait_reason),
                      'last_wait_with': name(OWNER_WAITS, last_wait),
                      'longest_stall_us': stall_max, 'stall_credit': stall_credit,
                      'stall_hold': name(FLOW_HOLDS, stall_reason), 'stall_depth': stall_depth,
                      'longest_rx_gap_us': rx_gap_max}}


# enum sunstone_net_result (include/sunstone_net.h); the record stores it plus 1, and 0 for no reply.
NET_RESULTS = ['ok', 'invalid', 'busy', 'timeout', 'io', 'link-lost', 'address-lost', 'canceled']
DNS_RCODES = ['no-error', 'format-error', 'server-failure', 'name-error', 'not-implemented', 'refused']


DATA_STEPS = ['none', 'open', 'connect', 'send', 'receive', 'close', 'done']


def decode_data(raw):
    """The data section (struct a733_radio_data in include/a733_radio_result.h): one HTTP GET over TCP, or with local_peer
    the exchange with a measurement peer on the local network, whose body is the peer's download. Counts, codes and
    times only. Throughput is the body's bits over the time from the first response bytes to the last body byte. The
    last two bytes, padding in images before they were filled, are the last unicast data frame's PHY rate and the
    received frames the network adapter dropped; zero reads as not recorded. With flags bit 8 the rate is in Mbit/s
    rounded down; without it, in 0.5 Mbit/s units with 0xff for an HT or later format."""
    (body, header, receives, us_connect, us_first, us_body, stack_result, status, flags, step, reply,
     rx_rate, rx_dropped) = struct.unpack('<6IiHHBBBB', raw)
    return {'step': DATA_STEPS[step] if step < len(DATA_STEPS) else step,
            'complete': bool(flags & 1), 'malformed': bool(flags & 2), 'status_not_200': bool(flags & 4),
            'excess': bool(flags & 8), 'deadline_passed': bool(flags & 16),
            'local_peer': bool(flags & 32), 'asked_local': bool(flags & 64), 'heard_local': bool(flags & 128),
            'rejoined': bool(flags & 512),
            'failure': ((NET_RESULTS[reply - 1] if reply - 1 < len(NET_RESULTS) else reply - 1) if reply else None),
            'stack_result': stack_result if reply else None,
            'http_status': status or None, 'header_bytes': header, 'body_bytes': body, 'receives': receives,
            'connect_ms': us_connect / 1000 if step > 2 else None,
            'first_byte_ms': us_first / 1000 if receives else None,
            'body_ms': us_body / 1000 if flags & 1 else None,
            'throughput_kbit_s': round(body * 8 / (us_body / 1000), 1) if flags & 1 and us_body else None,
            'rx_rate_mbit_s': (rx_rate if flags & 256 else 'ht' if rx_rate == 0xff else rx_rate / 2) if rx_rate else None,
            'rx_dropped': rx_dropped}


def decode_timing(raw, data):
    """The data stage's time split (struct a733_radio_timing in include/a733_radio_result.h), from the radio owner's
    side. Each part is also given as the throughput the body would reach if that part took no time and the rest of the
    window stayed as it was: the parts run in series on one owner, so removing one shortens the window by its length.
    The copy is also given per FIFO word, in nanoseconds and in owner-core cycles, and as the rate it moves data."""
    (window, copy, words, polls, cap_ends, empty_ends, reads, read_blocks, card, idle, sched, other, irq_wakes,
     other_wakes, budget_ends) = struct.unpack('<15I', raw)
    waits = card + idle + sched + other
    parts = {'copy': copy, 'card': card, 'idle': idle, 'sched': sched, 'other_wait': other,
             'owner_rest': max(window - copy - waits, 0)}
    rate = data.get('throughput_kbit_s') if data else None
    wakes = irq_wakes + other_wakes
    return {
        'window_ms': window / 1000,
        'parts_ms': {k: v / 1000 for k, v in parts.items()},
        'parts_share': {k: round(v / window, 3) if window else None for k, v in parts.items()},
        'without_part_kbit_s': {k: round(rate * window / (window - v), 1) if rate and window > v else None
                                for k, v in parts.items()},
        'copy': {'words': words, 'ns_per_word': round(copy * 1000 / words, 1) if words else None,
                 'cycles_per_word': round(copy * OWNER_CORE_MHZ / words, 1) if words else None,
                 'mbyte_s': round(words * 4 / copy, 2) if copy else None,
                 'card_bus_ms': round(words * 4 / SDIO_BYTES_PER_US / 1000, 1)},
        'polls': {'with_data': polls, 'cap_ends': cap_ends, 'empty_ends': empty_ends,
                  'done_ends': polls - cap_ends - empty_ends, 'bytes_per_poll': round(words * 4 / polls, 1) if polls else None},
        'reads': {'count': reads, 'blocks': read_blocks,
                  'blocks_per_read': round(read_blocks / reads, 2) if reads else None},
        'wakes': {'irq': irq_wakes, 'other': other_wakes, 'budget_ends': budget_ends,
                  'bytes_per_wake': round(words * 4 / wakes, 1) if wakes else None,
                  'sched_us_per_irq_wake': round(sched / irq_wakes, 1) if irq_wakes else None}}


def decode_address(raw):
    """The address section (include/aic8800_address_trace.h): DHCP and DNS counts, codes and times, and where the IP task
    and the radio owner ran. It holds no address, MAC or name."""
    (flags, discovers, offers, requests, acks, naks, queries, responses, ignored, ms_discover, ms_offer, ms_request,
     ms_ack, ms_query, ms_response, lease, answers, rcode, servers, reply, lookups, retries, tx_dropped, ip_wakes,
     ip_empty, ip_cores, owner_cores) = struct.unpack('<I8H7IH6BIHBB', raw)
    def cores(mask): return [core for core in range(8) if mask >> core & 1]
    def at(count, ms): return ms if count else None
    return {
        'dhcp': {'discover': {'sent': discovers, 'first_ms': at(discovers, ms_discover)},
                 'offer': {'received': offers, 'first_ms': at(offers, ms_offer)},
                 'request': {'sent': requests, 'first_ms': at(requests, ms_request)},
                 'ack': {'received': acks, 'naks': naks, 'first_ms': at(acks + naks, ms_ack)},
                 'lease_seconds': lease if flags & 128 else None,
                 'address_private': bool(flags & 2), 'router': bool(flags & 4), 'router_private': bool(flags & 8),
                 'offer_ack_address_match': bool(flags & 16), 'offer_ack_server_match': bool(flags & 32),
                 'hostname_sent': bool(flags & 64), 'dns_servers': servers, 'lease_published': bool(flags & 1)},
        'dns': {'queries': queries, 'responses': responses, 'query_ms': at(queries, ms_query),
                'response_ms': at(responses, ms_response),
                'time_ms': ms_response - ms_query if queries and responses and ms_response >= ms_query else None,
                'id_matched': bool(flags & 256),
                'rcode': (DNS_RCODES[rcode] if rcode < len(DNS_RCODES) else rcode) if responses else None,
                'answers': answers if responses else None,
                # Zero in images before these counters.
                'lookups': lookups, 'retries': retries},
        'tx_dropped': tx_dropped,
        'resolve': {'reply': (NET_RESULTS[reply - 1] if reply - 1 < len(NET_RESULTS) else reply - 1) if reply else None,
                    'address_returned': bool(flags & 512)},
        'ignored_frames': ignored, 'dhcp_stopped': bool(flags & 1024), 'deadline_passed': bool(flags & 2048),
        'entropy_short': bool(flags & 4096),
        'ip_task': {'wakes': ip_wakes, 'empty_wakes': ip_empty, 'cores': cores(ip_cores)},
        'owner_cores': cores(owner_cores)}


def site(value):
    return {'file': SITE_FILES.get(value >> 12, value >> 12), 'line': value & 0xfff} if value else None


HOST_ERRORS = ['none', 'io', 'timeout', 'clock', 'variant', 'setup', 'controller', 'response', 'card']
# SMHC raw interrupt bits (RINT) that end a request (SUNXI_SMHC_ERRORS in include/sunxi_smhc.h).
RINT_ERRORS = {1: 'response-error', 6: 'response-crc', 7: 'data-crc', 8: 'response-timeout', 9: 'data-timeout',
               11: 'fifo-run', 12: 'hardware-locked', 13: 'start-bit', 15: 'end-bit'}


def decode_sdio(raw):
    """The SD controller's FIFO use and first fault (struct a733_radio_sdio in include/a733_radio_result.h), kept in the
    function records' pad bytes. Zero bytes, as in records before it was kept, read as nothing recorded."""
    interrupts, status, transferred, length, peak, largest, code = struct.unpack('<2I3H2B', raw)
    error = code & 15
    fault = None
    if error:
        fault = {'error': HOST_ERRORS[error] if error < len(HOST_ERRORS) else error, 'cmd53': bool(code & 64),
                 'response_seen': bool(code & 16), 'write': bool(code & 32), 'transferred': transferred,
                 'bytes': length, 'rint': interrupts,
                 'rint_errors': [name for bit, name in RINT_ERRORS.items() if interrupts >> bit & 1],
                 'status': status, 'fifo_full': bool(status & 8), 'fifo_level': (status >> 17) & 0x7ff}
    return {'peak_fifo_words': peak, 'largest_read_blocks': largest, 'fault': fault}


def decode_fault_site(raw):
    """The fault site section (include/aic8800_fault_site.h): codes and states only."""
    (transport_site, transport_error, data_word, security, slot, expected, cfm_bytes, cfm_status, supplicant, actions,
     stop_site, ms) = struct.unpack('<H4BH4BHH', raw)
    data_states = ['idle', 'request', 'waiting', 'done', 'fault']
    data_errors = ['none', 'time', 'link', 'transport']
    security_states = ['idle', 'request', 'waiting', 'done', 'fault']
    operations = ['add', 'delete', 'port']
    supplicant_states = ['new', 'handshake', 'authorized', 'retiring', 'retired', 'fault']
    def name(names, value): return names[value] if value < len(names) else value
    return {
        'transport_site': site(transport_site), 'transport_error': name(TRANSPORT_ERRORS, transport_error),
        'data_state': name(data_states, data_word & 15), 'data_error': name(data_errors, data_word >> 4),
        'security_state': name(security_states, security & 15), 'security_stopped': bool(security & 16),
        'security_operation': name(operations, security >> 5), 'key_slot': slot & 7,
        'security_stop_reason': name(STOP_REASONS, slot >> 4) if security & 16 else None, 'expected_cfm': expected,
        'cfm_bytes': cfm_bytes, 'cfm_status': cfm_status,
        'supplicant_state': name(supplicant_states, supplicant & 15), 'queued_actions': supplicant >> 4,
        'head_action': ('key' if actions & 1 else 'eapol') if supplicant >> 4 else None,
        'head_in_flight': bool(actions & 2), 'port_pending': bool(actions & 4),
        'handshake_completed': bool(actions & 8), 'eapol_deferred': bool(actions & 16),
        'stop_site': site(stop_site), 'ms_mod_65536': ms}


PHASES = ['block-lo-read', 'block-hi-read', 'block-lo-write', 'block-hi-write', 'block-lo-verify', 'block-hi-verify',
          'enable-read', 'enable-write', 'enable-ready', 'pad-f2', 'pad-f1', 'settle', 'byte-mode', 'irq-read',
          'irq-write', 'function-irq-read', 'function-irq-write', 'credit', 'tx', 'rx-status', 'rx-length', 'rx',
          'parse', 'restore-pad', 'restore-settle', 'firmware-step', 'runtime-step', 'probe-read', 'probe-wake',
          'probe-awake', 'power-sleep', 'power-wake', 'power-awake', 'soft-read', 'soft-clear', 'setup-wake',
          'setup-awake', 'host-ready', 'host-byte-mode', 'host-wake', 'host-awake']
RECORD_KINDS = ['unclaimed', 'print', 'unsupported-data', 'malformed-unclaimed']
# enum aic8800_wifi_state and the Wi-Fi worker's phases (drivers/net/aic8800_wifi.c), for the trace's parse state.
WIFI_STATES = ['new', 'preparing', 'request', 'waiting', 'ready', 'scan-done', 'fault']
WIFI_PHASES = ['stack-start', 'fw-version', 'power', 'calibrate', 'mac', 'reset', 'version', 'me-config', 'channels',
               'channel-access', 'start', 'coex', 'add-if', 'scan', 'connect', 'disconnect', 'probe']


def decode_transport_trace(raw):
    """The transport trace (include/aic8800_fault_site.h): what the bus did after the last command write."""
    (tx_id, tx_flags, credit, tx_age_ms, rx_records, responses, data, data_cfms, others, aggregates, status_reads,
     last_id, phase, last_status, queued, kinds, held_type, data_cfm, irq_wakes, irq, slow_id, slow_ms) = struct.unpack(
        '<H2BHH6BH8BHH', raw[:TRACE_BYTES_28])
    records = queued & 15
    extra = {}
    if len(raw) == TRACE_BYTES:
        line, parse, wifi_phase = struct.unpack_from('<H2B', raw, TRACE_BYTES_28)
        state = parse & 15
        extra = {'dispatcher_fault_line': line or None, 'wifi_at_parse': {
            'state': WIFI_STATES[state] if state < len(WIFI_STATES) else state,
            'phase': WIFI_PHASES[wifi_phase] if wifi_phase < len(WIFI_PHASES) else wifi_phase,
            'station_held': bool(parse & 16), 'took_record': bool(parse & 32)} if parse & 128 else None}
    return {
        'tx_id': tx_id, 'tx_submitted': bool(tx_flags & 1), 'tx_completed': bool(tx_flags & 2),
        'data_write_after': bool(tx_flags & 4), 'irq_wait': bool(tx_flags & 8), 'record_held': bool(tx_flags & 16),
        'dispatcher_faulted': bool(tx_flags & 32),
        'credit': credit, 'tx_age_ms': tx_age_ms, 'rx_records': rx_records,
        'rx_by_kind': {'responses': responses, 'data': data, 'data_confirmations': data_cfms, 'other': others},
        'rx_aggregates': aggregates, 'status_reads': status_reads, 'rx_last_id': last_id,
        'phase': PHASES[phase] if phase < len(PHASES) else phase, 'last_status': last_status,
        'queued_events': queued >> 4, 'queued_records': records,
        'queued_record_kinds': [RECORD_KINDS[(kinds >> (2 * i)) & 3] for i in range(min(records, 4))],
        'held_type': None if held_type == 255 else held_type,
        'data_cfm': {'sent': bool(data_cfm & 1), 'retry': bool(data_cfm & 2), 'software_retry': bool(data_cfm & 4),
                     'acknowledged': bool(data_cfm & 8)},
        'interrupts': irq_wakes >> 4, 'wakes': irq_wakes & 15,
        'host_saw_sdio_latch': bool(irq & 1), 'controller_read': bool(irq & 2),
        'controller_sdio_latch': bool(irq & 4) if irq & 2 else None,
        'controller_sdio_unmasked': bool(irq & 8) if irq & 2 else None, 'gic_masked': bool(irq & 16),
        'slowest_confirmed_id': slow_id or None, 'slowest_confirmation_ms': slow_ms if slow_id else None, **extra}


def decode_stall_crumbs(esr, elr, far):
    """The stalled upload's board failure (apps/os/board-radio.c stall_fail, site 0x90c): the owner's last three samples of
    the stack's pools, newest first (250 ms apart), and the lowest free network buffer count, from the breadcrumbs' ESR,
    ELR and FAR words. Images through run f3522ea6 held MM_GET_STA_INFO answers here instead."""
    if esr & 0xfff != 0x90c or esr >> 12 & 15 != 1:
        raise ValueError('not the stalled upload failure')
    bits = far | elr << 32 | (esr >> 16 & 0xff) << 64
    def sample(word):
        return {'free_network_buffers': word & 0x7ff, 'frames_sent_since_upload': (word >> 11) * 8}
    return {'lowest_free_network_buffers_at_least': (esr >> 24 & 127) * 16,
            'newest_first': [sample(bits >> 24 * i & 0xffffff) for i in range(3)]}


if __name__ == '__main__':
    import json
    print(json.dumps(decode(bytes.fromhex(sys.stdin.read().strip()) if len(sys.argv) < 2 else open(sys.argv[1], 'rb').read()),
                     indent=2))
