"""Decode the USB inventory published after the caller's observation window."""
import struct


HEADER = struct.Struct('<14I')
DEVICE = struct.Struct('<IBBBBHH')
HUB = struct.Struct('<7I8s')
POWER = struct.Struct('<II32s32sB256s')
REFUSAL = struct.Struct('<BB')
CAPACITY = 127  # Fixed device array in the diagnostic result.
FIELDS = ('version', 'flags', 'revision', 'max_slots', 'max_ports', 'slots', 'root_port', 'portsc', 'event_trbs',
          'slot_capacity', 'endpoint_contexts', 'dma_endpoints', 'isoch_tds', 'count')
DEVICE_FIELDS = ('route', 'slot', 'address', 'speed', 'device_class', 'vendor_id', 'product_id')


# a733_typec.dropped records the checks that sent the provider back to LOOK.
DROPS = ('classification', 'debounce_open', 'debounce_changed', 'cc_pair_changed',
         'rd_lost_before_power', 'vbus_rise_or_detach', 'active_detach')


def decode(payload):
    hub_offset = HEADER.size + CAPACITY * DEVICE.size
    if len(payload) < HEADER.size:
        raise ValueError('Expected a complete fixed-size USB inventory')
    result = dict(zip(FIELDS, HEADER.unpack_from(payload)))
    result['serial_mounted'] = bool(result['flags'] & 0x8000)
    flags = result['flags'] & ~0x8000
    size = hub_offset + HUB.size
    power_end = size + POWER.size
    if {3: size, 4: power_end + 3, 5: power_end + 256 * REFUSAL.size + 3}.get(result['version']) != len(payload):
        raise ValueError('Unsupported USB inventory version or size')
    if flags > 0x7fff or (flags > 7 and flags != 8 and flags & 15):
        raise ValueError('Unsupported USB inventory format')
    if result['serial_mounted'] and flags not in (3, 7):
        raise ValueError('Serial service reported without an attached USB host')
    result['host_failed'] = result['flags'] == 8
    if result['host_failed']:
        if result['count']:
            raise ValueError('Failed USB host reported configured devices')
    elif not 1 <= result['slot_capacity'] <= CAPACITY or result['count'] > result['slot_capacity']:
        raise ValueError('USB inventory capacity or device count disagrees with the record layout')
    if flags >> 8:
        pins = ('open', 'Rd', 'Ra', 'invalid')
        result['last_cc'] = [pins[(flags >> shift) & 3] for shift in (4, 6)]
        result['typec_restarts'] = [step for i, step in enumerate(DROPS) if flags & (256 << i)]
    end = HEADER.size + result['count'] * DEVICE.size
    entries = payload[HEADER.size:end]
    result['devices'] = [dict(zip(DEVICE_FIELDS, entry)) for entry in DEVICE.iter_unpack(entries)]
    ports, powered, connected, selected, bus, pending, children, setup = HUB.unpack_from(payload, hub_offset)
    if ports:
        result['root_hub'] = dict(ports=ports, powered=powered, connected=connected,
                                 last_connected=selected, bus_powered=bool(bus), status_pending=bool(pending),
                                 child_slots=children, last_setup=setup.hex())
        if result['version'] >= 4:
            supply, reserved, present, fixed, controller, load = POWER.unpack_from(payload, size)
            if ports > 255:
                raise ValueError('Invalid hub port count')
            if supply and load[0] != 255:
                # DeviceRemovable bit zero is reserved. A set bit marks a built-in function.
                def members(bits):
                    return [i for i in range(1, ports + 1) if bits[i // 8] & (1 << (i % 8))]

                result['root_hub'].update(root_ma=supply, reserved_ma=reserved, controller_ma=controller,
                                          connected_ports=members(present), fixed_ports=members(fixed),
                                          declared_ma=2 * load[0], port_declared_ma=[
                                              None if value == 255 else 2 * value for value in load[1:ports + 1]])
    if result['version'] == 5 and not result['host_failed']:
        records = REFUSAL.iter_unpack(payload[power_end:-3])
        result['first_power_refusals'] = [dict(port=i, declared_ma=2 * value)
                                          for i, (seen, value) in enumerate(records) if seen]
    result['keyboard_mounted'] = bool(result['flags'] & 4)
    result['typec_attachment'] = bool(result['flags'] & 1)
    result['controller_capabilities_read'] = bool(result['flags'] & 2)
    result['controller_capacity_check'] = ('reported' if result['controller_capabilities_read'] else
                                           'unavailable')
    return result


def failures(result):
    if result['host_failed']:
        return ['USB host failed before the inventory completed']
    if not result['controller_capabilities_read']:
        if result['typec_attachment'] or result['devices']:
            return ['The host observed an attachment without reading xHCI capabilities']
        return []
    slots = min(result['max_slots'], result['slot_capacity'])
    endpoints = min(slots * result['endpoint_contexts'], result['dma_endpoints'])
    events = endpoints + result['max_ports'] + result['isoch_tds'] + 3
    errors = []
    if result['slots'] != slots or not 1 <= result['root_port'] <= result['max_ports']:
        errors.append('Device records or root port disagree with HCSPARAMS1')
    if result['event_trbs'] < events:
        errors.append('Event ring is smaller than its declared workload and root port count')
    if any(not 1 <= device['slot'] <= slots for device in result['devices']):
        errors.append('Enumerated device has no backed controller slot')
    if result['portsc'] & 1 and not result['devices']:
        errors.append('Connected root port has no completed enumeration')
    return errors
