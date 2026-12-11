#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise Classic service authorization on an isolated D-Bus session."""

import time
from types import SimpleNamespace
from unittest.mock import patch
from uuid import uuid4

import dbus
import dbus.mainloop.glib
import dbus.service

from bluetooth_classic_peer import ClassicPeer, FixtureError, MANAGER, PairingAgent, Rejected
from bluetooth_hid_peer import AGENT, AGENT_PATH
import bluetooth_central as identity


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
            self.manager = SimpleNamespace(GetManagedObjects=lambda **args: {device: attributes})

        def close(self, receipt):
            receipt['disconnected'] = True

        def interface(self, path, name):
            assert path == self.adapter and name == identity.ADAPTER
            return SimpleNamespace(RemoveDevice=lambda target, **args: removed.append(target))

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


if __name__ == '__main__':
    exercise()
    exercise_identity()
    exercise_bearer_selection()
    print('Classic service authorization passed for both HID channels and refused unrelated requests')
