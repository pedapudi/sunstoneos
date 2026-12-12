#!/usr/bin/env python3
"""Exercise the peer's three phases over a private D-Bus and real report sockets.

Run with dbus-run-session -- /usr/bin/python3 -B tools/test-bluetooth-hid-peer.py.
The mock supplies the BlueZ control interface and uses no Bluetooth hardware.
"""
import os
import unittest
import uuid
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import dbus
import dbus.service

import bluetooth_hid_peer as hid

ADAPTER_PATH = '/org/bluez/controller'
DEVICE_PATH = ADAPTER_PATH + '/board'
OTHER_PATH = ADAPTER_PATH + '/other'
SERVICE_PATH = DEVICE_PATH + '/service0'
CHARACTERISTIC_PATH = SERVICE_PATH + '/char0'
AGENT_MANAGER = 'org.bluez.AgentManager1'


class MockBlueZ(dbus.service.Object):
    SUPPORTS_MULTIPLE_OBJECT_PATHS = True

    def __init__(self, bus, test):
        self.bus, self.test = bus, test
        self.name = dbus.service.BusName(hid.BLUEZ, bus=bus, do_not_queue=True)
        super().__init__(bus, '/')
        for path in ('/org/bluez', ADAPTER_PATH, DEVICE_PATH, CHARACTERISTIC_PATH):
            self.add_to_connection(bus, path)
        self.owner = None
        self.pairings = self.registrations = self.removals = self.reports = self.writes = 0
        self.bonded = False
        self.characteristics = []
        self.error = None

    def fixture(self, path, interface):
        owner = self.owner if path == hid.AGENT_PATH else self.application_owner
        return dbus.Interface(self.bus.get_object(owner, path, introspect=False), interface)

    def fail(self, error):
        self.error = error
        self.peer.stop()

    @dbus.service.method(hid.OBJECT_MANAGER, out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        result = {ADAPTER_PATH: {hid.ADAPTER: {'Powered': True, 'Pairable': False},
                                 hid.GATT_MANAGER: {}, hid.ADV_MANAGER: {}}}
        if self.pairings == 2:
            result[SERVICE_PATH] = {hid.SERVICE: {'Device': dbus.ObjectPath(DEVICE_PATH)}}
            result[CHARACTERISTIC_PATH] = {hid.CHARACTERISTIC: {
                'Service': dbus.ObjectPath(SERVICE_PATH), 'UUID': str(self.rendezvous_uuid)}}
        return result

    @dbus.service.signal(hid.OBJECT_MANAGER, signature='oa{sa{sv}}')
    def InterfacesAdded(self, path, interfaces):
        pass

    def disconnect(self):
        message = dbus.lowlevel.SignalMessage(DEVICE_PATH, hid.PROPERTIES, 'PropertiesChanged')
        message.append(hid.DEVICE, {'Connected': False}, [], signature='sa{sv}as')
        self.bus.send_message(message)

    @dbus.service.method(hid.PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return {'Bonded': self.bonded, 'Paired': self.bonded, 'Trusted': False}

    @dbus.service.method(AGENT_MANAGER, in_signature='os', sender_keyword='sender')
    def RegisterAgent(self, agent, capability, sender):
        self.test.assertEqual(capability, 'NoInputNoOutput')
        self.owner = sender

    @dbus.service.method(AGENT_MANAGER, in_signature='o')
    def UnregisterAgent(self, path):
        self.owner = None

    @dbus.service.method(hid.GATT_MANAGER, in_signature='oa{sv}', async_callbacks=('reply', 'fail'),
                         sender_keyword='sender')
    def RegisterApplication(self, path, options, reply, fail, sender):
        self.application_owner = sender
        def registered(objects):
            self.registrations += 1
            self.characteristics = [p for p, interfaces in objects.items()
                                    if interfaces.get(hid.CHARACTERISTIC, {}).get('NotifyAcquired') is not None]
            self.test.assertEqual(len(self.characteristics), 2)
            self.test.assertEqual(sum(hid.DESCRIPTOR in entry for entry in objects.values()), 2)
            self.challenge = next(p for p, interfaces in objects.items()
                                  if interfaces.get(hid.CHARACTERISTIC, {}).get('Flags') == ['write'])
            self.rendezvous_uuid = uuid.UUID(objects[self.challenge][hid.CHARACTERISTIC]['UUID'])
            reply()

        self.fixture(path, hid.OBJECT_MANAGER).GetManagedObjects(reply_handler=registered, error_handler=fail)

    @dbus.service.method(hid.GATT_MANAGER, in_signature='o')
    def UnregisterApplication(self, path):
        self.characteristics.clear()

    @dbus.service.method(hid.ADV_MANAGER, in_signature='oa{sv}', async_callbacks=('reply', 'fail'))
    def RegisterAdvertisement(self, path, options, reply, fail):
        def registered(properties):
            services = set(properties['ServiceUUIDs'])
            services.remove(hid.HID)
            self.test.assertEqual(len(services), 1)
            expected = self.peer.fixture_uuid if self.registrations == 1 else self.peer.reconnect_uuid
            self.test.assertEqual(uuid.UUID(services.pop()), expected)
            reply()
            self.rendezvous()

        self.fixture(path, hid.PROPERTIES).GetAll('org.bluez.LEAdvertisement1', reply_handler=registered,
                                                 error_handler=fail)

    @dbus.service.method(hid.ADV_MANAGER, in_signature='o')
    def UnregisterAdvertisement(self, path):
        pass

    def options(self, device=DEVICE_PATH):
        return dbus.Dictionary({'device': dbus.ObjectPath(device), 'link': 'LE', 'mtu': dbus.UInt16(23)},
                               signature='sv')

    def rendezvous(self):
        def send():
            self.fixture(self.challenge, hid.CHARACTERISTIC).WriteValue(
                dbus.ByteArray(self.peer.board_uuid.bytes[::-1]), self.options(),
                reply_handler=self.challenge_accepted, error_handler=self.fail)

        def rejected(error):
            try:
                self.test.assertEqual(error.get_dbus_name(), 'org.bluez.Error.NotAuthorized')
                send()
            except Exception as failure:
                self.fail(failure)

        self.fixture(self.challenge, hid.CHARACTERISTIC).WriteValue(
            dbus.ByteArray(self.peer.fixture_uuid.bytes[::-1]), self.options(),
            reply_handler=lambda: self.fail(AssertionError('advertised UUID admitted an unmatched peer')),
            error_handler=rejected)

    def challenge_accepted(self):
        if self.registrations == 2:
            self.test.assertTrue(self.bonded)
            self.subscribe()

    @dbus.service.method(hid.DEVICE, async_callbacks=('reply', 'fail'))
    def Pair(self, reply, fail):
        self.test.assertFalse(self.bonded)
        self.test.assertTrue(self.pairable)
        self.pairings += 1
        if self.pairings == 2:
            self.test.assertTrue(self.discovering)

        def authorized():
            self.bonded = True
            reply()
            if self.pairings == 1:
                self.subscribe()

        self.fixture(hid.AGENT_PATH, hid.AGENT).RequestAuthorization(dbus.ObjectPath(DEVICE_PATH),
                                                                     reply_handler=authorized, error_handler=fail)

    def subscribe(self):
        def socket_ready(unix_fd, mtu, expected):
            fd = unix_fd.take()

            def receive_report(source, condition):
                with os.fdopen(fd, 'rb', buffering=0) as stream:
                    actual = stream.read(23)
                try:
                    self.test.assertEqual(mtu, 23)
                    self.test.assertEqual(actual, expected)
                    self.reports += 1
                    if self.reports % 2 == 0:
                        self.disconnect()
                except Exception as error:
                    self.fail(error)
                return hid.GLib.SOURCE_REMOVE

            hid.GLib.io_add_watch(fd, hid.GLib.PRIORITY_DEFAULT, hid.GLib.IO_IN, receive_report)

        for path, payload in zip(sorted(self.characteristics), (hid.KEYBOARD, hid.MOUSE)):
            self.fixture(path, hid.CHARACTERISTIC).AcquireNotify(
                self.options(), reply_handler=lambda fd, mtu, expected=payload: socket_ready(fd, mtu, expected),
                error_handler=self.fail)

    @dbus.service.method(hid.ADAPTER, in_signature='o')
    def RemoveDevice(self, path):
        self.test.assertEqual(path, DEVICE_PATH)
        self.bonded = False
        self.removals += 1

    @dbus.service.method(hid.ADAPTER, in_signature='a{sv}')
    def SetDiscoveryFilter(self, options):
        if options:
            self.test.assertEqual(options['UUIDs'], [str(self.peer.board_uuid)])
            self.test.assertEqual(options['Transport'], 'le')

    @dbus.service.method(hid.ADAPTER)
    def StartDiscovery(self):
        self.discovering = True
        properties = {'UUIDs': dbus.Array([str(self.peer.board_uuid)], signature='s')}
        self.InterfacesAdded(OTHER_PATH, {hid.DEVICE: properties})
        self.InterfacesAdded(DEVICE_PATH, {hid.DEVICE: properties})

    @dbus.service.method(hid.ADAPTER)
    def StopDiscovery(self):
        self.discovering = False

    @dbus.service.method(hid.CHARACTERISTIC, in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        self.test.assertEqual(self.pairings, 2)
        self.test.assertTrue(self.bonded)
        return dbus.ByteArray(self.peer.board_uuid.bytes[::-1])

    @dbus.service.method(hid.CHARACTERISTIC, in_signature='aya{sv}')
    def WriteValue(self, payload, options):
        self.test.assertEqual(bytes(payload), self.peer.board_uuid.bytes[::-1])
        self.test.assertEqual(options['type'], 'request')
        self.writes += 1

    @dbus.service.method(hid.DEVICE)
    def Disconnect(self):
        self.test.assertEqual(self.writes, 1)

    @dbus.service.method(AGENT_MANAGER, in_signature='o')
    def RequestDefaultAgent(self, path):
        self.test.assertEqual(path, hid.AGENT_PATH)
        self.test.assertIsNotNone(self.owner)

    @dbus.service.method(hid.PROPERTIES, in_signature='ss', out_signature='v')
    def Get(self, interface, key):
        self.test.assertEqual((interface, key), (hid.ADAPTER, 'Pairable'))
        return dbus.Boolean(getattr(self, 'pairable', False))

    @dbus.service.method(hid.PROPERTIES, in_signature='ssv')
    def Set(self, interface, key, value):
        self.test.assertEqual((interface, key), (hid.ADAPTER, 'Pairable'))
        self.test.assertEqual(value.variant_level, 1)
        self.pairable = bool(value)


class PeerTest(unittest.TestCase):
    def test_preserve_an_existing_bond(self):
        peer = hid.Peer(SimpleNamespace(seconds=10), {})
        peer.device = DEVICE_PATH
        with patch.object(peer, 'properties', return_value={'Bonded': True}), \
                self.assertRaisesRegex(hid.FixtureError, 'existing-pairing'):
            peer.pair()
        self.assertIsNone(peer.created_bond)

    def exercise(self, restore_input):
        os.environ['DBUS_SYSTEM_BUS_ADDRESS'] = os.environ['DBUS_SESSION_BUS_ADDRESS']
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        bluez_bus = dbus.SessionBus(private=True)
        bluez_bus.set_exit_on_disconnect(False)
        self.addCleanup(bluez_bus.close)
        mock = MockBlueZ(bluez_bus, self)
        record = {'stage': 'prepare', 'hid_links': 0, 'reports_sent': 0, 'cleanup_errors': []}
        peer = hid.Peer(SimpleNamespace(seconds=10, input=Path('input.bin'), restore_input=restore_input), record)
        mock.peer = peer

        with patch.object(hid, 'publish_input') as publish:
            try:
                peer.run()
            except hid.FixtureError:
                if mock.error is not None:
                    raise mock.error
                raise
            finally:
                peer.close()
        payload = b''.join(value.bytes[::-1] for value in
                           (peer.fixture_uuid, peer.rendezvous_uuid, peer.board_uuid))
        expected = {'stage': 'complete', 'hid_links': 2, 'reports_sent': 4,
                    'cleanup_errors': [], 'peripheral_paired': True, 'host_bond_reused': True}
        if restore_input:
            self.assertEqual([call.args for call in publish.call_args_list],
                             [(peer.args.input, payload + bytes([1])), (restore_input, payload + bytes([2]))])
            self.assertEqual((mock.registrations, mock.pairings, mock.reports, mock.writes, mock.removals),
                             (2, 1, 4, 0, 1))
        else:
            publish.assert_called_once_with(peer.args.input, payload)
            expected.update(central_paired=True, protected_read=True, protected_write=True)
            self.assertEqual((mock.registrations, mock.pairings, mock.reports, mock.writes, mock.removals),
                             (2, 2, 4, 1, 2))
        self.assertEqual(record, expected)
        self.assertFalse(mock.bonded)
        self.assertFalse(mock.pairable)
        self.assertIsNone(mock.owner)

    def test_pair_reconnect_hid_and_reverse_roles(self):
        self.exercise(None)

    def test_reuse_peer_bond_across_board_boots(self):
        self.exercise(Path('restore.bin'))


if __name__ == '__main__':
    unittest.main()
