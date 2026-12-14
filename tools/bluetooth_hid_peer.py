#!/usr/bin/env python3
"""BlueZ keyboard, mouse and pairing peer for a SunstoneOS board run (apps/bluetooth-check, case le-hid).

Run with system Python. The 48-byte input contains three random UUIDs in ATT
byte order: the advertised HID fixture service, its writable rendezvous
characteristic, and the board's advertisement for the last phase. The board
writes the third UUID to the rendezvous characteristic on each HID link.
The first link pairs and receives two encrypted reports. The second link
must use the existing bond and receive both reports again. On the last link
BlueZ pairs as central, reads the third UUID from the board's encrypted
characteristic (UUID 2), and writes it back. The result contains only stages
and counts.
"""
import argparse
import hmac
import json
import math
import signal
import socket
import time
import uuid
from pathlib import Path

import dbus
import dbus.service
from dbus.types import UnixFd

from bluetooth_central import ADAPTER, METHOD_SECONDS, FixtureError, publish_input
from bluetooth_peer import (BLUEZ, CHARACTERISTIC, DEVICE, OBJECT_MANAGER, PROPERTIES,
                            ROOT, Advertisement, Application, Service, signal_add, GLib)

AGENT = 'org.bluez.Agent1'
AGENT_PATH = ROOT + '/agent'
ADVERTISEMENT_PATH = ROOT + '/advertisement0'
GATT_MANAGER = 'org.bluez.GattManager1'
ADV_MANAGER = 'org.bluez.LEAdvertisingManager1'
SERVICE = 'org.bluez.GattService1'
DESCRIPTOR = 'org.bluez.GattDescriptor1'
# Core Specification Vol 3 Part H §3.4. The fixture uses one SMP transaction
# timeout for BlueZ Pair, including BlueZ's service discovery before it replies.
PAIR_SECONDS = 30


def assigned_uuid(number):
    return f'0000{number:04x}-0000-1000-8000-00805f9b34fb'


HID = assigned_uuid(0x1812)
# USB HID 1.11 §6.2.2 and HID Usage Tables. Report 1 has eight modifiers, one
# reserved octet and six key usages. Report 2 has three buttons, five padding
# bits and two signed relative axes. The Report Reference carries each ID, so
# the GATT notification value omits it.
REPORT_MAP = bytes.fromhex('''
    05 01 09 06 a1 01 85 01
    05 07 19 e0 29 e7 15 00 25 01 75 01 95 08 81 02
    95 01 75 08 81 01
    95 06 75 08 15 00 25 65 05 07 19 00 29 65 81 00 c0
    05 01 09 02 a1 01 85 02 09 01 a1 00
    05 09 19 01 29 03 15 00 25 01 95 03 75 01 81 02
    95 01 75 05 81 01
    05 01 09 30 09 31 15 81 25 7f 75 08 95 02 81 06 c0 c0
''')
KEYBOARD = bytes.fromhex('00 00 04 00 00 00 00 00')
MOUSE = bytes.fromhex('01 02 fd')


class NotAuthorized(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.NotAuthorized'


class InvalidOffset(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.InvalidOffset'


class NotPermitted(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.NotPermitted'


class Rejected(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.Rejected'


def tail(value, options):
    offset = int(options.get('offset', 0))
    if offset > len(value):
        raise InvalidOffset()
    return dbus.ByteArray(value[offset:])


class HIDAdvertisement(Advertisement):
    def values(self):
        values = super().values()
        values['ServiceUUIDs'].append(HID)
        return values


class Value(dbus.service.Object):
    def __init__(self, peer, service, index, value_uuid, flags, value=b''):
        self.peer = peer
        self.path = service.path + f'/char{index}'
        self.value = value
        self.props = {'Service': dbus.ObjectPath(service.path), 'UUID': value_uuid,
                      'Flags': dbus.Array(flags, signature='s')}
        super().__init__(peer.bus, self.path)

    def values(self):
        return {CHARACTERISTIC: self.props}

    @dbus.service.method(PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.values()[interface]

    @dbus.service.method(CHARACTERISTIC, in_signature='a{sv}', out_signature='ay', sender_keyword='sender')
    def ReadValue(self, options, sender):
        self.peer.require_peer(options, sender)
        return tail(self.value, options)

    @dbus.service.method(CHARACTERISTIC, in_signature='aya{sv}', sender_keyword='sender')
    def WriteValue(self, value, options, sender):
        self.peer.require_peer(options, sender)
        # The sole writable Value is HID Control Point. Its commands are
        # suspend (0) and exit suspend (1). The fixture finishes in active mode.
        if int(options.get('offset', 0)) or bytes(value) not in (b'\x00', b'\x01'):
            raise NotPermitted()


class Rendezvous(Value):
    @dbus.service.method(CHARACTERISTIC, in_signature='aya{sv}', sender_keyword='sender')
    def WriteValue(self, value, options, sender):
        self.peer.claim(bytes(value), options, sender)


class Report(Value):
    def __init__(self, peer, service, report_id, payload):
        super().__init__(peer, service, report_id + 2, assigned_uuid(0x2a4d),
                         ['encrypt-read', 'encrypt-notify'], bytes(len(payload)))
        self.props['NotifyAcquired'] = dbus.Boolean(False)
        self.report_id = report_id
        self.payload = payload
        self.channel = None

    @dbus.service.method(CHARACTERISTIC, in_signature='a{sv}', out_signature='hq', sender_keyword='sender')
    def AcquireNotify(self, options, sender):
        self.peer.require_peer(options, sender)
        mtu = int(options.get('mtu', 0))
        if self.channel is not None or mtu < 3 + len(self.payload):
            raise NotPermitted()
        self.channel, bluez = socket.socketpair(type=socket.SOCK_SEQPACKET)
        with bluez:
            result = UnixFd(bluez.fileno()), dbus.UInt16(mtu)
        self.peer.loop.quit()
        return result

    def send(self):
        # BlueZ receives a packet on the socket for this link and characteristic.
        self.value = self.payload
        self.channel.sendall(self.value)

    def reset(self):
        if self.channel is not None:
            self.channel.close()
            self.channel = None
        self.value = bytes(len(self.payload))


class ReportReference(dbus.service.Object):
    def __init__(self, report):
        self.path = report.path + '/descriptor0'
        self.report = report
        self.value = bytes((report.report_id, 1))  # Report Type 1 is Input.
        super().__init__(report.peer.bus, self.path)

    def values(self):
        return {DESCRIPTOR: {'Characteristic': dbus.ObjectPath(self.report.path),
                             'Flags': dbus.Array(['encrypt-read'], signature='s'),
                             'UUID': assigned_uuid(0x2908)}}

    @dbus.service.method(PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.values()[interface]

    @dbus.service.method(DESCRIPTOR, in_signature='a{sv}', out_signature='ay', sender_keyword='sender')
    def ReadValue(self, options, sender):
        self.report.peer.require_peer(options, sender)
        return tail(self.value, options)


class Agent(dbus.service.Object):
    """A Just Works agent for this process's Pair calls."""
    def __init__(self, peer):
        self.peer = peer
        super().__init__(peer.bus, AGENT_PATH)

    @dbus.service.method(AGENT, sender_keyword='sender')
    def Release(self, sender):
        if sender == self.peer.bluez:
            self.peer.agent_registered = False

    @dbus.service.method(AGENT, in_signature='o', sender_keyword='sender')
    def RequestAuthorization(self, device, sender):
        if sender != self.peer.bluez or device != self.peer.bonding:
            raise Rejected()

    @dbus.service.method(AGENT, in_signature='ou', sender_keyword='sender')
    def RequestConfirmation(self, device, passkey, sender):
        # The app declares NoInputNoOutput, so Numeric Comparison cannot be
        # performed by this fixture.
        raise Rejected()

    @dbus.service.method(AGENT)
    def Cancel(self):
        pass


class Peer:
    def __init__(self, args, record):
        self.args = args
        self.record = record
        self.loop = GLib.MainLoop()
        self.deadline = time.monotonic() + args.seconds
        self.fixture_uuid, self.rendezvous_uuid, self.board_uuid = (uuid.uuid4() for _ in range(3))
        # A distinct advertising UUID prevents a reconnect to a stale advertisement
        # from before BlueZ refreshed the GATT server. The GATT UUID stays the same.
        self.reconnect_uuid = uuid.UUID(int=self.fixture_uuid.int ^ 1)
        self.bus = None
        self.stopped = False
        self.advertised = self.served = self.agent_registered = self.discovering = self.filtered = False
        self.claiming = self.disconnected = False
        self.device = self.board = self.bonding = self.created_bond = None
        self.board_advertised = False
        self.reports = ()
        self.failed_method = None

    def stop(self):
        self.stopped = True
        self.loop.quit()
        return GLib.SOURCE_REMOVE

    def wait(self, ready, stage, deadline=None, cleanup=False):
        if deadline is None:
            deadline = self.deadline
        while not self.stopped or cleanup:
            if ready():
                return
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise FixtureError(stage + '-timeout')
            timer = GLib.timeout_add(math.ceil(remaining * 1000), self.loop.quit)
            try:
                self.loop.run()
            finally:
                if GLib.MainContext.default().find_source_by_id(timer):
                    GLib.source_remove(timer)
        raise FixtureError('stopped')

    def interface(self, path, interface):
        return dbus.Interface(self.bus.get_object(BLUEZ, path, introspect=False), interface)

    def call(self, method, *args, seconds=METHOD_SECONDS, cleanup=False):
        # Keep exporting the application and the agent while BlueZ makes nested
        # D-Bus calls during registration or pairing.
        result = []

        def done(*values):
            result.append((None, values))
            self.loop.quit()

        def failed(error):
            result.append((error, ()))
            self.loop.quit()

        deadline = time.monotonic() + seconds
        if not cleanup:
            deadline = min(deadline, self.deadline)
        method(*args, reply_handler=done, error_handler=failed, timeout=seconds)
        self.wait(lambda: result, 'dbus', deadline, cleanup)
        error, values = result[0]
        if error is not None:
            self.failed_method = method._method_name
            raise error
        return values[0] if values else None

    def prepare(self):
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.bus = dbus.SystemBus(private=True)
        self.bus.set_exit_on_disconnect(False)
        self.bluez = self.bus.get_name_owner(BLUEZ)
        self.manager = self.interface('/', OBJECT_MANAGER)
        managed = self.call(self.manager.GetManagedObjects)
        self.adapter = next((path for path, interfaces in sorted(managed.items())
                             if GATT_MANAGER in interfaces and ADV_MANAGER in interfaces
                             and interfaces.get(ADAPTER, {}).get('Powered')), None)
        if self.adapter is None:
            raise FixtureError('bonding-and-advertising-unavailable')
        self.bus.add_signal_receiver(self.observe, bus_name=BLUEZ, dbus_interface=PROPERTIES,
                                     signal_name='PropertiesChanged', arg0=DEVICE, path_keyword='path')
        self.bus.add_signal_receiver(self.added, bus_name=BLUEZ, dbus_interface=OBJECT_MANAGER,
                                     signal_name='InterfacesAdded')
        self.bus.add_signal_receiver(self.removed, bus_name=BLUEZ, dbus_interface=OBJECT_MANAGER,
                                     signal_name='InterfacesRemoved')
        self.agent_manager = self.interface('/org/bluez', 'org.bluez.AgentManager1')
        self.gatt = self.interface(self.adapter, GATT_MANAGER)
        self.advertising = self.interface(self.adapter, ADV_MANAGER)
        self.adapter_api = self.interface(self.adapter, ADAPTER)
        self.agent = Agent(self)
        self.call(self.agent_manager.RegisterAgent, dbus.ObjectPath(AGENT_PATH), 'NoInputNoOutput')
        self.agent_registered = True

        challenge = Service(self.bus, ROOT + '/service0', str(self.fixture_uuid))
        hid = Service(self.bus, ROOT + '/service1', HID)
        battery = Service(self.bus, ROOT + '/service2', assigned_uuid(0x180f))
        self.reports = (Report(self, hid, 1, KEYBOARD), Report(self, hid, 2, MOUSE))
        self.app = Application(self.bus, [
            challenge, Rendezvous(self, challenge, 0, str(self.rendezvous_uuid), ['write']),
            hid, Value(self, hid, 0, assigned_uuid(0x2a4a), ['encrypt-read'], b'\x11\x01\x00\x02'),
            Value(self, hid, 1, assigned_uuid(0x2a4b), ['encrypt-read'], REPORT_MAP),
            Value(self, hid, 2, assigned_uuid(0x2a4c), ['write-without-response', 'encrypt-write']),
            *self.reports, *(ReportReference(report) for report in self.reports),
            battery, Value(self, battery, 0, assigned_uuid(0x2a19), ['encrypt-read'], b'\x64'),
        ])
        self.advertisement = HIDAdvertisement(self.bus, ADVERTISEMENT_PATH, str(self.fixture_uuid))

    def observe(self, interface, properties, invalidated, path):
        if path == self.device and 'Connected' in properties and not properties['Connected']:
            self.disconnected = True
            self.loop.quit()
        if self.discovering and path == self.board and str(self.board_uuid) in properties.get('UUIDs', ()):
            self.board_advertised = True
            self.loop.quit()

    def added(self, path, interfaces):
        if DEVICE in interfaces:
            self.observe(DEVICE, interfaces[DEVICE], (), path)

    def removed(self, path, interfaces):
        if path == self.board and DEVICE in interfaces:
            self.board_advertised = False
        if path == self.device and DEVICE in interfaces:
            self.disconnected = True
            self.loop.quit()

    def incoming(self, options, sender):
        device = options.get('device', '')
        if sender != self.bluez or options.get('link') != 'LE' or device.rpartition('/')[0] != self.adapter:
            raise NotAuthorized()
        return device

    def require_peer(self, options, sender):
        device = self.incoming(options, sender)
        if device != self.device or self.disconnected:
            raise NotAuthorized()

    def claim(self, payload, options, sender):
        device = self.incoming(options, sender)
        expected = self.device or self.board
        if (not self.claiming or int(options.get('offset', 0)) or options.get('prepare-authorize') or
                not hmac.compare_digest(payload, self.board_uuid.bytes[::-1]) or
                (expected is not None and device != expected)):
            raise NotAuthorized()
        self.device = device
        self.loop.quit()

    def properties(self):
        return self.call(self.interface(self.device, PROPERTIES).GetAll, DEVICE)

    def bond_present(self, properties):
        if 'Bonded' not in properties:
            raise FixtureError('bond-state-unavailable')
        return bool(properties['Bonded'])

    def pair(self, incoming=False):
        properties = self.properties()
        if self.bond_present(properties) or properties.get('Paired') or properties.get('Trusted'):
            raise FixtureError('existing-pairing')
        adapter_properties = self.interface(self.adapter, PROPERTIES)
        pairable = self.call(adapter_properties.Get, ADAPTER, 'Pairable')
        self.created_bond = self.bonding = self.device
        try:
            if not self.agent_registered:
                self.call(self.agent_manager.RegisterAgent, dbus.ObjectPath(AGENT_PATH), 'NoInputNoOutput')
                self.agent_registered = True
            # Pair on an existing inbound ATT connection uses the controller's
            # IO capability. BlueZ programs it from the default agent and
            # reinstates the previous agent when this one unregisters.
            if incoming:
                self.call(self.agent_manager.RequestDefaultAgent, dbus.ObjectPath(AGENT_PATH))
            if not pairable:
                self.call(adapter_properties.Set, ADAPTER, 'Pairable', dbus.Boolean(True, variant_level=1))
            self.call(self.interface(self.device, DEVICE).Pair, seconds=PAIR_SECONDS)
        finally:
            self.bonding = None
            if not pairable:
                self.call(adapter_properties.Set, ADAPTER, 'Pairable', dbus.Boolean(False, variant_level=1), cleanup=True)
            if incoming:
                self.unregister_agent()
        if not self.bond_present(self.properties()):
            raise FixtureError('pair-without-bond')

    def serve(self):
        options = dbus.Dictionary({}, signature='sv')
        self.call(self.gatt.RegisterApplication, dbus.ObjectPath(ROOT), options)
        self.served = True
        self.claiming = True
        self.call(self.advertising.RegisterAdvertisement, dbus.ObjectPath(ADVERTISEMENT_PATH), options)
        self.advertised = True

    def retire_server(self, cleanup=False):
        self.claiming = False
        if self.advertised:
            self.call(self.advertising.UnregisterAdvertisement, dbus.ObjectPath(ADVERTISEMENT_PATH),
                      cleanup=cleanup)
            self.advertised = False
        if self.served:
            self.call(self.gatt.UnregisterApplication, dbus.ObjectPath(ROOT), cleanup=cleanup)
            self.served = False
        for report in self.reports:
            report.reset()

    def hid_exchange(self, reconnect):
        self.wait(lambda: self.device is not None, 'rendezvous')
        self.claiming = False
        self.record['hid_links'] += 1
        if reconnect:
            if not self.bond_present(self.properties()):
                raise FixtureError('missing-host-bond')
            self.record['host_bond_reused'] = True
        else:
            self.board = self.device
            self.record['stage'] = 'peripheral-pairing'
            self.pair(incoming=True)
            self.record['peripheral_paired'] = True

        self.record['stage'] = 'encrypted-hid-reconnect' if reconnect else 'encrypted-hid'
        self.wait(lambda: self.disconnected or all(report.channel is not None for report in self.reports),
                  'encrypted-subscriptions')
        if self.disconnected:
            raise FixtureError('disconnect-before-reports')
        for report in self.reports:
            report.send()
            self.record['reports_sent'] += 1
        self.wait(lambda: self.disconnected, 'hid-disconnect')
        self.device = None
        self.disconnected = False

    def forget_bond(self, cleanup=False):
        if self.created_bond is not None:
            try:
                self.call(self.adapter_api.RemoveDevice, dbus.ObjectPath(self.created_bond), cleanup=cleanup)
            except dbus.DBusException as error:
                if error.get_dbus_name() != 'org.bluez.Error.DoesNotExist':
                    raise
            self.created_bond = None

    def stop_discovery(self, cleanup=False):
        if self.discovering:
            self.call(self.adapter_api.StopDiscovery, cleanup=cleanup)
            self.discovering = False
        if self.filtered:
            self.call(self.adapter_api.SetDiscoveryFilter, dbus.Dictionary({}, signature='sv'), cleanup=cleanup)
            self.filtered = False

    def central_exchange(self):
        self.record['stage'] = 'scan-board-peripheral'
        self.call(self.adapter_api.SetDiscoveryFilter,
                  dbus.Dictionary({'UUIDs': dbus.Array([str(self.board_uuid)], signature='s'), 'Transport': 'le'},
                                  signature='sv'))
        self.filtered = True
        self.discovering = True
        self.call(self.adapter_api.StartDiscovery)
        self.wait(lambda: self.board_advertised, 'board-advertisement')

        self.record['stage'] = 'central-pairing'
        self.device = self.board
        # BlueZ can drop a temporary Device object when the last discovery
        # client leaves. Pair while discovery still owns the matching object.
        self.pair()
        self.stop_discovery()
        self.record['central_paired'] = True
        managed = self.call(self.manager.GetManagedObjects)
        services = {path for path, interfaces in managed.items()
                    if interfaces.get(SERVICE, {}).get('Device') == self.device}
        characteristic = next((path for path, interfaces in managed.items()
                               if interfaces.get(CHARACTERISTIC, {}).get('Service') in services
                               and interfaces[CHARACTERISTIC].get('UUID') == str(self.rendezvous_uuid)), None)
        if characteristic is None:
            raise FixtureError('encrypted-characteristic-missing')
        target = self.interface(characteristic, CHARACTERISTIC)
        self.record['stage'] = 'encrypted-board-read'
        payload = dbus.ByteArray(self.board_uuid.bytes[::-1])
        if bytes(self.call(target.ReadValue, dbus.Dictionary({}, signature='sv'))) != payload:
            raise FixtureError('encrypted-read-mismatch')
        self.record['protected_read'] = True
        self.record['stage'] = 'encrypted-board-write'
        self.call(target.WriteValue, payload, dbus.Dictionary({'type': 'request'}, signature='sv'))
        self.record['protected_write'] = True
        self.call(self.interface(self.device, DEVICE).Disconnect)

    def run(self):
        self.prepare()
        self.record['stage'] = 'register-peripheral'
        self.serve()
        payload = b''.join(value.bytes[::-1] for value in
                           (self.fixture_uuid, self.rendezvous_uuid, self.board_uuid))
        publish_input(self.args.input, payload + bytes([1]) if self.args.restore_input else payload)
        self.record['stage'] = 'rendezvous'
        self.hid_exchange(reconnect=False)
        self.record['stage'] = 'refresh-peripheral'
        # BlueZ retains CCCs for bonded devices and skips AcquireNotify for an
        # unchanged CCC on the next link. Removing the GATT application clears
        # those CCCs without touching the bond.
        self.retire_server()
        self.advertisement.service = str(self.reconnect_uuid)
        self.serve()
        if self.args.restore_input:
            publish_input(self.args.restore_input, payload + bytes([2]))
        self.record['stage'] = 'reconnect-rendezvous'
        self.hid_exchange(reconnect=True)
        self.record['stage'] = 'retire-peripheral'
        self.retire_server()
        self.forget_bond()
        if not self.args.restore_input:
            self.central_exchange()
        self.record['stage'] = 'complete'

    def close(self):
        if self.bus is None:
            return
        for operation, action in [
            ('stop-discovery', lambda: self.stop_discovery(cleanup=True)),
            ('unregister-server', lambda: self.retire_server(cleanup=True)),
            ('forget-fixture-bond', lambda: self.forget_bond(cleanup=True)),
            ('unregister-agent', self.unregister_agent),
        ]:
            try:
                action()
            except (dbus.DBusException, FixtureError):
                self.record['cleanup_errors'].append(operation)
        for report in self.reports:
            report.reset()
        self.bus.close()

    def unregister_agent(self):
        if self.agent_registered:
            self.call(self.agent_manager.UnregisterAgent, dbus.ObjectPath(AGENT_PATH), cleanup=True)
            self.agent_registered = False


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--input', type=Path, required=True, help='path for the run input, which the board reads as /input/peer')
    parser.add_argument('--restore-input', type=Path, help='second boot\'s /input/peer for the check that keeps the bond on the volume')
    parser.add_argument('--record', type=Path, required=True, help='path for the result')
    parser.add_argument('--seconds', type=int, default=1800, help='maximum duration including queue wait')
    args = parser.parse_args(argv)
    if args.seconds <= 0:
        parser.error('--seconds must be positive')
    record = {'stage': 'prepare', 'hid_links': 0, 'reports_sent': 0, 'peripheral_paired': False,
              'host_bond_reused': False, 'central_paired': False, 'protected_read': False,
              'protected_write': False, 'errors': [], 'cleanup_errors': []}
    peer = Peer(args, record)
    sources = [signal_add(GLib.PRIORITY_DEFAULT, number, peer.stop) for number in (signal.SIGINT, signal.SIGTERM)]
    try:
        peer.run()
    except FixtureError as error:
        record['errors'].append(str(error))
    except dbus.DBusException as error:
        record['errors'].append(error.get_dbus_name() or 'dbus')
        if peer.failed_method:
            record['failed_method'] = peer.failed_method
    except Exception as error:
        record['errors'].append(type(error).__name__)
    finally:
        try:
            peer.close()
        finally:
            for source in sources:
                if GLib.MainContext.default().find_source_by_id(source):
                    GLib.source_remove(source)
            publish_input(args.record, (json.dumps(record, indent=1, sort_keys=True) + '\n').encode())
    return int(record['stage'] != 'complete' or bool(record['cleanup_errors']))


if __name__ == '__main__':
    raise SystemExit(main())
