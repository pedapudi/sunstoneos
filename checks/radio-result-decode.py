#!/usr/bin/env python3
"""Decode a radio result record that a board run returned (entry 1793742152141316018-59ac4fd1, port 3-1): the
first-run guard refused with PG reading 1.8 V while BLDO5 was off, before any write. The record is the 232
bytes the descriptor named, unchanged."""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import radio_result

RECORD = bytes.fromhex(
    '373333524144523102000000e8000000e80000002c000000010000000100000002000000070000005055150180f90f02'
    'aaaa0a000e00000000ff1703a05a320007ffe4010000000013b80d0240771b0014b80d0340771b000400000007000000'
    '000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000'
    '000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000'
    '00000000000000000000000000000000000000000700310400000000000000000000000000000000')

IDENTITY_RECORD = bytes.fromhex(
    '373333524144523102000000e8000000e80000002c0000000600000000000000000000000f0000005055150180f90f02'
    'aaaa0a000e00000000ff1703a05a320007ffe4010000000013bc0d0340771b0014bc0d0340771b000400000022000000'
    '00ffffa0000030000b390000020000000300000004000000030000001f0000000000000000000000a1c8820000010000'
    'a1c8820007010000a1c88201070100000000000000000000000000000000000000000000000000000000000000000000'
    '0000000000000000208807fb21080000000000000000000000000000000000000000000000000000')


def main():
    assert radio_result.record_length(RECORD[:radio_result.HEAD_BYTES]) == len(RECORD)
    r = radio_result.decode(RECORD)
    assert r['failed'] and r['failed_at'] == 'guard' and r['stage'] == 'rails-observed'
    assert not r['orderly_shutdown']['matched']  # a failed run takes the failure shutdown path, never the orderly one
    assert r['guard'] == {'asked': True, 'observed': True, 'refused': True}
    # BLDO5 was off, so the power-on was needed; no write ran (stage never reached 'powered').
    assert r['bldo5_needs_power_on'] and not r['bldo5_already_on'] and not r['failure_shutdown']['ran']
    assert r['platform_failure']['guard_refusal'] == {'code': 0x431, 'pg_bits': 3, 'unmet': ['pg']}
    assert r['platform_failure']['stage'] == 7 and r['platform_failure']['source'] == 'platform'
    # The board read 1.8 V for PG and PM with BLDO5 off (enable byte 0xb8, selector 13).
    assert r['pad_power']['pg'] == '1.8V' and r['pad_power']['pm'] == '1.8V' and r['pad_power']['gpio_val'] == 0x020ff980
    bldo5 = [x for x in r['rails'] if x['rail'] == 'bldo5'][0]
    assert not bldo5['enabled'] and bldo5['selector'] == 13 and bldo5['enable_byte'] == 0xb8
    assert r['identity'] == {'chip_word': 0, 'subrevision_word': 0} and not r['scan']['aps']
    assert r['firmware'] is None
    # Firmware progress words (offsets 208 and 228): state waiting (5), phase table (2), 1,234 ms, 2,000 pairs, 512 bytes.
    import struct
    raw = bytearray(RECORD)
    struct.pack_into('<I', raw, 208, 5 | 2 << 8 | 1234 << 16)
    struct.pack_into('<I', raw, 228, 512 | 2000 << 19)
    f = radio_result.decode(bytes(raw))['firmware']
    assert f == {'state': 'waiting', 'error': 0, 'phase': 'table', 'last_confirmation_ms_mod_65536': 1234,
                 'image_bytes_sent': 512, 'table_pairs_done': 2000}, f
    # Records already captured decode as they were written: the identity-stage run's record (entry
    # 1793750775070389039-2a278fd8) is stage 'identified', with the module's words, not 'firmware'.
    # The SD controller in the function records' pad bytes: nothing recorded in a record before it was kept; the peak
    # FIFO level, the longest read and a data CRC fault on a 12-block CMD53 read with the FIFO full, when it is.
    assert r['sdio'] == {'peak_fifo_words': 0, 'largest_read_blocks': 0, 'fault': None}, r['sdio']
    hosted = bytearray(RECORD)
    packed = struct.pack('<2I3H2B', 0x400000a4, 0x0801ad09, 2048, 6144, 1024, 12, 6 | 16 | 64)
    for k in range(8):
        hosted[136 + 8 * k + 6:136 + 8 * k + 8] = packed[2 * k:2 * k + 2]
    h = radio_result.decode(bytes(hosted))
    assert h['sdio'] == {'peak_fifo_words': 1024, 'largest_read_blocks': 12, 'fault': {
        'error': 'controller', 'cmd53': True, 'response_seen': True, 'write': False, 'transferred': 2048,
        'bytes': 6144, 'rint': 0x400000a4, 'rint_errors': ['data-crc'], 'status': 0x0801ad09, 'fifo_full': True,
        'fifo_level': 1024}}, h['sdio']
    assert h['card'] == r['card']
    i = radio_result.decode(IDENTITY_RECORD)
    assert i['stage'] == 'identified' and i['stage_code'] == 6 and not i['failed'] and i['firmware'] is None
    assert i['identity'] == {'chip_word': 0xfb078820, 'subrevision_word': 0x821}
    # The association tail: flags bit 9 of the head, 48 bytes after the access point list, no text field.
    head_flags = struct.unpack_from('<I', RECORD, 36)[0]
    tail = struct.pack('<12I', 6, 6, 0, 2, 9, 4, 4, 0x3f, 2, 2437 | (0x10000 * 0xffd7), 15000, 15900)
    a = bytearray(RECORD)
    struct.pack_into('<I', a, 36, head_flags | 512)
    struct.pack_into('<I', a, 12, len(RECORD) + 48)
    wire = bytes(a) + tail
    assert radio_result.record_length(wire[:radio_result.HEAD_BYTES]) == len(wire)
    assoc = radio_result.decode(wire)['association']
    assert assoc == {'stage': 'authorized', 'link': 'secured', 'status_code': 0, 'supplicant_state': 2, 'rsn_state': 9,
                     'eapol_received': 4, 'eapol_sent': 4, 'entropy_unqualified': True, 'ssid_matched': True,
                     'rsn_psk_ccmp': True, 'target_built': True, 'entropy_ready': True, 'credential_present': True,
                     'entropy_failed': False, 'firmware_offers_5ghz': False, 'ssid_heard_on_5ghz': False, 'expected_width_mhz': 20, 'candidates': 2, 'frequency_mhz': 2437, 'rssi_dbm': -41,
                     'ms_connect_mod_65536': 15000, 'ms_authorized_mod_65536': 15900}, assoc
    assert 'ce_entropy' not in assoc
    # Association tail with CE interrupt stats (flags bit 11): 9 blocks, 9 IRQs, 10 wait wakes, 0 deadline wakes.
    ce_flags = 0x3f | (1 << 11) | (9 << 12) | (9 << 17) | (10 << 22) | (0 << 27)
    tail_ce = struct.pack('<12I', 6, 6, 0, 2, 9, 4, 4, ce_flags, 2, 2437 | (0x10000 * 0xffd7), 15000, 15900)
    assoc_ce = radio_result.decode(bytes(a) + tail_ce)['association']
    assert assoc_ce['ce_entropy'] == {'blocks': 9, 'irqs': 9, 'wait_wakes': 10, 'wait_deadline_wakes': 0}, assoc_ce
    assert radio_result.decode(RECORD)['association'] is None
    # An access point entry holds BSSID, RSSI, frequency and channel. An entry with an SSID length or SSID bytes is
    # refused, and the error names no byte of it.
    entry = bytes.fromhex('021122334455') + bytes([0, 0xc3]) + struct.pack('<H2B', 2437, 6, 0) + bytes(32)
    listed = bytearray(RECORD)
    struct.pack_into('<I', listed, 12, len(RECORD) + len(entry))
    struct.pack_into('<I', listed, 216, 1)
    assert radio_result.decode(bytes(listed) + entry)['scan']['aps'] == [
        {'bssid': '02:11:22:33:44:55', 'frequency_mhz': 2437, 'channel': 6, 'rssi_dbm': -61}]
    # The scan counts (flags bit 10) follow the list: 3 sightings, firmware count 12, 2 merges, 4 set aside.
    counted = bytearray(listed)
    struct.pack_into('<I', counted, 12, len(RECORD) + len(entry) + 16)
    struct.pack_into('<I', counted, 36, head_flags | 1024)
    scan = radio_result.decode(bytes(counted) + entry + struct.pack('<4I', 3, 12, 2, 4))['scan']
    assert (scan['sightings'], scan['firmware_reported'], scan['merges'], scan['set_aside']) == (3, 12, 2, 4), scan
    try:
        radio_result.decode(bytes(counted) + entry + struct.pack('<4I', 3, 12, 1, 4))
    except ValueError:
        pass
    else:
        raise SystemExit('scan counts that disagree with the listed count were accepted')
    # Version 3 with every section: scan counts, the association tail, then the RSN summary (flags bit 11). The
    # summary is the stage-1 refusal shape: a WPA/WPA2 mixed element, TKIP group, CCMP and TKIP pairwise, PSK.
    full = bytearray(listed)
    struct.pack_into('<I', full, 8, 3)
    struct.pack_into('<I', full, 12, len(RECORD) + len(entry) + 16 + 48 + 16)
    struct.pack_into('<I', full, 36, head_flags | 1024 | 512 | 2048)
    rsn = struct.pack('<3BbHH2I', 4, 2, 1 | 8 | 16, -1, 1, 0, 1 << 4 | 1 << 2, 1 << 2)
    decoded = radio_result.decode(bytes(full) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn)
    assert decoded['association']['stage'] == 'authorized' and decoded['scan']['merges'] == 2
    assert decoded['rsn'] == {'check': 'group-not-ccmp', 'element_found': True, 'other_oui': False, 'malformed': False,
                              'parse_result': -1, 'version': 1, 'group': 'TKIP', 'pairwise': ['TKIP', 'CCMP-128'],
                              'akm': ['PSK'], 'capabilities': 0, 'mfp_capable': False, 'mfp_required': False}, decoded['rsn']
    # The fault site section (flags bit 12) follows the RSN summary; it holds codes only. The values are the
    # aic8800-supplicant key-timeout case: a key add whose confirmation never came.
    faulted = bytearray(full)
    struct.pack_into('<I', faulted, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 16)
    struct.pack_into('<I', faulted, 36, head_flags | 1024 | 512 | 2048 | 4096)
    site = struct.pack('<H4BH4BHH', 0x4056, 10, 0x34, 0x12, 1 << 4, 37, 0, 0, 0x25, 0xb, 0x4031, 1234)
    decoded = radio_result.decode(bytes(faulted) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn + site)
    assert decoded['rsn']['group'] == 'TKIP', decoded['rsn']
    assert decoded['fault_site'] == {
        'transport_site': {'file': 'aic8800_sdio_transport.c', 'line': 0x56}, 'transport_error': 'data',
        'data_state': 'fault', 'data_error': 'transport', 'security_state': 'waiting', 'security_stopped': True,
        'security_operation': 'add', 'key_slot': 0, 'security_stop_reason': 'deadline', 'expected_cfm': 37, 'cfm_bytes': 0, 'cfm_status': 0,
        'supplicant_state': 'fault', 'queued_actions': 2, 'head_action': 'key', 'head_in_flight': True,
        'port_pending': False, 'handshake_completed': True, 'eapol_deferred': False,
        'stop_site': {'file': 'aic8800_sdio_transport.c', 'line': 0x31}, 'ms_mod_65536': 1234}, decoded['fault_site']
    assert not any(word in key for key in decoded['fault_site'] for word in ('bssid', 'frequency', 'rssi', 'ssid'))
    assert decoded['transport_trace'] is None
    # The transport trace (flags bit 13) follows the fault site: a key add written and completed, then nothing read.
    traced = bytearray(faulted)
    struct.pack_into('<I', traced, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 16 + 28)
    struct.pack_into('<I', traced, 36, head_flags | 1024 | 512 | 2048 | 4096 | 8192)
    trace = struct.pack('<H2BHH6BH8BHH', 36, 1 | 2 | 8, 4, 1000, 0, 0, 0, 0, 0, 0, 1, 0, 19, 0, 0x01, 0, 255, 0x09,
                        0x01, 2 | 8, 0, 0)
    decoded = radio_result.decode(bytes(traced) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn + site + trace)
    assert decoded['fault_site']['expected_cfm'] == 37 and decoded['rsn']['group'] == 'TKIP', decoded
    assert decoded['transport_trace'] == {
        'tx_id': 36, 'tx_submitted': True, 'tx_completed': True, 'data_write_after': False, 'irq_wait': True,
        'record_held': False, 'dispatcher_faulted': False, 'credit': 4, 'tx_age_ms': 1000, 'rx_records': 0,
        'rx_by_kind': {'responses': 0, 'data': 0, 'data_confirmations': 0, 'other': 0}, 'rx_aggregates': 0,
        'status_reads': 1, 'rx_last_id': 0, 'phase': 'rx-status', 'last_status': 0, 'queued_events': 0,
        'queued_records': 1, 'queued_record_kinds': ['unclaimed'], 'held_type': None,
        'data_cfm': {'sent': True, 'retry': False, 'software_retry': False, 'acknowledged': True},
        'interrupts': 0, 'wakes': 1, 'host_saw_sdio_latch': False, 'controller_read': True,
        'controller_sdio_latch': False, 'controller_sdio_unmasked': True, 'gic_masked': False,
        'slowest_confirmed_id': None, 'slowest_confirmation_ms': None}, decoded['transport_trace']
    # Version 10 grows the trace to 32 bytes: the dispatcher's fault line, and the Wi-Fi worker as the held record reached
    # it, here a scan result it did not take while it waited in the scan phase with no station event held.
    v10 = bytearray(traced)
    struct.pack_into('<I', v10, 8, 10)
    struct.pack_into('<I', v10, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 16 + 32)
    decoded = radio_result.decode(bytes(v10) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn + site + trace +
                                  struct.pack('<H2B', 84, 3 | 128, 13))
    assert decoded['fault_site']['expected_cfm'] == 37 and decoded['rsn']['group'] == 'TKIP', decoded
    assert decoded['transport_trace']['tx_id'] == 36 and decoded['transport_trace']['dispatcher_fault_line'] == 84 and \
        decoded['transport_trace']['wifi_at_parse'] == {'state': 'waiting', 'phase': 'scan', 'station_held': False,
                                                         'took_record': False}, decoded['transport_trace']
    # Authorized: the trace alone, after the RSN summary, naming the slowest confirmation (a key add, 5.9 s).
    alone = bytearray(full)
    struct.pack_into('<I', alone, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 28)
    struct.pack_into('<I', alone, 36, head_flags | 1024 | 512 | 2048 | 8192)
    slow = trace[:-4] + struct.pack('<HH', 36, 5900)
    decoded = radio_result.decode(bytes(alone) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn + slow)
    assert decoded['fault_site'] is None and decoded['rsn']['group'] == 'TKIP', decoded
    assert decoded['transport_trace']['slowest_confirmed_id'] == 36 and \
        decoded['transport_trace']['slowest_confirmation_ms'] == 5900, decoded['transport_trace']
    assert not any(word in key for key in decoded['transport_trace'] for word in ('bssid', 'frequency', 'rssi', 'ssid'))
    assert decoded['address'] is None
    # The address stage (flags bit 14): the DHCP and DNS section, last, after the trace. Counts, codes and times only.
    addressed = bytearray(alone)
    struct.pack_into('<I', addressed, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 28 + 64)
    struct.pack_into('<I', addressed, 36, head_flags | 1024 | 512 | 2048 | 8192 | 16384)
    # One unanswered attempt issued again: two lookups, one retry, no frame discarded.
    section = struct.pack('<I8H7IH6BIHBB', 1 | 2 | 4 | 8 | 16 | 32 | 128 | 256 | 512 | 1024, 1, 1, 1, 1, 0, 1, 1, 0,
                          250, 262, 263, 271, 300, 318, 86400, 1, 0, 2, 1, 2, 1, 0, 41, 9, 1, 1)
    counts = struct.pack('<4I', 3, 12, 2, 4)
    decoded = radio_result.decode(bytes(addressed) + entry + counts + tail + rsn + slow + section)
    a = decoded['address']
    assert decoded['transport_trace']['slowest_confirmed_id'] == 36 and decoded['rsn']['group'] == 'TKIP', decoded
    assert a['dhcp'] == {'discover': {'sent': 1, 'first_ms': 250}, 'offer': {'received': 1, 'first_ms': 262},
                         'request': {'sent': 1, 'first_ms': 263}, 'ack': {'received': 1, 'naks': 0, 'first_ms': 271},
                         'lease_seconds': 86400, 'address_private': True, 'router': True, 'router_private': True,
                         'offer_ack_address_match': True, 'offer_ack_server_match': True, 'hostname_sent': False,
                         'dns_servers': 2, 'lease_published': True}, a['dhcp']
    assert a['dns'] == {'queries': 1, 'responses': 1, 'query_ms': 300, 'response_ms': 318, 'time_ms': 18, 'id_matched': True,
                        'rcode': 'no-error', 'answers': 1, 'lookups': 2, 'retries': 1}, a['dns']
    assert a['tx_dropped'] == 0, a
    assert a['resolve'] == {'reply': 'ok', 'address_returned': True} and a['dhcp_stopped'] and not a['deadline_passed'], a
    # Placement: the IP task's wakes and the cores it and the radio owner ran on, one list entry per mask bit.
    assert a['ip_task'] == {'wakes': 41, 'empty_wakes': 9, 'cores': [0]} and a['owner_cores'] == [0], a
    placed = radio_result.decode(bytes(addressed) + entry + counts + tail + rsn + slow + section[:-2] + bytes([0x24, 0x81]))
    assert placed['address']['ip_task']['cores'] == [2, 5] and placed['address']['owner_cores'] == [0, 7], placed['address']
    # A refused request: one NAK, no ACK fields, no DNS exchange, the resolve's reply address-lost.
    nak = struct.pack('<I8H7IH6BIHBB', 0, 2, 1, 1, 0, 1, 0, 0, 0, 250, 262, 263, 270, 0, 0, 0, 0, 0, 0, 7, 0, 0, 0, 30, 12, 1, 1)
    a = radio_result.decode(bytes(addressed) + entry + counts + tail + rsn + slow + nak)['address']
    assert a['dhcp']['ack'] == {'received': 0, 'naks': 1, 'first_ms': 270} and a['dhcp']['lease_seconds'] is None and \
        a['dns']['rcode'] is None and a['dns']['time_ms'] is None and a['resolve']['reply'] == 'address-lost', a
    # The section holds counts, codes, flags and times: every value is a number, a flag, a code name or None, and no
    # field names an address, MAC or host name.
    def values(value):
        return [w for v in value.values() for w in (values(v) if isinstance(v, dict) else v if isinstance(v, list) else [v])]
    assert all(v is None or isinstance(v, (bool, int)) or v in radio_result.NET_RESULTS + radio_result.DNS_RCODES
               for v in values(a)), a
    def keys(value):
        return [k for k, v in value.items() for k in [k] + (keys(v) if isinstance(v, dict) else [])]
    assert not any(word in key for key in keys(a) for word in ('mac', 'gateway_address', 'server_address', 'host_name', 'ip_address', 'address_value')), keys(a)
    try:
        radio_result.decode(bytes(addressed) + entry + counts + tail + rsn + slow + section[:-4])
    except ValueError:
        pass
    else:
        raise SystemExit('a truncated address section was accepted')
    # The data stage (flags bit 15): the exchange's section, last, after the address section. Counts, codes and times only.
    exchanged = bytearray(addressed)
    struct.pack_into('<I', exchanged, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 28 + 64 + 36)
    struct.pack_into('<I', exchanged, 36, head_flags | 1024 | 512 | 2048 | 8192 | 16384 | 32768)
    prior = bytes(exchanged) + entry + counts + tail + rsn + slow + section
    done = radio_result.decode(prior + struct.pack('<6IiHHBBBB', 1048576, 1320, 720, 41000, 95000, 8000000, 0, 200, 1, 6, 0,
                                                   108, 3))
    assert done['address'] == radio_result.decode(bytes(addressed) + entry + counts + tail + rsn + slow + section)['address']
    assert done['data'] == {'step': 'done', 'complete': True, 'malformed': False, 'status_not_200': False, 'excess': False,
                            'deadline_passed': False, 'local_peer': False, 'asked_local': False, 'heard_local': False,
                            'rejoined': False, 'failure': None, 'stack_result': None, 'http_status': 200,
                            'header_bytes': 1320, 'body_bytes': 1048576, 'receives': 720, 'connect_ms': 41.0,
                            'first_byte_ms': 95.0, 'body_ms': 8000.0, 'throughput_kbit_s': 1048.6,
                            'rx_rate_mbit_s': 54.0, 'rx_dropped': 3}, done['data']
    # A receive that timed out after part of the body: the failure and its stack result, no throughput.
    cut = radio_result.decode(prior + struct.pack('<6IiHHBB2x', 5000, 1320, 6, 41000, 95000, 0, -11, 200, 0, 5, 4))['data']
    assert cut['failure'] == 'timeout' and cut['stack_result'] == -11 and cut['step'] == 'close' and \
        cut['throughput_kbit_s'] is None and not cut['complete'], cut
    # The local peer's exchange (flags bits 5 to 7): the peer answered an ask the stack took.
    local = radio_result.decode(prior + struct.pack('<6IiHHBBBB', 4194304, 0, 2850, 49000, 13000, 2600000, 0, 0,
                                                    1 | 32 | 64 | 128, 6, 0, 108, 0))['data']
    assert local['local_peer'] and local['asked_local'] and local['heard_local'] and local['complete'] and \
        local['http_status'] is None and local['throughput_kbit_s'] == 12905.6 and local['rx_rate_mbit_s'] == 54.0, local
    # Flags bit 9: the link was lost while the stage ran and the station rejoined; a loss without it had not.
    rejoined = radio_result.decode(prior + struct.pack('<6IiHHBBBB', 4194304, 0, 2850, 49000, 13000, 2600000, 0, 0,
                                                       1 | 32 | 64 | 128 | 512, 6, 0, 108, 0))['data']
    assert rejoined['rejoined'] and rejoined['complete'] and not local['rejoined'], rejoined
    # Flags bit 8: the rate byte is in Mbit/s, so an HE or HT rate past 127.5 Mbit/s reads as its value.
    rated = radio_result.decode(prior + struct.pack('<6IiHHBBBB', 4194304, 0, 2850, 49000, 13000, 2600000, 0, 0,
                                                    1 | 32 | 256, 6, 0, 143, 0))['data']
    assert rated['rx_rate_mbit_s'] == 143, rated
    # Version 5 images left the rate and drop bytes as zero padding: no rate is recorded.
    assert cut['rx_rate_mbit_s'] is None and cut['rx_dropped'] == 0, cut
    assert all(v is None or isinstance(v, (bool, int, float)) or v in radio_result.NET_RESULTS + radio_result.DATA_STEPS
               for v in cut.values()), cut
    try:
        radio_result.decode(prior + bytes(32))
    except ValueError:
        pass
    else:
        raise SystemExit('a truncated data section was accepted')
    # The data stage's time split (flags bit 16, version 6), after the data section. A 4,178 ms window with 1,048,576
    # body bytes: 400 ms of copy over 262,144 words, waits on the card, the chip, scheduling and other wakes.
    timed = bytearray(exchanged)
    struct.pack_into('<I', timed, 8, 6)
    struct.pack_into('<I', timed, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 28 + 64 + 36 + 60)
    struct.pack_into('<I', timed, 36, head_flags | 1024 | 512 | 2048 | 8192 | 16384 | 32768 | 65536)
    body = struct.pack('<6IiHHBBBB', 1048576, 1320, 720, 41000, 95000, 8000000, 0, 200, 1, 6, 0, 108, 3)
    split = radio_result.decode(bytes(timed) + entry + counts + tail + rsn + slow + section + body + struct.pack(
        '<15I', 8000000, 400000, 262144, 4096, 1024, 3000, 700, 2100, 1000000, 3000000, 1600000, 600000, 6000, 2000, 5))
    assert split['data'] == done['data'] and split['address'] == done['address'], split['data']
    t = split['timing']
    assert t['window_ms'] == 8000 and t['parts_ms'] == {'copy': 400, 'card': 1000, 'idle': 3000, 'sched': 1600,
                                                        'other_wait': 600, 'owner_rest': 1400}, t
    assert t['parts_share']['idle'] == 0.375 and t['without_part_kbit_s']['idle'] == round(1048.6 * 8 / 5, 1), t
    assert t['copy'] == {'words': 262144, 'ns_per_word': 1525.9, 'cycles_per_word': 2737.4, 'mbyte_s': 2.62,
                         'card_bus_ms': 83.9}, t['copy']
    assert t['polls'] == {'with_data': 4096, 'cap_ends': 1024, 'empty_ends': 3000, 'done_ends': 72,
                          'bytes_per_poll': 256.0}, t['polls']
    assert t['reads'] == {'count': 700, 'blocks': 2100, 'blocks_per_read': 3.0}, t['reads']
    assert t['wakes'] == {'irq': 6000, 'other': 2000, 'budget_ends': 5, 'bytes_per_wake': 131.1,
                          'sched_us_per_irq_wake': 266.7}, t['wakes']
    assert radio_result.decode(prior + body)['timing'] is None
    # The owner's flow section (flags bit 17, version 7), after the time split and last: a stall of 2.5 s with frames
    # queued and the frame held at the frame cap, the transport's counts, and its power control: awake at setup, not at
    # the runtime's start, one wake missed, six sleeps.
    flowed = bytearray(timed)
    struct.pack_into('<I', flowed, 8, 7)
    struct.pack_into('<I', flowed, 12, len(RECORD) + len(entry) + 16 + 48 + 16 + 28 + 64 + 36 + 60 + 80)
    struct.pack_into('<I', flowed, 36, head_flags | 1024 | 512 | 2048 | 8192 | 16384 | 32768 | 65536 | 131072)
    timing = struct.pack('<15I', 8000000, 400000, 262144, 4096, 1024, 3000, 700, 2100, 1000000, 3000000, 1600000,
                         600000, 6000, 2000, 5)
    flow = struct.pack('<16I16B', 900, 400, 500, 3000, 20, 7, 1, 0, 12, 16 | 20 << 8 | 16 << 16 | 6 << 24, 0x00020200, 2500000,
                       0x00050210, 2600000, 2500000, 30000, 100, 2, 127, 1 | 2 | 4 | 3 << 3, 2, 1, 2, 90, 9, 9, 0, 1, 3, 8, 15, 1 | 2 | 8)
    f = radio_result.decode(bytes(flowed) + entry + counts + tail + rsn + slow + section + body + timing + flow)
    assert f['timing'] == split['timing'] and f['data'] == split['data'], f['timing']
    assert f['flow'] == {
        'passes': {'all': 900, 'with_tx': 400, 'with_rx': 500, 'last_tx': 1, 'last_rx': 3, 'max_tx': 8, 'max_rx': 15},
        'credit': {'reads': 3000, 'last': 100, 'lowest': 2, 'pool': 127, 'holds_reserve': 20, 'holds_cap': 7,
                   'last_hold': 'frame-cap', 'in_use': 16, 'in_use_max': 20, 'cap': 16, 'longest_hold_us': 2500000},
        'probe': {'before': [0, 2, 2, 0], 'after': [0x10, 2, 5, 0], 'woke': True, 'answered': True, 'wake_reads': 3},
        'queues': {'depth': 9, 'refused': 0, 'expired': 1, 'room_posts': 12, 'tcp_waits_for_room': True},
        'power': {'awake_at_setup': True, 'awake_at_runtime_start': False, 'wake_missed': True, 'sleeps': 6},
        'owner': {'longest_wait_us': 2600000, 'longest_wait_with': 'frame-held-for-buffers',
                  'last_wait_with': 'nothing-queued', 'longest_stall_us': 2500000,
                  'stall_credit': 90, 'stall_hold': 'frame-cap', 'stall_depth': 9, 'longest_rx_gap_us': 30000}}, f['flow']
    assert split['flow'] is None
    # The host timeout section (flags bit 21), the last: a 512-byte read accepted at 1,000,000 us with 100 ms allowed,
    # found 150 ms past its deadline by a check whose previous reading was 240 ms earlier; the controller had finished it
    # (data-over in RINT) and no stop had been requested.
    timed_out = bytearray(flowed)
    struct.pack_into('<I', timed_out, 12, struct.unpack_from('<I', flowed, 12)[0] + 80)
    struct.pack_into('<I', timed_out, 36, struct.unpack_from('<I', flowed, 36)[0] | 2097152)
    capture = struct.pack('<6Q8I', 1000000, 1100000, 1250000, 1010000, 0, 20000000, 0x4000002c, 0x106, 0x2, 0xbfce,
                          512, 512, 0x40000000, 4 | 4096 | 16384 | 27 << 16)
    h = radio_result.decode(bytes(timed_out) + entry + counts + tail + rsn + slow + section + body + timing + flow + capture)
    assert h['flow'] == f['flow'] and h['phases'] is None
    assert h['host_timeout'] == {
        'submitted_us': 1000000, 'deadline_us': 1100000, 'at_us': 1250000, 'seen_us': 1010000, 'allowed_us': 100000,
        'late_us': 150000, 'unseen_us': 240000, 'stop_deadline_us': None, 'transport_deadline_us': 20000000, 'host_state': 'active',
        'stop_requested': False, 'stop_phase': 0, 'response_seen': True, 'dma_received': False, 'registers_read': True,
        'platform_stage': 27, 'rint': 0x4000002c, 'command_done': True, 'data_over': True, 'rint_errors': [],
        'status': 0x106, 'fifo_level': 0, 'idst': 2, 'imask': 0xbfce, 'card_bytes': 512, 'fifo_bytes': 512,
        'descriptor': 0x40000000}, h['host_timeout']
    assert f['host_timeout'] is None
    # The scan skips (flags bit 20), before the host timeout: one result too short, two on an unconfigured channel and
    # one of another frame type; the last on 2417 MHz, band 0, 54 bytes.
    skipped = bytearray(timed_out)
    struct.pack_into('<I', skipped, 12, struct.unpack_from('<I', timed_out, 12)[0] + 24)
    struct.pack_into('<I', skipped, 36, struct.unpack_from('<I', timed_out, 36)[0] | 1048576)
    skips = struct.pack('<4I2H2B2x', 1, 2, 0, 1, 2417, 54, 0, 1)
    k = radio_result.decode(bytes(skipped) + entry + counts + tail + rsn + slow + section + body + timing + flow + skips + capture)
    assert k['scan_skips'] == {'by_reason': {'short': 1, 'channel': 2, 'elements': 0, 'other': 1},
                               'last': {'reason': 'channel', 'frequency_mhz': 2417, 'band': 0, 'bytes': 54}}, k['scan_skips']
    assert k['host_timeout'] == h['host_timeout'] and k['flow'] == f['flow'] and h['scan_skips'] is None
    # The queue limit (flags bit 22), before the scan skips: 40 marks, 38 confirmed, 1 lost, 12 holds, the limit from
    # 12,288 to 49,152 bytes and 24,576 at the record, the longest sojourn 9 ms; two samples kept of every other update.
    queued = bytearray(skipped)
    struct.pack_into('<I', queued, 12, struct.unpack_from('<I', skipped, 12)[0] + 548)
    struct.pack_into('<I', queued, 36, struct.unpack_from('<I', skipped, 36)[0] | 4194304)
    queue = struct.pack('<8I2H', 40, 38, 1, 12, 12288, 49152, 24576, 9000, 2, 2) + \
        struct.pack('<3H2B', 1000, 192, 350, 1, 0) + struct.pack('<3H2B', 1010, 384, 420, 0, 0) + bytes(62 * 8)
    q = radio_result.decode(bytes(queued) + entry + counts + tail + rsn + slow + section + body + timing + flow + queue +
                            skips + capture)
    assert q['queue'] == {'markers': 40, 'confirmed': 38, 'lost': 1, 'holds': 12, 'limit_min': 12288,
                          'limit_max': 49152, 'limit': 24576, 'sojourn_max_us': 9000, 'stride': 2,
                          'samples': [{'ms': 1000, 'limit_bytes': 12288, 'sojourn_us': 3500, 'held': True},
                                      {'ms': 1010, 'limit_bytes': 24576, 'sojourn_us': 4200, 'held': False}]}, q['queue']
    assert q['scan_skips'] == k['scan_skips'] and q['host_timeout'] == h['host_timeout'] and k['queue'] is None
    assert radio_result.decode(bytes(full) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn)['fault_site'] is None
    struct.pack_into('<I', full, 8, max(radio_result.VERSIONS) + 1)
    try:
        radio_result.decode(bytes(full) + entry + struct.pack('<4I', 3, 12, 2, 4) + tail + rsn)
    except ValueError:
        pass
    else:
        raise SystemExit('a record version the decoder does not know was accepted')
    for named in (entry[:6] + bytes([4]) + entry[7:], entry[:12] + b'case' + entry[16:]):
        try:
            radio_result.decode(bytes(listed) + named)
        except ValueError as error:
            assert 'case' not in str(error)
        else:
            raise SystemExit('an access point entry with SSID bytes was accepted')
    try:
        radio_result.decode(wire[:-4])
    except ValueError:
        pass
    else:
        raise SystemExit('a truncated association tail was accepted')
    print('PASS radio result decode: guard refusal with PG at 1.8 V and BLDO5 off, firmware progress, the association tail, the address section, the data section, its time split, the owner flow section, the queue limit, the scan skips and the host timeout')


if __name__ == '__main__':
    main()
