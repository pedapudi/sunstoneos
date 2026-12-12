#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise Classic service authorization on an isolated D-Bus session."""

from errno import EINPROGRESS
import socket
import time
from types import SimpleNamespace
from unittest.mock import patch
from uuid import uuid4
from xml.etree import ElementTree

import dbus
import dbus.mainloop.glib
import dbus.service

from bluetooth_classic_peer import (
    BT_SECURITY_MEDIUM, GAMEPAD, HID_CONTROL_PSM, HID_INTERRUPT_PSM, KEYBOARD,
    SERIAL, ClassicPeer, FixtureError, GLib, MANAGER, PairingAgent, Rejected, serial_stream,
)
from bluetooth_hid_peer import AGENT, AGENT_PATH
import bluetooth_central as identity
import bluetooth_peer as inbound_identity


class Profiles(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, '/org/bluez')
        self.registered = []

    @dbus.service.method(MANAGER, in_signature='osa{sv}')
    def RegisterProfile(self, path, uuid, options):
        assert options['RequireAuthentication'] and options['RequireAuthorization']
        self.registered.append(str(uuid))


def exercise():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bluez_bus, peer_bus, other_bus = (dbus.SessionBus(private=True) for _ in range(3))
    for bus in (bluez_bus, peer_bus, other_bus):
        bus.set_exit_on_disconnect(False)
    try:
        profiles = Profiles(bluez_bus)
        peer = ClassicPeer(SimpleNamespace(seconds=10), {})
        peer.bluez, peer.bus = bluez_bus.get_unique_name(), peer_bus
        peer.agent = PairingAgent(peer)
        peer.profile_manager = dbus.Interface(
            peer_bus.get_object(peer.bluez, '/org/bluez', introspect=False), MANAGER)
        control, interrupt = uuid4(), uuid4()
        peer.register('control', control, PSM=dbus.UInt16(0x11))
        peer.register('interrupt', interrupt, PSM=dbus.UInt16(0x13))
        assert profiles.registered == [str(control), str(interrupt)]

        def request(bus, device, uuid):
            agent = dbus.Interface(
                bus.get_object(peer_bus.get_unique_name(), AGENT_PATH, introspect=False), AGENT)
            peer.call(agent.AuthorizeService, dbus.ObjectPath(device), str(uuid))

        def refuse(bus, device, uuid):
            try:
                request(bus, device, uuid)
            except dbus.DBusException as error:
                assert error.get_dbus_name() == Rejected._dbus_error_name
            else:
                raise AssertionError('unexpected Classic service authorization')

        prior = '/org/bluez/controller/previous_peer'
        board = '/org/bluez/controller/fixture_peer'
        other = '/org/bluez/controller/other_peer'
        peer.prior_bonds.add(prior)
        peer.devices[prior] = peer.devices[other] = {'Connected': True, 'Bonded': True}
        peer.devices[board] = {'Connected': True, 'Bonded': False}
        refuse(bluez_bus, prior, control)
        refuse(bluez_bus, board, control)
        assert peer.created_bond is None
        peer.devices[board]['Bonded'] = True
        refuse(other_bus, board, control)
        refuse(bluez_bus, board, uuid4())
        request(bluez_bus, board, control)
        request(bluez_bus, board, interrupt)
        refuse(bluez_bus, other, interrupt)
        assert peer.created_bond == board
        assert peer.record['pairing_callbacks'] == {
            'service-authorization-request': 5, 'ineligible-peer': 2,
            'service-bond-not-ready': 1, 'peer-admitted': 1, 'service-authorized': 2}
        peer.selected_device = board
        refuse(bluez_bus, other, interrupt)
        assert peer.record['pairing_callbacks']['different-fixture-peer'] == 1
    finally:
        bluez_bus.close()
        peer_bus.close()
        other_bus.close()


def exercise_identity():
    device = '/org/bluez/controller/fixture_peer'
    attributes = {identity.DEVICE: {'AddressType': 'public', 'Paired': True, 'Bonded': True,
                                    'Trusted': False, 'Connected': False},
                  identity.CLASSIC_BEARER: {'Paired': True, 'Bonded': True},
                  identity.LE_BEARER: {'Paired': False, 'Bonded': False}}
    removed = []

    class Central:
        def __init__(self):
            self.device = device
            self.adapter = device.rpartition('/')[0]
            self.present = True
            self.manager = SimpleNamespace(GetManagedObjects=lambda **args: {device: attributes} if self.present else {})

        def close(self, receipt):
            receipt['disconnected'] = True

        def interface(self, path, name):
            if path == self.device and name == identity.PROPERTIES:
                return SimpleNamespace(GetAll=lambda bearer, **args: attributes.get(bearer, {}))
            assert path == self.adapter and name == identity.ADAPTER
            return SimpleNamespace(RemoveDevice=self.remove)

        def remove(self, target, **args):
            removed.append(target)
            self.present = False

    def run(args, central, receipt):
        assert args.observe_prior_bond and args.require_new_connection
        receipt['stage'] = 'complete'
        receipt['prior_bond'] = identity.prior_bond(attributes)

    args = SimpleNamespace(seconds=10, record='unused')
    with (patch.object(identity, 'Central', Central), patch.object(identity, 'run', run),
          patch('bluetooth_classic_peer.publish_input') as publish):
        peer = ClassicPeer(args, {})
        peer.identify('unused', clear_stale_test_bond=True)
        assert removed == [device] and peer.selected_device == device
        assert peer.record['identity']['cleared_test_bond']
        assert device.encode() not in publish.call_args.args[1]
        del attributes[identity.LE_BEARER]
        peer = ClassicPeer(args, {})
        try:
            peer.identify('unused', clear_stale_test_bond=True)
        except FixtureError as error:
            assert str(error) == 'test-bond-removal-not-scoped'
        else:
            raise AssertionError('unknown LE bearer state admitted bond removal')
        assert removed == [device]

        def try_replace(expected_error):
            try:
                peer.keep_identified(Central(), receipt, False, replace_fixture_bond=True)
            except FixtureError as error:
                assert str(error) == expected_error
            else:
                assert expected_error is None

        del attributes[identity.CLASSIC_BEARER]
        receipt = {'prior_bond': identity.prior_bond(attributes), 'disconnected': True}
        try_replace('fixture-bond-replacement-not-scoped')
        receipt['read_write_match'] = True
        attributes[identity.LE_BEARER] = {'Paired': False, 'Bonded': True}
        receipt['prior_bond'] = identity.prior_bond(attributes)
        try_replace('fixture-bond-replacement-not-scoped')
        del attributes[identity.LE_BEARER]
        receipt['prior_bond'] = identity.prior_bond(attributes)
        attributes[identity.DEVICE]['Trusted'] = True
        try_replace('test-board-state-changed')
        attributes[identity.DEVICE]['Trusted'] = False
        assert removed == [device]
        try_replace(None)
        assert removed == [device, device] and receipt['replaced_fixture_bond']


def exercise_bearer_selection():
    adapter = '/org/bluez/controller'
    device = adapter + '/fixture_peer'
    device_properties = {'Address': 'synthetic', 'AddressType': 'public', 'Bonded': True}
    calls = []
    unknown_bearer = dbus.DBusException(name='org.freedesktop.DBus.Error.InvalidArgs')
    unavailable = dbus.DBusException(name='org.freedesktop.DBus.Error.UnknownMethod')

    def get_bearer(name, **kwargs):
        assert kwargs['timeout'] > 0
        if name == identity.CLASSIC_BEARER:
            return {'Paired': True, 'Bonded': True}
        assert name == identity.LE_BEARER
        raise unknown_bearer

    def connect_le(options, **kwargs):
        assert options == {'Address': 'synthetic', 'AddressType': 'public'}
        assert kwargs['timeout'] > 0
        calls.append('explicit')
        if len(calls) == 2:
            raise unavailable
        return device

    def interface(path, name):
        if path == device and name == identity.PROPERTIES:
            return SimpleNamespace(GetAll=get_bearer)
        if path == adapter and name == identity.ADAPTER:
            return SimpleNamespace(ConnectDevice=connect_le)
        assert path == device and name == identity.DEVICE
        return SimpleNamespace(Connect=lambda **kwargs: calls.append('default'))

    central = SimpleNamespace(adapter=adapter, device=device, interface=interface)
    prior = identity.selected_bond(central, device, {identity.DEVICE: device_properties})
    assert prior['classic_bonded'] is True and prior['le_bonded'] is None
    record = {'prior_bond': identity.prior_bond({identity.DEVICE: device_properties})}
    deadline = time.monotonic() + 5
    identity.connect(central, True, device_properties, record, deadline)
    assert record['explicit_le_available'] is True and calls == ['explicit']
    identity.connect(central, True, device_properties, record, deadline)
    assert record['explicit_le_available'] is False and calls == ['explicit', 'explicit', 'default']


def exercise_inbound_identity():
    bluez_bus, peer_bus, other_bus = (dbus.SessionBus(private=True) for _ in range(3))
    for bus in (bluez_bus, peer_bus, other_bus):
        bus.set_exit_on_disconnect(False)
    try:
        assert bluez_bus.request_name(inbound_identity.BLUEZ) == dbus.bus.REQUEST_NAME_REPLY_PRIMARY_OWNER
        peer = ClassicPeer(SimpleNamespace(seconds=10), {})
        adapter = '/org/bluez/controller'
        device = adapter + '/fixture_peer'
        unrelated = adapter + '/other_peer'
        scope = inbound_identity.InboundIdentity(peer_bus, adapter, peer.loop)
        scope.preexisting.add(unrelated)
        record = inbound_identity.empty_record()
        expected = inbound_identity.write_value(bytes(range(16)))
        service = '/org/sunstone/service'
        read = inbound_identity.Characteristic(peer_bus, service + '/read', service, str(uuid4()),
                                               ['read'], record, value=b'synthetic', identity=scope)
        write = inbound_identity.Characteristic(peer_bus, service + '/write', service, str(uuid4()),
                                                ['write'], record, expected=expected, identity=scope)
        options = dbus.Dictionary({'device': dbus.ObjectPath(device), 'link': 'LE'}, signature='sv')

        def call(bus, obj, method, *args):
            api = dbus.Interface(bus.get_object(peer_bus.get_unique_name(), obj.path, introspect=False),
                                 inbound_identity.CHARACTERISTIC)
            return peer.call(getattr(api, method), *args)

        def refused(bus, obj, method, *args):
            try:
                call(bus, obj, method, *args)
            except dbus.DBusException as error:
                assert error.get_dbus_name() == inbound_identity.IdentityRejected._dbus_error_name
            else:
                raise AssertionError('unrelated GATT request was admitted')

        refused(other_bus, read, 'ReadValue', options)
        refused(bluez_bus, read, 'ReadValue', dbus.Dictionary({**options, 'link': 'BR/EDR'}, signature='sv'))
        refused(bluez_bus, read, 'ReadValue', dbus.Dictionary(
            {**options, 'device': dbus.ObjectPath(unrelated)}, signature='sv'))
        refused(bluez_bus, write, 'WriteValue', dbus.ByteArray(expected), options)
        assert bytes(call(bluez_bus, read, 'ReadValue', options)) == b'synthetic'
        refused(bluez_bus, write, 'WriteValue', dbus.ByteArray(b'wrong'), options)
        call(bluez_bus, write, 'WriteValue', dbus.ByteArray(expected), options)
        assert scope.device == device and not scope.complete
        assert bytes(call(bluez_bus, read, 'ReadValue', options)) == b'synthetic'
        scope.disconnected(unrelated)
        assert not scope.complete
        scope.disconnected(device)
        assert scope.complete and record['reads'] == 2 and record['writes_matching'] == 1
    finally:
        bluez_bus.close()
        peer_bus.close()
        other_bus.close()


def exercise_initiated_hid(secure):
    selected = '/org/bluez/controller/fixture_peer'
    other = '/org/bluez/controller/other_peer'
    args = SimpleNamespace(seconds=5, input='unused', profile='hid', hid_device_initiates=True)
    record = {'reports': 0, 'channels': 0}
    peer = ClassicPeer(args, record)
    peer.bluez = 'test-daemon'
    peer.selected_device = selected
    peer.adapter_properties = SimpleNamespace(Get=lambda interface, name: (
        list(services) if name == 'UUIDs' else 'fixture-source'))
    peer.call = lambda method, *arguments: method(*arguments)
    peer.properties = lambda: peer.devices[selected]
    pairs, services, endpoints = [], {}, []
    available = [socket.socketpair(type=socket.SOCK_SEQPACKET) for _ in range(2)]

    def register(name, service, **options):
        assert name in ('hid_service', 'inquiry_marker')
        assert options.keys() == {'ServiceRecord'}
        services[str(service)] = ElementTree.fromstring(options['ServiceRecord'])

    def disconnected():
        assert all(channel.fileno() >= 0 for channel in endpoints)
        peer.observe(identity.DEVICE, {'Connected': False}, [], selected)
        return GLib.SOURCE_REMOVE

    class Channel:
        def __init__(self):
            self.channel, witness = available[len(pairs)]
            endpoints.append(self.channel)
            pairs.append(witness)

        def __enter__(self):
            return self

        def __exit__(self, *unused):
            self.close()

        def close(self):
            self.channel.close()

        def fileno(self):
            return self.channel.fileno()

        def setblocking(self, value):
            assert value is False
            self.channel.setblocking(value)

        def setsockopt(self, level, name, value):
            assert (level, name, value) == (socket.SOL_BLUETOOTH, socket.BT_SECURITY,
                                            bytes((BT_SECURITY_MEDIUM, 0)))

        def bind(self, addr):
            assert addr == ('fixture-source', 0, 0, socket.BDADDR_BREDR)

        def connect_ex(self, endpoint):
            assert endpoint == ('selected-board', (HID_CONTROL_PSM, HID_INTERRUPT_PSM)[len(endpoints) - 1],
                                0, socket.BDADDR_BREDR)
            assert peer.devices[selected]['Bonded']
            self.endpoint = endpoint
            return EINPROGRESS

        def getsockopt(self, level, name, length=None):
            if (level, name) == (socket.SOL_SOCKET, socket.SO_ERROR):
                return 0
            assert (level, name, length) == (socket.SOL_BLUETOOTH, socket.BT_SECURITY, 2)
            return bytes((BT_SECURITY_MEDIUM, 16 if secure or self.endpoint[1] == HID_CONTROL_PSM else 0))

        def getpeername(self):
            return self.endpoint

        def send(self, data):
            assert self.endpoint[1] == HID_INTERRUPT_PSM
            if data == GAMEPAD:
                GLib.idle_add(disconnected)
            return self.channel.send(data)

    def create(family, kind, protocol):
        assert (family, kind, protocol) == (socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP)
        return Channel()

    def pair_other():
        peer.observe(identity.DEVICE, {'Connected': True, 'Bonded': True}, [], other)
        assert not pairs
        props = dict(Connected=True, Bonded=False, AddressType='public', Trusted=False, Address='selected-board')
        peer.observe(identity.DEVICE, props, [], selected)
        GLib.idle_add(pair_selected)
        return GLib.SOURCE_REMOVE

    def pair_selected():
        assert not pairs
        peer.observe(identity.DEVICE, {'Bonded': True}, [], selected)
        return GLib.SOURCE_REMOVE

    def publish(path, data):
        assert path == args.input and data == peer.fixture_uuid.bytes[::-1] + b'\x81\x08'
        assert len(services) == 2
        marker = services[str(peer.fixture_uuid)]
        assert marker.find("attribute[@id='0x0004']") is None
        record = next(value for key, value in services.items() if key != str(peer.fixture_uuid))
        assert record.find("attribute[@id='0x0001']/sequence/uuid[@value='0x1124']") is not None
        assert record.find("attribute[@id='0x0004']//uint16[@value='0x0011']") is not None
        assert record.find("attribute[@id='0x000d']//uint16[@value='0x0013']") is not None
        assert record.find("attribute[@id='0x0206']//text[@encoding='hex']") is not None
        GLib.idle_add(pair_other)

    try:
        with (patch.object(peer, 'setup'), patch.object(peer, 'register', side_effect=register),
              patch.object(peer, 'enable'), patch('bluetooth_classic_peer.publish_input', side_effect=publish),
              patch('bluetooth_classic_peer.socket', SimpleNamespace(**{**vars(socket), 'socket': create}))):
            try:
                peer.run()
            except FixtureError as error:
                assert str(error) == 'hid-inbound-identity-required'
            else:
                raise AssertionError('HID initiation admitted without inbound identity')
            peer.inbound_identified = True
            try:
                peer.run()
            except FixtureError as error:
                assert not secure and str(error) == 'hid-channel-security'
            else:
                assert secure and record['stage'] == 'complete'
        assert record['bonded'] and peer.created_bond == selected
        assert record['reports'] == (2 if secure else 0) and len(pairs) == 2
        assert all(channel.fileno() == -1 for channel in endpoints)
        assert pairs[0].recv(64) == b''
        if secure:
            assert pairs[1].recv(64) == KEYBOARD and pairs[1].recv(64) == GAMEPAD
        assert pairs[1].recv(64) == b''
    finally:
        for channel, witness in available:
            channel.close()
            witness.close()


def exercise_serial_stream():
    fixture, board = socket.socketpair()
    with fixture, board:
        fixture.setblocking(False)
        board.setblocking(False)
        send_buffer = fixture.getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
        total = 4 * send_buffer
        peer = ClassicPeer(SimpleNamespace(seconds=10, serial_stream_bytes=total), {})
        received = bytearray()

        def read_ready(channel, condition):
            received.extend(channel.recv(send_buffer))
            if len(received) == total:
                peer.loop.quit()
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        board.sendall(SERIAL)
        watch = GLib.io_add_watch(board, GLib.PRIORITY_DEFAULT, GLib.IO_IN, read_ready)
        try:
            peer.serial(fixture)
            peer.wait(lambda: len(received) == total, 'test-serial-read')
            assert received == serial_stream(0, total)
            assert peer.record['serial_bytes'] == total
            queue = peer.record['serial_queue']
            assert queue['socket_send_buffer_bytes'] == send_buffer and queue['send_calls'] >= 4
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)


def exercise_serial_tx_stream():
    fixture, board = socket.socketpair()
    with fixture, board:
        fixture.setblocking(False)
        board.setblocking(False)
        total = 32768
        peer = ClassicPeer(SimpleNamespace(seconds=10, serial_stream_bytes=0, serial_tx_stream_bytes=total), {})
        sent = 0
        payload = memoryview(serial_stream(0, total))

        def write_ready(channel, condition):
            nonlocal sent
            try:
                written = channel.send(payload[sent:sent + 1012])
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            sent += written
            if sent == total:
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        watch = GLib.io_add_watch(board, GLib.PRIORITY_DEFAULT, GLib.IO_OUT, write_ready)
        try:
            peer.serial(fixture)
            assert sent == total
            assert peer.record['serial_rx_bytes'] == total
            assert peer.record['serial_bytes'] == len(SERIAL)
            diag = peer.record['serial_rx_diag']
            assert diag['socket_receive_buffer_bytes'] > 0
            assert diag['recv_calls'] >= 1
            assert diag['recv_bytes_min'] >= 1 and diag['recv_bytes_max'] <= total
            assert sum(diag['inter_read_hist'].values()) == diag['inter_read_us']['count']
            assert diag['inter_read_us']['count'] == diag['recv_calls'] - 1
            assert 'peer_rssi' not in diag
            ack = bytearray()
            board.setblocking(True)
            while len(ack) < len(SERIAL):
                chunk = board.recv(len(SERIAL) - len(ack))
                assert chunk
                ack.extend(chunk)
            assert ack == SERIAL
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)


if __name__ == '__main__':
    exercise()
    exercise_identity()
    exercise_bearer_selection()
    exercise_inbound_identity()
    exercise_initiated_hid(secure=True)
    exercise_initiated_hid(secure=False)
    exercise_serial_stream()
    exercise_serial_tx_stream()
    print('Classic service authorization, LE identity, outbound HID and bulk serial checks passed')
