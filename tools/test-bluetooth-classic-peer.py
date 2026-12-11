#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise Classic service authorization on an isolated D-Bus session."""

from types import SimpleNamespace
from uuid import uuid4

import dbus
import dbus.mainloop.glib
import dbus.service

from bluetooth_classic_peer import ClassicPeer, MANAGER, PairingAgent, Rejected
from bluetooth_hid_peer import AGENT, AGENT_PATH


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
    finally:
        bluez_bus.close()
        peer_bus.close()
        other_bus.close()


if __name__ == '__main__':
    exercise()
    print('Classic service authorization passed for both HID channels and refused unrelated requests')
