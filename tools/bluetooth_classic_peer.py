#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Emulate a Classic HID device or RFCOMM serial peer through BlueZ."""
import argparse
import json
from math import ceil
from pathlib import Path
import signal
import socket
from types import SimpleNamespace
import uuid

import dbus
import dbus.service
from gi.repository import GLib

import bluetooth_central as identity
import bluetooth_peer as inbound_identity
from bluetooth_hid_peer import (
    ADAPTER, AGENT, AGENT_PATH, BLUEZ, DEVICE, OBJECT_MANAGER, PROPERTIES,
    FixtureError, Peer, Rejected, publish_input,
)

PROFILE = 'org.bluez.Profile1'
MANAGER = 'org.bluez.ProfileManager1'
KEYBOARD = bytes.fromhex('a1010000040000000000')
GAMEPAD = bytes.fromhex('a1020102fd')
SERIAL = b'Sunstone'
# A keyboard with six key codes, then a game pad with one button and X/Y.
REPORT_MAP = (
    '05010906a1018501050719e029e715002501750195088102950175088101'
    '95067508150025650507190029658100c0'
    '05010905a101850205091901290115002501750195018102750795018101'
    '0501093009311581257f750895028102c0'
)


def serial_stream(start, length):
    return bytes((((offset * 2654435761) ^ ((offset >> 8) * 2246822519)) >> 24) & 255
                 for offset in range(start, start + length))


def service_record(marker, mode):
    primary = '0x1124' if mode == 'hid' else '0x1101'
    layers = '<uuid value="0x0100"/>'
    if mode == 'hid':
        layers += '<uint16 value="0x0011"/>'
        upper = '<uuid value="0x0011"/>'
        extra = (
            '<attribute id="0x000d"><sequence><sequence>'
            '<sequence><uuid value="0x0100"/><uint16 value="0x0013"/></sequence>'
            '<sequence><uuid value="0x0011"/></sequence></sequence></sequence></attribute>'
            '<attribute id="0x0206"><sequence><sequence><uint8 value="0x22"/>'
            f'<text encoding="hex" value="{REPORT_MAP}"/></sequence></sequence></attribute>'
        )
    else:
        upper = '<uuid value="0x0003"/><uint8 value="0x01"/>'
        extra = ''
    return (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<record><attribute id="0x0001"><sequence>'
        f'<uuid value="{marker}"/><uuid value="{primary}"/>'
        '</sequence></attribute><attribute id="0x0004"><sequence>'
        f'<sequence>{layers}</sequence><sequence>{upper}</sequence>'
        '</sequence></attribute><attribute id="0x0005"><sequence><uuid value="0x1002"/></sequence></attribute>'
        f'{extra}</record>'
    )


class PairingAgent(dbus.service.Object):
    def __init__(self, peer):
        self.peer = peer
        super().__init__(peer.bus, AGENT_PATH)

    @dbus.service.method(AGENT, sender_keyword='sender')
    def Release(self, sender):
        if sender == self.peer.bluez:
            self.peer.agent_registered = False

    @dbus.service.method(AGENT, in_signature='o', sender_keyword='sender')
    def RequestAuthorization(self, device, sender):
        if sender == self.peer.bluez:
            self.peer.witness('authorization-request')
        self.peer.claim(device, sender, pairing=True)

    @dbus.service.method(AGENT, in_signature='ou', sender_keyword='sender')
    def RequestConfirmation(self, device, passkey, sender):
        if sender == self.peer.bluez:
            self.peer.witness('numeric-comparison-refused')
        raise Rejected()

    @dbus.service.method(AGENT, in_signature='os', sender_keyword='sender')
    def AuthorizeService(self, device, uuid, sender):
        if sender != self.peer.bluez or str(uuid).lower() not in self.peer.profile_uuids:
            raise Rejected()
        self.peer.witness('service-authorization-request')
        properties = self.peer.devices.get(device, {})
        if not properties.get('Connected') or not properties.get('Bonded'):
            self.peer.witness('service-bond-not-ready')
            raise Rejected()
        self.peer.claim(device, sender, pairing=False)
        self.peer.witness('service-authorized')

    @dbus.service.method(AGENT)
    def Cancel(self):
        pass


class Profile(dbus.service.Object):
    def __init__(self, peer, name):
        self.peer = peer
        self.path = '/org/sunstone/classic/' + name
        self.channel = None
        self.watch = None
        super().__init__(peer.bus, self.path)

    @dbus.service.method(PROFILE, sender_keyword='sender')
    def Release(self, sender):
        if sender == self.peer.bluez:
            self.close()

    @dbus.service.method(PROFILE, in_signature='oha{sv}', sender_keyword='sender')
    def NewConnection(self, device, fd, properties, sender):
        if self.channel is not None:
            raise Rejected()
        self.peer.claim(device, sender, pairing=False)
        self.channel = socket.socket(fileno=fd.take())
        self.channel.setblocking(False)
        self.watch = GLib.io_add_watch(self.channel, GLib.PRIORITY_DEFAULT,
                                       GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL, self.disconnected)
        self.peer.record['channels'] += 1
        self.peer.loop.quit()

    @dbus.service.method(PROFILE, in_signature='o', sender_keyword='sender')
    def RequestDisconnection(self, device, sender):
        if sender == self.peer.bluez and device == self.peer.device:
            self.close()

    def disconnected(self, fd, condition):
        self.watch = None
        self.close()
        return GLib.SOURCE_REMOVE

    def close(self):
        if self.watch is not None:
            GLib.source_remove(self.watch)
            self.watch = None
        if self.channel is not None:
            self.channel.close()
            self.channel = None
            self.peer.loop.quit()


class ClassicPeer(Peer):
    def __init__(self, args, record):
        super().__init__(args, record)
        self.profiles = []
        self.profile_uuids = set()
        self.saved_properties = {}
        self.prior_bonds = set()
        self.devices = {}
        self.selected_device = None
        self.identity_central = None

    def stop(self):
        if self.identity_central is not None:
            self.identity_central.stop()
        return super().stop()

    def identify(self, inputs, clear_stale_test_bond):
        central = identity.Central()
        self.identity_central = central
        receipt = {'checks': {}, 'cleanup_errors': []}
        self.record['identity'] = receipt
        args = SimpleNamespace(input=inputs, seconds=self.args.seconds,
                               observe_prior_bond=True, require_new_connection=True)
        try:
            try:
                identity.run(args, central, receipt)
            except identity.FixtureError as error:
                raise FixtureError(str(error)) from error
        finally:
            try:
                central.close(receipt)
            finally:
                self.identity_central = None
                publish_input(self.args.record, (json.dumps(self.record, sort_keys=True) + '\n').encode())
        if receipt['cleanup_errors'] or not receipt.get('disconnected'):
            raise FixtureError('identity-disconnect')
        self.keep_identified(central, receipt, clear_stale_test_bond)

    def identify_inbound(self, inputs, clear_stale_test_bond, replace_fixture_bond):
        receipt = inbound_identity.empty_record()
        self.record['identity'] = receipt
        timeout = GLib.timeout_add_seconds(ceil(self.args.seconds), self.loop.quit)
        try:
            try:
                scope = inbound_identity.serve(SimpleNamespace(input=inputs), receipt, self.loop, identify=True)
            except SystemExit as error:
                raise FixtureError(str(error)) from error
        finally:
            if GLib.MainContext.default().find_source_by_id(timeout):
                GLib.source_remove(timeout)
        try:
            if receipt['errors'] or not scope.complete:
                raise FixtureError('inbound-identity-incomplete')
            receipt['read_write_match'] = True
            receipt['disconnected'] = True
            central = identity.Central()
            central.bus, central.adapter, central.device = scope.bus, scope.adapter, scope.device
            central.manager = central.interface('/', OBJECT_MANAGER)
            before = central.manager.GetManagedObjects(timeout=identity.METHOD_SECONDS).get(scope.device, {})
            prior = identity.selected_bond(central, scope.device, before)
            receipt['prior_bond'] = prior
            states = tuple(prior['device_' + key] for key in ('paired', 'bonded', 'trusted'))
            if states != scope.prior.get(scope.device, (False, False, False)):
                raise FixtureError('test-board-state-changed')
            self.keep_identified(central, receipt, clear_stale_test_bond, replace_fixture_bond)
        finally:
            scope.bus.close()
            publish_input(self.args.record, (json.dumps(self.record, sort_keys=True) + '\n').encode())

    def keep_identified(self, central, receipt, clear_stale_test_bond, replace_fixture_bond=False):
        prior = receipt['prior_bond']
        if not prior['public_identity'] or prior['device_connected'] is not False:
            raise FixtureError('identity-transport-mismatch')
        self.selected_device = central.device
        if all(prior[key] is False for key in ('device_paired', 'device_bonded', 'device_trusted')):
            return
        if not (clear_stale_test_bond or replace_fixture_bond):
            raise FixtureError('identified-board-has-prior-bond')
        if prior['device_trusted'] is not False:
            raise FixtureError('test-bond-removal-not-scoped')
        if replace_fixture_bond:
            if (not receipt.get('read_write_match') or not receipt.get('disconnected') or
                    prior['device_bonded'] is not True or prior['classic_bonded'] is False or
                    prior['le_paired'] is True or prior['le_bonded'] is True):
                raise FixtureError('fixture-bond-replacement-not-scoped')
        elif (prior['classic_bonded'] is not True or prior['le_paired'] is not False or
              prior['le_bonded'] is not False):
            raise FixtureError('test-bond-removal-not-scoped')
        # RemoveDevice affects both bearers. Hold the selected public object
        # path in memory and require an unchanged snapshot before removal.
        after = central.manager.GetManagedObjects(timeout=identity.METHOD_SECONDS)
        current = after.get(self.selected_device, {})
        if identity.selected_bond(central, self.selected_device, current) != prior:
            raise FixtureError('test-board-state-changed')
        central.interface(central.adapter, ADAPTER).RemoveDevice(
            dbus.ObjectPath(self.selected_device), timeout=identity.METHOD_SECONDS)
        remaining = central.manager.GetManagedObjects(timeout=identity.METHOD_SECONDS).get(self.selected_device, {})
        if any(remaining.get(DEVICE, {}).get(key) for key in ('Paired', 'Bonded')):
            raise FixtureError('fixture-bond-still-present')
        receipt['replaced_fixture_bond' if replace_fixture_bond else 'cleared_test_bond'] = True

    def added(self, path, interfaces):
        if DEVICE in interfaces:
            self.devices[path] = dict(interfaces[DEVICE])

    def removed(self, path, interfaces):
        if DEVICE in interfaces:
            self.devices.pop(path, None)

    def observe(self, interface, changed, invalidated, path):
        properties = self.devices.setdefault(path, {})
        properties.update(changed)
        for name in invalidated:
            properties.pop(name, None)

    def witness(self, event):
        counts = self.record.setdefault('pairing_callbacks', {})
        counts[event] = counts.get(event, 0) + 1

    def claim(self, device, sender, pairing):
        if sender != self.bluez:
            raise Rejected()
        if self.selected_device is not None and device != self.selected_device:
            self.witness('different-fixture-peer')
            raise Rejected()
        if self.device not in (None, device) or device in self.prior_bonds:
            self.witness('ineligible-peer')
            raise Rejected()
        if self.device is None:
            # BlueZ's agent method is already a D-Bus callback. A nested
            # GetAll on that connection cannot dispatch its own reply.
            props = self.devices.get(device, {})
            if not props.get('Connected'):
                self.witness('connection-property-not-ready')
                raise Rejected()
            if props.get('Trusted') or 'Bonded' not in props:
                self.witness('bond-property-ineligible')
                raise Rejected()
            if pairing == bool(props['Bonded']):
                self.witness('unexpected-bond-state')
                raise Rejected()
            self.witness('peer-admitted')
            self.device = self.created_bond = device
            self.loop.quit()

    def setup(self):
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.bus = dbus.SystemBus(private=True)
        self.bus.set_exit_on_disconnect(False)
        self.bluez = self.bus.get_name_owner(BLUEZ)
        managed = self.call(self.interface('/', OBJECT_MANAGER).GetManagedObjects)
        adapters = [path for path, interfaces in managed.items() if interfaces.get(ADAPTER, {}).get('Powered')]
        if len(adapters) != 1:
            raise FixtureError('classic-adapter-selection')
        self.adapter = adapters[0]
        for path, interfaces in managed.items():
            self.added(path, interfaces)
        self.bus.add_signal_receiver(self.observe, bus_name=BLUEZ, dbus_interface=PROPERTIES,
                                     signal_name='PropertiesChanged', arg0=DEVICE, path_keyword='path')
        self.bus.add_signal_receiver(self.added, bus_name=BLUEZ, dbus_interface=OBJECT_MANAGER,
                                     signal_name='InterfacesAdded')
        self.bus.add_signal_receiver(self.removed, bus_name=BLUEZ, dbus_interface=OBJECT_MANAGER,
                                     signal_name='InterfacesRemoved')
        self.prior_bonds.update(path for path, interfaces in managed.items()
                                if any(interfaces.get(DEVICE, {}).get(k) for k in ('Paired', 'Bonded', 'Trusted')))
        self.adapter_api = self.interface(self.adapter, ADAPTER)
        self.adapter_properties = self.interface(self.adapter, PROPERTIES)
        self.agent_manager = self.interface('/org/bluez', 'org.bluez.AgentManager1')
        self.profile_manager = self.interface('/org/bluez', MANAGER)
        self.agent = PairingAgent(self)
        self.call(self.agent_manager.RegisterAgent, dbus.ObjectPath(AGENT_PATH), 'NoInputNoOutput')
        self.agent_registered = True
        self.call(self.agent_manager.RequestDefaultAgent, dbus.ObjectPath(AGENT_PATH))

    def register(self, name, marker, **options):
        profile = Profile(self, name)
        # BlueZ applies separate service authorization to custom profiles.
        # The default agent accepts only the UUIDs this fixture registered.
        self.call(self.profile_manager.RegisterProfile, dbus.ObjectPath(profile.path), str(marker),
                  dbus.Dictionary({'Role': 'server', 'RequireAuthentication': True,
                                   'RequireAuthorization': True, **options}, signature='sv'))
        self.profile_uuids.add(str(marker).lower())
        self.profiles.append(profile)
        return profile

    def register_marker(self):
        record = ('<?xml version="1.0" encoding="UTF-8"?>'
                  '<record><attribute id="0x0001"><sequence>'
                  f'<uuid value="{self.fixture_uuid}"/>'
                  '</sequence></attribute><attribute id="0x0005"><sequence>'
                  '<uuid value="0x1002"/></sequence></attribute></record>')
        self.register('inquiry_marker', self.fixture_uuid, ServiceRecord=record)

    def require_marker(self):
        if str(self.fixture_uuid) not in self.call(self.adapter_properties.Get, ADAPTER, 'UUIDs'):
            raise FixtureError('inquiry-marker-not-registered')

    def enable(self, name):
        original = self.call(self.adapter_properties.Get, ADAPTER, name)
        if not original:
            self.saved_properties[name] = original
            self.call(self.adapter_properties.Set, ADAPTER, name, dbus.Boolean(True, variant_level=1))

    def serial(self, channel):
        received = bytearray()
        ended = False

        def read_ready(unused, condition):
            nonlocal ended
            try:
                data = channel.recv(len(SERIAL) - len(received))
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except OSError:
                data = b''
            received.extend(data)
            ended = not data or bool(condition & GLib.IO_HUP)
            self.loop.quit()
            return len(received) < len(SERIAL) and not ended

        watch = GLib.io_add_watch(channel, GLib.PRIORITY_DEFAULT, GLib.IO_IN | GLib.IO_HUP, read_ready)
        try:
            self.wait(lambda: len(received) == len(SERIAL) or ended, 'serial-input')
            if received != SERIAL:
                raise FixtureError('serial-trigger')
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        stream = self.args.serial_stream_bytes
        total = stream or len(received)
        sent = 0

        def write_ready(unused, condition):
            nonlocal sent, ended
            if condition & (GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL):
                ended = True
            else:
                data = serial_stream(sent, min(128, total - sent)) if stream else received[sent:]
                try:
                    written = channel.send(data)
                    ended = not written
                    sent += written
                except BlockingIOError:
                    return GLib.SOURCE_CONTINUE
                except OSError:
                    ended = True
            if ended or sent == total:
                self.loop.quit()
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        watch = GLib.io_add_watch(channel, GLib.PRIORITY_DEFAULT,
                                 GLib.IO_OUT | GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL, write_ready)
        try:
            self.wait(lambda: sent == total or ended, 'serial-stream')
            if sent != total:
                raise FixtureError('short-serial-stream')
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        self.record['serial_bytes'] = sent

    def exchange(self, profiles):
        self.wait(lambda: all(profile.channel is not None for profile in profiles), 'authenticated-channels')
        if not self.bond_present(self.properties()):
            raise FixtureError('classic-bond-missing')
        self.record['bonded'] = True
        channel = profiles[-1].channel
        if self.args.profile == 'hid':
            for packet in (KEYBOARD, GAMEPAD):
                if channel.send(packet) != len(packet):
                    raise FixtureError('short-report')
                self.record['reports'] += 1
        else:
            self.serial(channel)
        self.wait(lambda: all(profile.channel is None for profile in profiles), 'disconnect')

    def run(self):
        self.setup()
        self.record['stage'] = 'register'
        if self.args.profile == 'hid':
            service = uuid.uuid4()
            profiles = (
                self.register('control', service, PSM=dbus.UInt16(0x11),
                              ServiceRecord=service_record(service, 'hid')),
                self.register('interrupt', uuid.uuid4(), PSM=dbus.UInt16(0x13)),
            )
            self.register_marker()
        else:
            profiles = (self.register('serial', self.fixture_uuid, Channel=dbus.UInt16(1),
                                      ServiceRecord=service_record(self.fixture_uuid, 'spp')),)
        self.require_marker()
        self.enable('Pairable')
        self.enable('Discoverable')
        payload = self.fixture_uuid.bytes[::-1] + bytes([1 if self.args.profile == 'hid' else 2, 8])
        publish_input(self.args.input, payload)
        self.record['stage'] = 'exchange'
        self.exchange(profiles)
        self.record['stage'] = 'complete'

    def close(self):
        if self.bus is None:
            return
        actions = []
        for profile in self.profiles:
            profile.close()
            actions.append(('unregister-profile', lambda p=profile: self.call(
                self.profile_manager.UnregisterProfile, dbus.ObjectPath(p.path), cleanup=True)))
        for name, state in reversed(self.saved_properties.items()):
            actions.append(('restore-property', lambda n=name, s=state: self.call(
                self.adapter_properties.Set, ADAPTER, n, dbus.Boolean(s, variant_level=1), cleanup=True)))
        actions.extend([('forget-fixture-bond', lambda: self.forget_bond(cleanup=True)),
                        ('unregister-agent', self.unregister_agent)])
        for label, action in actions:
            try:
                action()
            except (dbus.DBusException, FixtureError):
                self.record['cleanup_errors'].append(label)
        self.bus.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--profile', choices=('hid', 'spp'), required=True)
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--record', type=Path, required=True)
    parser.add_argument('--seconds', type=int, default=1800)
    parser.add_argument('--serial-stream-bytes', type=int, default=0,
                        help='Send this many patterned bytes after the serial trigger.')
    identity_input = parser.add_mutually_exclusive_group()
    identity_input.add_argument('--identify-input', type=Path,
                                help='publish a board peripheral input and bind the Classic peer to its LE identity')
    identity_input.add_argument('--identify-central-input', type=Path,
                                help='publish a board central input and identify it through the inbound LE exchange')
    replacement = parser.add_mutually_exclusive_group()
    replacement.add_argument('--clear-stale-test-bond', action='store_true',
                             help='after identifying the board, remove only a confirmed Classic-only test bond')
    replacement.add_argument('--replace-identified-fixture-bond', action='store_true',
                             help='remove the verified scratch board’s aggregate bond after the inbound exchange')
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error('--seconds must be positive')
    if args.clear_stale_test_bond and not (args.identify_input or args.identify_central_input):
        parser.error('--clear-stale-test-bond requires an identity input')
    if args.replace_identified_fixture_bond and not args.identify_central_input:
        parser.error('--replace-identified-fixture-bond requires --identify-central-input')
    if not 0 <= args.serial_stream_bytes <= 0xffffffff or (args.serial_stream_bytes and args.profile != 'spp'):
        parser.error('--serial-stream-bytes requires SPP and a 32-bit byte count')
    record = {'stage': 'prepare', 'channels': 0, 'reports': 0, 'serial_bytes': 0,
              'bonded': False, 'pairing_callbacks': {}, 'errors': [], 'cleanup_errors': []}
    peer = ClassicPeer(args, record)
    for number in (signal.SIGINT, signal.SIGTERM):
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, number, peer.stop)
    try:
        if args.identify_input:
            peer.identify(args.identify_input, args.clear_stale_test_bond)
        if args.identify_central_input:
            peer.identify_inbound(args.identify_central_input, args.clear_stale_test_bond,
                                  args.replace_identified_fixture_bond)
        peer.run()
    except FixtureError as error:
        record['errors'].append(str(error))
    except dbus.DBusException as error:
        record['errors'].append(error.get_dbus_name() or 'dbus')
    except Exception as error:
        record['errors'].append(type(error).__name__)
    finally:
        peer.close()
        publish_input(args.record, (json.dumps(record, sort_keys=True) + '\n').encode())
    return int(record['stage'] != 'complete' or bool(record['cleanup_errors']))


if __name__ == '__main__':
    raise SystemExit(main())
