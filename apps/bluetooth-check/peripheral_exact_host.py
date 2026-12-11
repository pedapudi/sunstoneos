"""Decode the returning LE peripheral's exact-interval stream receipt."""
import struct

RADIO_BLUETOOTH_BYTES = 232  # ss_radio_status and ss_bluetooth_status.
PERIPHERAL = struct.Struct('<16I3Q')
EXACT = struct.Struct('<3Q7I11H6B')
STREAM_BYTES = 65536
STREAM_COUNT = 269  # 268 values of 244 octets and one of 144.
TICKS_PER_SECOND = 24000000  # A733 system counter.


def decode(payload):
    exact_offset = RADIO_BLUETOOTH_BYTES + PERIPHERAL.size
    if len(payload) != exact_offset + EXACT.size:
        raise ValueError('Invalid exact LE peripheral receipt size.')
    _stage, radio_failed, radio_done, _reserved, bluetooth_state = struct.unpack_from('<5I', payload)
    (advertise_start, advertise_done, connected, mtu, _writes, _matches, _deferred_reads, _deferred_writes,
     _deferred_matches, _notify_ccc, _indicate_ccc, _notify, _indicate, disconnect, error, parameters_updated,
     advertise_us, connect_us, exchange_us) = PERIPHERAL.unpack_from(payload, RADIO_BLUETOOTH_BYTES)
    (write_first_ticks, write_last_ticks, notify_us, writes, write_matches, write_bytes, notifications, notify_bytes,
     start_generation, end_generation, initial, initial_latency, start, start_latency, end, end_latency, applied,
     update_latency, update_status, tx_octets, rx_octets, tx_phy, rx_phy, method, started, closed,
     method_status) = EXACT.unpack_from(payload, exact_offset)
    span = write_last_ticks - write_first_ticks
    return {
        'radio_done': radio_done == 1 and not radio_failed, 'bluetooth_ready': bluetooth_state == 1,
        'advertising': {'start_status': advertise_start, 'done_status': advertise_done, 'start_us': advertise_us},
        'connected': bool(connected), 'initial_att_mtu': mtu, 'exchange_us': exchange_us, 'connect_us': connect_us,
        'disconnect_reason': disconnect, 'error': error, 'parameters_updated': parameters_updated,
        'exact_interval': {
            'initial_ms': initial * 1.25, 'initial_latency': initial_latency,
            'start_ms': start * 1.25, 'start_latency': start_latency, 'start_generation': start_generation,
            'end_ms': end * 1.25, 'end_latency': end_latency, 'end_generation': end_generation,
            'requested': bool(method), 'applied_ms': applied * 1.25, 'applied_latency': update_latency,
            'update_status': update_status, 'method_status': method_status,
            'method': {0: None, 1: 'hci', 2: 'l2cap', 0xff: 'pending'}.get(method, 'unknown'),
            'started': bool(started), 'closed': bool(closed),
        },
        'transport': {'tx_phy': tx_phy, 'rx_phy': rx_phy, 'tx_octets': tx_octets, 'rx_octets': rx_octets},
        'stream': {
            'writes': writes, 'write_matches': write_matches, 'write_bytes': write_bytes,
            'write_span_ticks': span, 'write_first_ticks': write_first_ticks,
            'write_payload_bytes_per_second': ((write_bytes - 244) * TICKS_PER_SECOND / span) if span > 0 else None,
            'notifications': notifications, 'notification_bytes': notify_bytes, 'notification_post_us': notify_us,
        },
    }


def expected(values):
    """Observe setup, the complete stream, and normal peer disconnection."""
    return {
        'radio_done': True, 'bluetooth_ready': True, 'connected': True, 'disconnect_reason': 0x13, 'error': 0,
        'advertising': {'start_status': 0, 'done_status': 0},
        'exact_interval': {'start_ms': 7.5, 'start_latency': 0, 'end_ms': 7.5, 'end_latency': 0,
                           'started': True, 'closed': True},
        'transport': {'tx_phy': 2, 'rx_phy': 2, 'tx_octets': 251, 'rx_octets': 251},
        'stream': {'writes': STREAM_COUNT, 'write_matches': STREAM_COUNT, 'write_bytes': STREAM_BYTES,
                   'notifications': STREAM_COUNT, 'notification_bytes': STREAM_BYTES},
    }


def failures(values):
    result = []
    for name, want in expected(values).items():
        actual = values[name]
        if isinstance(want, dict):
            result.extend(f'{name}.{key} was {actual[key]}, expected {value}.'
                          for key, value in want.items() if actual[key] != value)
        elif actual != want:
            result.append(f'{name} was {actual}, expected {want}.')
    timing = values['exact_interval']
    if not timing['initial_ms']:
        result.append('The initial HCI interval is missing.')
    if timing['requested'] and (timing['method'] not in ('hci', 'l2cap') or timing['method_status'] or
                                timing['update_status'] or
                                timing['applied_ms'] != 7.5 or timing['applied_latency']):
        result.append('The peripheral request did not complete at 7.5 ms with zero latency.')
    if timing['start_generation'] != timing['end_generation']:
        result.append('The link parameters changed during the stream.')
    if not values['stream']['write_first_ticks'] or values['stream']['write_span_ticks'] <= 0:
        result.append('A complete board receive span is required.')
    return result
