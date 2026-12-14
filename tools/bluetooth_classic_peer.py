#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Emulate a Classic HID device or RFCOMM serial peer through BlueZ."""
import argparse
from array import array
from errno import EAGAIN, EALREADY, EINPROGRESS, EINTR
import fcntl
import json
from math import ceil
from pathlib import Path
import signal
import socket
import termios
import time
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
HID_CONTROL_PSM, HID_INTERRUPT_PSM = 0x11, 0x13
HID_DEVICE_INITIATES = 0x80
BT_SECURITY_MEDIUM = 2  # Linux include/net/bluetooth/bluetooth.h
SOCKET_END = GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL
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
        self.inbound_identified = False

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
            self.inbound_identified = True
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
            if path == self.selected_device:
                self.loop.quit()

    def removed(self, path, interfaces):
        if DEVICE in interfaces:
            self.devices.pop(path, None)
            if path == self.selected_device:
                self.loop.quit()

    def observe(self, interface, changed, invalidated, path):
        properties = self.devices.setdefault(path, {})
        properties.update(changed)
        for name in invalidated:
            properties.pop(name, None)
        # Waits read the identified or claimed device's properties.
        if path is not None and path in (self.selected_device, self.device):
            self.loop.quit()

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
        self.await_pairable()

    def await_pairable(self):
        # BlueZ requests Bondable when assigning a default agent. A second
        # Set can hit the pending management command before its reply.
        pairable = None

        def changed(interface, values, invalidated):
            nonlocal pairable
            if 'Pairable' in values:
                pairable = bool(values['Pairable'])
                self.loop.quit()

        match = self.bus.add_signal_receiver(changed, bus_name=BLUEZ, dbus_interface=PROPERTIES,
                                             signal_name='PropertiesChanged', path=self.adapter, arg0=ADAPTER)
        try:
            current = self.call(self.adapter_properties.Get, ADAPTER, 'Pairable')
            if pairable is None:
                pairable = bool(current)
            self.wait(lambda: pairable, 'default-agent-pairable',
                      min(self.deadline, time.monotonic() + identity.METHOD_SECONDS))
        finally:
            match.remove()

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

    def serial_tx_receive(self, channel, total):
        received = 0
        ended = False
        first_ns = None
        last_ns = None
        prev_ns = None
        first_bytes = 0
        mismatched = False
        rcvbuf = channel.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
        recv_sizes = []
        inter_read_us = []
        fionread_max = None
        fionread_unavailable = False

        def read_ready(unused, condition):
            nonlocal received, ended, first_ns, last_ns, prev_ns, first_bytes, mismatched
            nonlocal fionread_max, fionread_unavailable
            if not fionread_unavailable:
                queued = array('i', [0])
                try:
                    fcntl.ioctl(channel, termios.FIONREAD, queued, True)
                except OSError:
                    fionread_unavailable = True
                else:
                    if fionread_max is None or queued[0] > fionread_max:
                        fionread_max = queued[0]
            try:
                data = channel.recv(min(65536, total - received))
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except OSError:
                data = b''
            if data:
                now_ns = time.monotonic_ns()
                if first_ns is None:
                    first_ns = now_ns
                    first_bytes = len(data)
                if prev_ns is not None:
                    inter_read_us.append((now_ns - prev_ns) / 1000.0)
                prev_ns = now_ns
                last_ns = now_ns
                recv_sizes.append(len(data))
                if data != serial_stream(received, len(data)):
                    mismatched = True
                    ended = True
                else:
                    received += len(data)
            ended = ended or not data or bool(condition & GLib.IO_HUP)
            if received == total or ended:
                self.loop.quit()
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        watch = GLib.io_add_watch(channel, GLib.PRIORITY_DEFAULT, GLib.IO_IN | GLib.IO_HUP, read_ready)
        try:
            self.wait(lambda: received == total or ended, 'serial-tx-stream')
            if mismatched:
                raise FixtureError('serial-tx-mismatch')
            if received != total:
                raise FixtureError('short-serial-tx-stream')
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        span_ns = (last_ns - first_ns) if first_ns is not None and last_ns is not None else 0
        self.record['serial_rx_bytes'] = received
        self.record['serial_rx_first_bytes'] = first_bytes
        self.record['serial_rx_span_ns'] = span_ns
        if span_ns > 0:
            self.record['serial_rx_rate_bytes_per_s'] = (received - first_bytes) * 1000000000 / span_ns
        gap_edges = (2000.0, 4500.0, 7000.0, 10500.0, 16000.0, 25000.0, 40000.0)
        gap_labels = ('<2ms', '2-4.5ms', '4.5-7ms', '7-10.5ms', '10.5-16ms', '16-25ms', '25-40ms', '>=40ms')
        gap_counts = [0] * 8
        for gap in inter_read_us:
            bucket = next((i for i, edge in enumerate(gap_edges) if gap < edge), 7)
            gap_counts[bucket] += 1
        sorted_gaps = sorted(inter_read_us)

        def pct(values, fraction):
            return values[min(len(values) - 1, int(len(values) * fraction))] if values else None

        diag = {
            'socket_receive_buffer_bytes': rcvbuf,
            'recv_calls': len(recv_sizes),
            'recv_bytes_min': min(recv_sizes) if recv_sizes else None,
            'recv_bytes_max': max(recv_sizes) if recv_sizes else None,
            'recv_bytes_mean': sum(recv_sizes) / len(recv_sizes) if recv_sizes else None,
            'fionread_max_bytes': fionread_max,
            'inter_read_us': {
                'count': len(sorted_gaps),
                'min': sorted_gaps[0] if sorted_gaps else None,
                'p50': pct(sorted_gaps, 0.50),
                'p90': pct(sorted_gaps, 0.90),
                'p99': pct(sorted_gaps, 0.99),
                'max': sorted_gaps[-1] if sorted_gaps else None,
                'mean': sum(sorted_gaps) / len(sorted_gaps) if sorted_gaps else None,
            },
            'inter_read_hist': dict(zip(gap_labels, gap_counts)),
        }
        peer_path = self.selected_device or self.created_bond
        peer_props = self.devices.get(peer_path) if peer_path else None
        if peer_props and 'RSSI' in peer_props:
            diag['peer_rssi'] = int(peer_props['RSSI'])
        self.record['serial_rx_diag'] = diag
        pending = memoryview(SERIAL)
        ack_ended = False

        def write_ack(unused, condition):
            nonlocal pending, ack_ended
            if condition & (GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL):
                ack_ended = True
            else:
                try:
                    written = channel.send(pending)
                    ack_ended = not written
                    pending = pending[written:]
                except BlockingIOError:
                    return GLib.SOURCE_CONTINUE
                except OSError:
                    ack_ended = True
            if ack_ended or not pending:
                self.loop.quit()
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        watch = GLib.io_add_watch(channel, GLib.PRIORITY_DEFAULT,
                                  GLib.IO_OUT | GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL, write_ack)
        try:
            self.wait(lambda: not pending or ack_ended, 'serial-tx-ack')
            if pending:
                raise FixtureError('short-serial-tx-ack')
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        self.record['serial_bytes'] = len(SERIAL)

    def serial(self, channel):
        tx_stream = getattr(self.args, 'serial_tx_stream_bytes', 0)
        if tx_stream:
            self.serial_tx_receive(channel, tx_stream)
            return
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
        pending = memoryview(b'' if stream else received)
        if stream:
            send_buffer = channel.getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
            queue = {'socket_send_buffer_bytes': send_buffer, 'send_calls': 0,
                     'short_writes': 0, 'would_block': 0, 'minimum_send_memory_headroom_bytes': None}
            self.record['serial_queue'] = queue
            queued_at = time.monotonic_ns()

        def write_ready(unused, condition):
            nonlocal sent, ended, pending
            if condition & (GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL):
                ended = True
            else:
                if not pending:
                    # Bound staging by the real socket buffer. Linux splits a
                    # write into RFCOMM frames at the negotiated DLC MTU.
                    pending = memoryview(serial_stream(sent, min(send_buffer, total - sent)))
                if stream:
                    queue['send_calls'] += 1
                try:
                    written = channel.send(pending)
                    ended = not written
                    sent += written
                    if stream and written < len(pending):
                        queue['short_writes'] += 1
                    pending = pending[written:]
                except BlockingIOError:
                    if stream:
                        queue['would_block'] += 1
                except OSError:
                    ended = True
                if stream and not ended and not queue.get('headroom_unavailable'):
                    # Linux Bluetooth defines TIOCOUTQ as write-memory
                    # headroom, including skb accounting, rather than payload.
                    headroom = array('i', [0])
                    try:
                        fcntl.ioctl(channel, termios.TIOCOUTQ, headroom, True)
                    except OSError:
                        queue['headroom_unavailable'] = True
                    else:
                        previous = queue['minimum_send_memory_headroom_bytes']
                        queue['minimum_send_memory_headroom_bytes'] = (
                            headroom[0] if previous is None else min(previous, headroom[0]))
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
        if stream:
            queue['enqueue_us'] = (time.monotonic_ns() - queued_at) // 1000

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

    def hid_writable(self, channel, operation, stage, seconds=identity.METHOD_SECONDS):
        result = []

        def ready(unused, events):
            try:
                error = channel.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
                if error or events & SOCKET_END:
                    raise FixtureError(stage + '-socket')
                result.append(operation())
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except (OSError, FixtureError) as error:
                result.append(error)
            self.loop.quit()
            return GLib.SOURCE_REMOVE

        watch = GLib.io_add_watch(channel.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_OUT | SOCKET_END, ready)
        try:
            deadline = min(self.deadline, time.monotonic() + seconds)
            self.wait(lambda: bool(result), stage, deadline)
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        if isinstance(result[0], Exception):
            raise result[0]
        return result[0]

    def open_hid_channel(self, local, remote, psm):
        channel = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP)
        try:
            channel.setblocking(False)
            channel.setsockopt(socket.SOL_BLUETOOTH, socket.BT_SECURITY, bytes((BT_SECURITY_MEDIUM, 0)))
            channel.bind((local, 0, 0, socket.BDADDR_BREDR))
            error = channel.connect_ex((remote, psm, 0, socket.BDADDR_BREDR))
            if error in (EINPROGRESS, EAGAIN, EALREADY, EINTR):
                self.hid_writable(channel, lambda: None, 'hid-connect')
            elif error:
                raise FixtureError('hid-connect-socket')
            address, port = channel.getpeername()[:2]
            level, key_size = channel.getsockopt(socket.SOL_BLUETOOTH, socket.BT_SECURITY, 2)
            if address.upper() != remote.upper() or port != psm or level < BT_SECURITY_MEDIUM or not key_size:
                raise FixtureError('hid-channel-security')
        except BaseException:
            channel.close()
            raise
        self.record['channels'] += 1
        return channel

    def exchange_initiated_hid(self):
        target = self.selected_device

        def fresh_classic_bond(properties):
            return (properties.get('Connected') and properties.get('Bonded') and
                    not properties.get('Trusted', True) and properties.get('AddressType') == 'public')

        self.wait(lambda: fresh_classic_bond(self.devices.get(target, {})), 'hid-board-bond')
        self.claim(target, self.bluez, pairing=False)
        properties = self.properties()
        if not fresh_classic_bond(properties):
            raise FixtureError('hid-board-bond-changed')
        self.record['bonded'] = True
        self.record['stage'] = 'hid-bonded'
        local = str(self.call(self.adapter_properties.Get, ADAPTER, 'Address'))
        remote = str(properties['Address'])
        with self.open_hid_channel(local, remote, HID_CONTROL_PSM):
            self.record['stage'] = 'hid-control'
            with self.open_hid_channel(local, remote, HID_INTERRUPT_PSM) as interrupt:
                self.record['stage'] = 'hid-interrupt'
                for packet in (KEYBOARD, GAMEPAD):
                    if self.hid_writable(interrupt, lambda: interrupt.send(packet), 'hid-report') != len(packet):
                        raise FixtureError('short-report')
                    self.record['reports'] += 1
                self.wait(lambda: not self.devices.get(target, {}).get('Connected'), 'hid-disconnect')

    def run(self):
        initiates = self.args.hid_device_initiates
        if initiates and (not self.inbound_identified or self.selected_device is None):
            raise FixtureError('hid-inbound-identity-required')
        self.setup()
        self.record['stage'] = 'register'
        payload_profile = 1 if self.args.profile == 'hid' else 2
        if initiates:
            if self.selected_device in self.prior_bonds or self.devices.get(self.selected_device, {}).get('Connected'):
                raise FixtureError('hid-board-state-changed')
            service = uuid.uuid4()
            # BlueZ publishes the SDP record without a listener when neither
            # PSM nor Channel is specified. The HID protocol still uses both
            # assigned PSMs, opened outbound by the fixture after bonding.
            self.register('hid_service', service, ServiceRecord=service_record(service, 'hid'))
            self.register_marker()
            if str(service) not in self.call(self.adapter_properties.Get, ADAPTER, 'UUIDs'):
                raise FixtureError('hid-sdp-not-registered')
            payload_profile |= HID_DEVICE_INITIATES
        elif self.args.profile == 'hid':
            service = uuid.uuid4()
            profiles = (
                self.register('control', service, PSM=dbus.UInt16(HID_CONTROL_PSM),
                              ServiceRecord=service_record(service, 'hid')),
                self.register('interrupt', uuid.uuid4(), PSM=dbus.UInt16(HID_INTERRUPT_PSM)),
            )
            self.register_marker()
        else:
            profiles = (self.register('serial', self.fixture_uuid, Channel=dbus.UInt16(1),
                                      ServiceRecord=service_record(self.fixture_uuid, 'spp')),)
        self.require_marker()
        self.enable('Discoverable')
        payload = self.fixture_uuid.bytes[::-1] + bytes([payload_profile, 8])
        publish_input(self.args.input, payload)
        self.record['stage'] = 'exchange'
        if initiates:
            self.exchange_initiated_hid()
        else:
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
    serial_stream_group = parser.add_mutually_exclusive_group()
    serial_stream_group.add_argument('--serial-stream-bytes', type=int, default=0,
                                     help='Send this many patterned bytes after the serial trigger.')
    serial_stream_group.add_argument('--serial-tx-stream-bytes', type=int, default=0,
                                     help='Receive and verify this many patterned bytes from the board, then acknowledge.')
    parser.add_argument('--hid-device-initiates', action='store_true',
                        help='open authenticated HID channels to the verified board')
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
    if args.hid_device_initiates and (args.profile != 'hid' or not args.identify_central_input):
        parser.error('--hid-device-initiates requires --profile hid and --identify-central-input')
    if args.clear_stale_test_bond and not (args.identify_input or args.identify_central_input):
        parser.error('--clear-stale-test-bond requires an identity input')
    if args.replace_identified_fixture_bond and not args.identify_central_input:
        parser.error('--replace-identified-fixture-bond requires --identify-central-input')
    if not 0 <= args.serial_stream_bytes <= 0xffffffff or (args.serial_stream_bytes and args.profile != 'spp'):
        parser.error('--serial-stream-bytes requires SPP and a 32-bit byte count')
    if not 0 <= args.serial_tx_stream_bytes <= 0xffffffff or (args.serial_tx_stream_bytes and args.profile != 'spp'):
        parser.error('--serial-tx-stream-bytes requires SPP and a 32-bit byte count')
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
