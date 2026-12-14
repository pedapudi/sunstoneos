#!/usr/bin/env python3
"""This host's Bluetooth adapter as the peer of one bluetooth-check run (apps/bluetooth-check; stage 3 of
docs/designs/bluetooth-bringup.md and step 1 of docs/designs/bluetooth-le-api.md).

The peer draws fresh random 128-bit UUIDs for a service and three characteristics and a 16-byte seed, and writes the
run's 96-byte input to --input: the service, readable characteristic, seed, writable characteristic and notifying
characteristic (UUIDs little-endian, as ATT carries them), then the notification count, length, stream flag and held
interval in 1.25 ms units as 16-bit little-endian integers, followed by eight zero bytes. Through BlueZ's D-Bus API it registers one GATT application with that
primary service and its characteristics, and one LE advertisement: connectable undirected (BlueZ type 'peripheral')
listing only the service UUID, with no local name. The board finds the advertiser by the UUID, so no address appears in
the run's configuration.

The readable characteristic holds a 300-byte value and the board expects a 200-byte write, both derived from the seed
as apps/bluetooth-check/main.c derives them. Once the board subscribes to the notifying characteristic, the peer sends
all its notifications at once: a 16-bit sequence number, then content derived from the seed and the number. The peer
also accepts Write Commands on a separate characteristic in stream mode. It verifies 64 KiB of commands and sends
64 KiB of notifications, advertising WriteAcquired/NotifyAcquired so BlueZ uses AcquireWrite/AcquireNotify SEQPACKET
sockets (falling back to D-Bus WriteValue/PropertiesChanged if BlueZ declines) and recording write_path/notify_path. With --stream --hold-interval-ms, the board waits for the specified interval, LE 2M and
251 link-layer octets in each direction before sending. --exact-7p5 requests the minimum interval. The default burst remains 100 values of 200 bytes. The peer
serves for --seconds, or until SIGINT or SIGTERM, then unregisters both and writes a JSON record to --record: the
counts of reads, of writes and of writes that matched, of subscriptions and notifications sent, and of connections
and disconnections that BlueZ reported. The record holds no address, name or value, and the adapter's address and
name are never read.

Run it with the system Python, which has dbus-python and PyGObject; no root is needed. Start it before the run is
submitted; the board reads the input as /input/peer and the case selector as /input/case (apps/bluetooth-check/host.py):

    python3 tools/bluetooth_peer.py --input BUILD/peer-input.bin --record BUILD/peer.json --seconds 1800 &
    python3 apps/bluetooth-check/host.py case le BUILD/case.bin
    tools/board.py run IMAGE --input case=BUILD/case.bin --input peer=BUILD/peer-input.bin ...
"""
import argparse
from contextlib import contextmanager
import json
import secrets
import signal
import socket
import sys
import time
import uuid
from pathlib import Path

import dbus
import dbus.mainloop.glib
import dbus.service
import dbus.types
from gi.repository import GLib

try:
    from gi.repository import GLibUnix
    signal_add = GLibUnix.signal_add
except ImportError:  # PyGObject before GLibUnix
    signal_add = GLib.unix_signal_add

BLUEZ = 'org.bluez'
OBJECT_MANAGER = 'org.freedesktop.DBus.ObjectManager'
PROPERTIES = 'org.freedesktop.DBus.Properties'
DEVICE = 'org.bluez.Device1'
ADAPTER = 'org.bluez.Adapter1'
AGENT = 'org.bluez.Agent1'
ROOT = '/org/sunstoneos/bluetooth_peer'
AGENT_PATH = ROOT + '/agent'
# BlueZ's advertising interval bounds in milliseconds (doc/org.bluez.LEAdvertisement.rst, MinInterval and MaxInterval).
# 100 ms is the fast connectable range's lower end that the Core Specification Supplement's GAP guidance suggests for
# a peripheral waiting for a connection; BlueZ's own default is 1.28 s. A board scan of 10.24 s then sees about 100
# advertising events, enough that the passive scan's channel cycling does not miss the peer.
INTERVAL_MS = 100
# More notifications than the board's 64 event entries to exercise receive overflow during its hold.
NOTIFICATIONS = 100
NOTIFICATION_BYTES = 200
READ_BYTES = 300
# The pause between the subscription's reply and the first notification; any pause after the reply serves.
NOTIFY_DELAY_MS = 100
WRITE_BYTES = 200
STREAM_BYTES = 65536
# ATT's three-byte header follows L2CAP's four bytes in a 251-byte packet.
STREAM_CHUNK = 244
STREAM_COUNT = (STREAM_BYTES + STREAM_CHUNK - 1) // STREAM_CHUNK


def read_value(seed):
    return bytes(seed[i % 16] ^ (i * 29 & 0xff) for i in range(READ_BYTES))


def write_value(seed):
    return bytes(seed[i % 16] ^ ((i * 13 + 7) & 0xff) for i in range(WRITE_BYTES))


def notification(seed, sequence, length=NOTIFICATION_BYTES):
    return sequence.to_bytes(2, 'little') + bytes((seed[i % 16] + sequence) & 0xff for i in range(2, length))


def stream_length(sequence):
    return min(STREAM_CHUNK, max(0, STREAM_BYTES - sequence * STREAM_CHUNK))


def properties(interface, values):
    return {interface: values}


class Advertisement(dbus.service.Object):
    def __init__(self, bus, path, service):
        self.path, self.service = path, service
        super().__init__(bus, path)

    def values(self):
        return {'Type': 'peripheral', 'ServiceUUIDs': dbus.Array([self.service], signature='s'),
                'MinInterval': dbus.UInt32(INTERVAL_MS), 'MaxInterval': dbus.UInt32(INTERVAL_MS)}

    @dbus.service.method(PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.values()

    @dbus.service.method('org.bluez.LEAdvertisement1')
    def Release(self):
        pass


CHARACTERISTIC = 'org.bluez.GattCharacteristic1'
SOCKET_END = GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL


class NotSupported(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.NotSupported'


class NotPermitted(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.NotPermitted'


def _remove_source(source_id):
    if source_id is not None and GLib.MainContext.default().find_source_by_id(source_id):
        GLib.source_remove(source_id)


class Characteristic(dbus.service.Object):
    """One characteristic: readable with a fixed value, writable with an expected value, or notifying."""

    def __init__(self, bus, path, service_path, characteristic, flags, record, value=b'', expected=b'', seed=b'',
                 identity=None, stream=False):
        self.path, self.service_path, self.characteristic, self.flags = path, service_path, characteristic, flags
        self.value, self.expected, self.seed, self.record = value, expected, seed, record
        self.identity = identity
        self.stream, self.first_command_ns = stream, None
        self.write_sock = self.write_watch = None
        self.write_mtu = 0
        self.notify_sock = self.notify_watch = self.notify_timer = None
        self.notify_mtu = self.notify_seq = 0
        self.first_notify_ns = None
        super().__init__(bus, path)

    def values(self):
        props = {
            'Service': dbus.ObjectPath(self.service_path), 'UUID': self.characteristic,
            'Flags': dbus.Array(self.flags, signature='s'),
        }
        # BlueZ GattCharacteristic1: presence of WriteAcquired / NotifyAcquired
        # on a server characteristic advertises AcquireWrite / AcquireNotify.
        if self.stream and 'write-without-response' in self.flags:
            props['WriteAcquired'] = dbus.Boolean(self.write_sock is not None)
        if self.stream and 'notify' in self.flags:
            props['NotifyAcquired'] = dbus.Boolean(self.notify_sock is not None)
        return {CHARACTERISTIC: props}

    @dbus.service.method(PROPERTIES, in_signature='ss', out_signature='v')
    def Get(self, interface, prop):
        return self.values()[interface][prop]

    @dbus.service.method(PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.values()[interface]

    @dbus.service.method(CHARACTERISTIC, in_signature='a{sv}', out_signature='ay', sender_keyword='sender')
    def ReadValue(self, options, sender):
        if self.identity:
            self.identity.read(options, sender)
        self.record['reads'] += 1
        offset = int(options.get('offset', 0))
        return dbus.Array(self.value[offset:], signature='y')

    @dbus.service.method(CHARACTERISTIC, in_signature='aya{sv}', sender_keyword='sender')
    def WriteValue(self, value, options, sender):
        if self.stream:
            if self.write_sock is not None:
                raise NotPermitted()
            if self.record.get('write_path', 'none') == 'none':
                self.record['write_path'] = 'dbus'
            self.write_command(bytes(value), int(options.get('offset', 0)))
            return
        matched = int(options.get('offset', 0)) == 0 and bytes(value) == self.expected
        if self.identity:
            self.identity.write(options, sender, matched)
        self.record['writes'] += 1
        if matched:
            self.record['writes_matching'] += 1

    def write_command(self, value, offset):
        sequence = self.record['commands']
        now = time.monotonic_ns()
        if self.first_command_ns is None:
            self.first_command_ns = now
        self.record['command_span_ns'] = now - self.first_command_ns
        self.record['commands'] += 1
        self.record['command_bytes'] += len(value)
        if not offset and sequence < STREAM_COUNT and value == notification(self.seed, sequence, stream_length(sequence)):
            self.record['commands_matching'] += 1

    def _close_write(self):
        watch, self.write_watch = self.write_watch, None
        _remove_source(watch)
        sock, self.write_sock = self.write_sock, None
        if sock is not None:
            sock.close()

    def _close_notify(self):
        timer, self.notify_timer = self.notify_timer, None
        _remove_source(timer)
        watch, self.notify_watch = self.notify_watch, None
        _remove_source(watch)
        sock, self.notify_sock = self.notify_sock, None
        if sock is not None:
            sock.close()

    def close(self):
        self._close_write()
        self._close_notify()

    @dbus.service.method(CHARACTERISTIC, in_signature='a{sv}', out_signature='hq')
    def AcquireWrite(self, options):
        if not (self.stream and 'write-without-response' in self.flags):
            raise NotSupported()
        self._close_write()
        mtu = int(options.get('mtu', 0)) or (STREAM_CHUNK + 3)
        local, remote = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_NONBLOCK)
        self.write_sock = local
        self.write_mtu = mtu
        self.record['write_path'] = 'socket'
        self.record['write_mtu'] = mtu
        self.write_watch = GLib.io_add_watch(local, GLib.PRIORITY_DEFAULT, GLib.IO_IN | SOCKET_END,
                                             self._read_write_socket)
        unix_fd = dbus.types.UnixFd(remote)
        remote.close()
        return unix_fd, dbus.UInt16(mtu)

    def _read_write_socket(self, sock, condition):
        ended = False
        read_size = max(self.write_mtu, STREAM_CHUNK) + 16
        while self.write_sock is sock:
            try:
                data = sock.recv(read_size)
            except BlockingIOError:
                break
            except OSError:
                ended = True
                break
            if not data:
                ended = True
                break
            self.write_command(data, 0)
        if ended or bool(condition & SOCKET_END) or self.write_sock is not sock:
            self.write_watch = None
            self._close_write()
            return GLib.SOURCE_REMOVE
        return GLib.SOURCE_CONTINUE

    @dbus.service.method(CHARACTERISTIC, in_signature='a{sv}', out_signature='hq')
    def AcquireNotify(self, options):
        if not (self.stream and 'notify' in self.flags):
            raise NotSupported()
        self._close_notify()
        mtu = int(options.get('mtu', 0)) or (STREAM_CHUNK + 3)
        local, remote = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_NONBLOCK)
        self.notify_sock = local
        self.notify_mtu = mtu
        self.notify_seq = 0
        self.first_notify_ns = None
        self.record['subscriptions'] += 1
        self.record['notify_path'] = 'socket'
        self.record['notify_mtu'] = mtu
        self.notify_watch = GLib.io_add_watch(local, GLib.PRIORITY_DEFAULT, SOCKET_END, self._notify_hup)
        self.notify_timer = GLib.timeout_add(NOTIFY_DELAY_MS, self._start_notify_socket)
        unix_fd = dbus.types.UnixFd(remote)
        remote.close()
        return unix_fd, dbus.UInt16(mtu)

    def _start_notify_socket(self):
        self.notify_timer = None
        if self.notify_sock is None:
            return False
        watch, self.notify_watch = self.notify_watch, None
        _remove_source(watch)
        self.notify_watch = GLib.io_add_watch(self.notify_sock, GLib.PRIORITY_DEFAULT, GLib.IO_OUT | SOCKET_END,
                                              self._write_notify_socket)
        return False

    def _write_notify_socket(self, sock, condition):
        if self.notify_sock is not sock or bool(condition & SOCKET_END):
            self.notify_watch = None
            self._close_notify()
            return GLib.SOURCE_REMOVE
        while self.notify_seq < STREAM_COUNT:
            packet = notification(self.seed, self.notify_seq, stream_length(self.notify_seq))
            try:
                sent = sock.send(packet)
            except BlockingIOError:
                self.record['notify_would_block'] = self.record.get('notify_would_block', 0) + 1
                return GLib.SOURCE_CONTINUE
            except OSError:
                self.notify_watch = None
                self._close_notify()
                return GLib.SOURCE_REMOVE
            if sent != len(packet):
                self.record['errors'].append('short-notify-send')
                self.notify_watch = None
                self._close_notify()
                return GLib.SOURCE_REMOVE
            now = time.monotonic_ns()
            if self.first_notify_ns is None:
                self.first_notify_ns = now
            self.record['notify_span_ns'] = now - self.first_notify_ns
            self.record['notifications_sent'] += 1
            self.notify_seq += 1
        # Keep the socket open after queueing the final packet so bluetoothd
        # drains the socket buffer before disconnect/HUP.
        self.notify_watch = GLib.io_add_watch(sock, GLib.PRIORITY_DEFAULT, SOCKET_END, self._notify_hup)
        return GLib.SOURCE_REMOVE

    def _notify_hup(self, sock, condition):
        self.notify_watch = None
        self._close_notify()
        return GLib.SOURCE_REMOVE

    @dbus.service.method(CHARACTERISTIC)
    def StartNotify(self):
        if self.notify_sock is not None:
            raise NotPermitted()
        # The notifications go from the main loop after this call has replied, so they never depend on whether BlueZ
        # records the board's subscription before or after the reply.
        if self.stream:
            self.record['notify_path'] = 'dbus'
        self.record['subscriptions'] += 1
        self.notify_timer = GLib.timeout_add(NOTIFY_DELAY_MS, self.notify_all)

    def notify_all(self):
        self.notify_timer = None
        # Give BlueZ the entire burst so the board can measure drops while its reader is paused.
        first_ns = None
        for sequence in range(STREAM_COUNT if self.stream else NOTIFICATIONS):
            length = stream_length(sequence) if self.stream else NOTIFICATION_BYTES
            value = dbus.Array(notification(self.seed, sequence, length), signature='y')
            self.PropertiesChanged(CHARACTERISTIC, {'Value': value}, [])
            now = time.monotonic_ns()
            if first_ns is None:
                first_ns = now
            if self.stream:
                self.record['notify_span_ns'] = now - first_ns
            self.record['notifications_sent'] += 1
        return False

    @dbus.service.method(CHARACTERISTIC)
    def StopNotify(self):
        self.record['unsubscriptions'] += 1
        self._close_notify()

    @dbus.service.signal(PROPERTIES, signature='sa{sv}as')
    def PropertiesChanged(self, interface, changed, invalidated):
        pass


class Service(dbus.service.Object):
    def __init__(self, bus, path, service):
        self.path, self.service = path, service
        super().__init__(bus, path)

    def values(self):
        return {'org.bluez.GattService1': {'UUID': self.service, 'Primary': True}}

    @dbus.service.method(PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.values()[interface]


class Application(dbus.service.Object):
    def __init__(self, bus, objects):
        self.objects = objects
        super().__init__(bus, ROOT)

    @dbus.service.method(OBJECT_MANAGER, out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        return {dbus.ObjectPath(o.path): o.values() for o in self.objects}


def adapter_path(bus, require_unique=False):
    """The first adapter that offers both GATT and LE advertising managers; its address is not read."""
    managed = dbus.Interface(bus.get_object(BLUEZ, '/'), OBJECT_MANAGER).GetManagedObjects()
    if require_unique and sum(bool(x.get('org.bluez.Adapter1', {}).get('Powered')) for x in managed.values()) != 1:
        raise SystemExit('identity-adapter-selection')
    for path, interfaces in sorted(managed.items()):
        if 'org.bluez.GattManager1' in interfaces and 'org.bluez.LEAdvertisingManager1' in interfaces:
            if not interfaces.get('org.bluez.Adapter1', {}).get('Powered'):
                raise SystemExit('bluetooth_peer: the adapter is not powered')
            return path
    raise SystemExit('bluetooth_peer: no adapter offers GATT and LE advertising')


class Connections:
    def __init__(self, bus, adapter, record, identity=None):
        self.adapter, self.record = adapter, record
        self.identity = identity
        self.connected = set()
        bus.add_signal_receiver(self.added, bus_name=BLUEZ, dbus_interface=OBJECT_MANAGER,
                                signal_name='InterfacesAdded')
        bus.add_signal_receiver(self.removed, bus_name=BLUEZ, dbus_interface=OBJECT_MANAGER,
                                signal_name='InterfacesRemoved')
        bus.add_signal_receiver(self.changed, bus_name=BLUEZ, dbus_interface=PROPERTIES,
                                signal_name='PropertiesChanged', arg0=DEVICE, path_keyword='path')
        manager = dbus.Interface(bus.get_object(BLUEZ, '/'), OBJECT_MANAGER)
        devices = {path: interfaces[DEVICE] for path, interfaces in manager.GetManagedObjects().items()
                   if self.on_adapter(path) and DEVICE in interfaces}
        self.connected.update(path for path, properties in devices.items() if properties.get('Connected'))
        if identity:
            identity.preexisting = set(self.connected)
            identity.prior = {path: tuple(properties.get(key) for key in ('Paired', 'Bonded', 'Trusted'))
                              for path, properties in devices.items()}

    def on_adapter(self, path):
        return path.rpartition('/')[0] == self.adapter

    def update(self, path, connected):
        if not self.on_adapter(path) or connected == (path in self.connected):
            return
        if connected:
            self.connected.add(path)
            self.record['connections'] += 1
        else:
            self.connected.remove(path)
            self.record['disconnections'] += 1
            if self.identity:
                self.identity.disconnected(path)

    def added(self, path, interfaces):
        # BlueZ can publish a new device with Connected already true.
        if DEVICE in interfaces:
            self.update(path, bool(interfaces[DEVICE].get('Connected')))

    def removed(self, path, interfaces):
        if DEVICE in interfaces:
            self.update(path, False)

    def changed(self, interface, changed, invalidated, path):
        if 'Connected' in changed:
            self.update(path, bool(changed['Connected']))


class IdentityRejected(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.NotAuthorized'


class InboundIdentity:
    def __init__(self, bus, adapter, loop):
        self.adapter, self.loop, self.bus = adapter, loop, bus
        self.bluez = bus.get_name_owner(BLUEZ)
        self.preexisting = set()
        self.prior = {}
        self.readers = set()
        self.device = None
        self.reread = self.complete = False

    def path(self, options, sender):
        device = options.get('device', '')
        if (sender != self.bluez or options.get('link') != 'LE' or
                device.rpartition('/')[0] != self.adapter or device in self.preexisting or
                self.device not in (None, device)):
            raise IdentityRejected()
        return device

    def read(self, options, sender):
        device = self.path(options, sender)
        if not options.get('offset'):
            self.readers.add(device)
            if device == self.device:
                self.reread = True

    def write(self, options, sender, matched):
        device = self.path(options, sender)
        if device not in self.readers:
            raise IdentityRejected()
        if options.get('prepare-authorize'):
            return
        if not matched:
            raise IdentityRejected()
        self.device = device

    def disconnected(self, device):
        self.readers.discard(device)
        if device == self.device:
            self.complete = self.reread
            self.loop.quit()


class PairingRejected(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.Rejected'


class PairingAgent(dbus.service.Object):
    """Allow one new bench connection to use Just Works."""

    def __init__(self, bus, connections, existing, record):
        super().__init__(bus, AGENT_PATH)
        self.bluez = bus.get_name_owner(BLUEZ)
        self.connections = connections
        self.existing = existing
        self.record = record
        self.device = None

    @dbus.service.method(AGENT, in_signature='o', sender_keyword='sender')
    def RequestAuthorization(self, device, sender):
        if (sender != self.bluez or self.device not in (None, device) or device in self.existing
                or self.connections.connected - self.existing != {device}):
            raise PairingRejected()
        self.device = device
        self.record['pairing_authorized'] = True

    @dbus.service.method(AGENT, in_signature='ou')
    def RequestConfirmation(self, device, passkey):
        raise PairingRejected()

    @dbus.service.method(AGENT)
    def Release(self):
        pass

    @dbus.service.method(AGENT)
    def Cancel(self):
        pass


@contextmanager
def pairing_peer(bus, connections, record, enabled):
    if not enabled:
        yield
        return
    adapter = bus.get_object(BLUEZ, connections.adapter)
    api = dbus.Interface(adapter, ADAPTER)
    properties = dbus.Interface(adapter, PROPERTIES)
    manager = dbus.Interface(bus.get_object(BLUEZ, '/org/bluez'), 'org.bluez.AgentManager1')
    objects = dbus.Interface(bus.get_object(BLUEZ, '/'), OBJECT_MANAGER)
    existing = set(connections.connected)
    existing.update(path for path, interfaces in objects.GetManagedObjects().items()
                    if connections.on_adapter(path) and
                    any(interfaces.get(DEVICE, {}).get(key) for key in ('Paired', 'Bonded', 'Trusted')))
    agent = PairingAgent(bus, connections, existing, record)
    pairable = properties.Get(ADAPTER, 'Pairable', timeout=2)
    registered = changed = False

    def cleanup(label, action, *args):
        try:
            action(*args, timeout=2)
        except dbus.DBusException:
            record['errors'].append(label)

    try:
        manager.RegisterAgent(dbus.ObjectPath(AGENT_PATH), 'NoInputNoOutput', timeout=2)
        registered = True
        manager.RequestDefaultAgent(dbus.ObjectPath(AGENT_PATH), timeout=2)
        if not pairable:
            changed = True
            properties.Set(ADAPTER, 'Pairable', dbus.Boolean(True, variant_level=1), timeout=2)
        yield
    finally:
        if changed:
            cleanup('restore-pairable', properties.Set, ADAPTER, 'Pairable', dbus.Boolean(False, variant_level=1))
        if agent.device:
            cleanup('remove-fixture-bond', api.RemoveDevice, agent.device)
        if registered:
            cleanup('unregister-agent', manager.UnregisterAgent, dbus.ObjectPath(AGENT_PATH))
        agent.remove_from_connection()


def empty_record():
    return {'reads': 0, 'writes': 0, 'writes_matching': 0, 'subscriptions': 0, 'unsubscriptions': 0,
            'notifications_sent': 0, 'connections': 0, 'disconnections': 0, 'advertised': False, 'served': False,
            'errors': []}


def serve(args, record, loop, identify=False):
    service, readable, writable, notifying = (str(uuid.uuid4()) for _ in range(4))
    seed = secrets.token_bytes(16)
    stream = getattr(args, 'stream', False)
    held_interval = getattr(args, 'held_interval', 0)
    stream_mode = 2 if held_interval else int(stream)

    def little(text):
        return uuid.UUID(text).bytes[::-1]
    count, length = (STREAM_COUNT, STREAM_CHUNK) if stream else (NOTIFICATIONS, NOTIFICATION_BYTES)
    payload = (little(service) + little(readable) + seed + little(writable) + little(notifying) +
               count.to_bytes(2, 'little') + length.to_bytes(2, 'little') +
               stream_mode.to_bytes(2, 'little') + held_interval.to_bytes(2, 'little') + bytes(8))

    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus(private=identify)
    if identify:
        bus.set_exit_on_disconnect(False)
    pairing = getattr(args, 'pairing', False)
    adapter = adapter_path(bus, require_unique=identify or pairing)
    identity = InboundIdentity(bus, adapter, loop) if identify else None
    connections = Connections(bus, adapter, record, identity)
    service_object = Service(bus, ROOT + '/service0', service)
    base = ROOT + '/service0/char'
    objects = [service_object,
               Characteristic(bus, base + '0', service_object.path, readable, ['read'], record, value=read_value(seed),
                              identity=identity),
               Characteristic(bus, base + '1', service_object.path, writable, ['write'], record,
                              expected=write_value(seed), identity=identity),
               Characteristic(bus, base + '2', service_object.path, notifying, ['notify'], record, seed=seed,
                              stream=stream)]
    if stream:
        # BlueZ's server callback does not pass the ATT opcode to WriteValue.
        # Give commands their own characteristic, one low UUID bit from writable.
        command = str(uuid.UUID(int=uuid.UUID(writable).int ^ 1))
        objects.append(Characteristic(bus, base + '3', service_object.path, command, ['write-without-response'],
                                      record, seed=seed, stream=True))
    application = Application(bus, objects)
    advertisement = Advertisement(bus, ROOT + '/advertisement0', service)
    gatt = dbus.Interface(bus.get_object(BLUEZ, adapter), 'org.bluez.GattManager1')
    advertising = dbus.Interface(bus.get_object(BLUEZ, adapter), 'org.bluez.LEAdvertisingManager1')

    def failed(error):
        record['errors'].append(str(error.get_dbus_name()))
        loop.quit()

    def registered(key):
        record[key] = True
        if record['served'] and record['advertised']:
            try:
                temporary = args.input.with_name(args.input.name + '.pending')
                temporary.write_bytes(payload)
                temporary.replace(args.input)
            except OSError as error:
                record['errors'].append(type(error).__name__)
                loop.quit()

    try:
        with pairing_peer(bus, connections, record, pairing):
            gatt.RegisterApplication(dbus.ObjectPath(ROOT), {}, reply_handler=lambda: registered('served'),
                                     error_handler=failed)
            advertising.RegisterAdvertisement(dbus.ObjectPath(advertisement.path), {},
                                              reply_handler=lambda: registered('advertised'), error_handler=failed)
            loop.run()
    finally:
        for obj in objects:
            if isinstance(obj, Characteristic):
                obj.close()
        for call, path in ((advertising.UnregisterAdvertisement, advertisement.path), (gatt.UnregisterApplication, ROOT)):
            try:
                call(dbus.ObjectPath(path), timeout=2)
            except dbus.DBusException as error:
                if identify and error.get_dbus_name() != 'org.bluez.Error.DoesNotExist':
                    record['errors'].append('identity-unregister')
    return identity


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--input', type=Path, required=True, help='where to write the run\'s 96-byte input')
    parser.add_argument('--record', type=Path, required=True, help='where to write the JSON counts at the end')
    parser.add_argument('--seconds', type=int, default=1800, help='how long to serve (the run waits in the queue first)')
    parser.add_argument('--stream', action='store_true', help='exercise 64 KiB in each direction')
    parser.add_argument('--pairing', action='store_true',
                        help='allow one new LE bond on the dedicated bench adapter for this fixture')
    interval = parser.add_mutually_exclusive_group()
    interval.add_argument('--hold-interval-ms', type=float,
                          help='require this interval at LE 2M with 251 link-layer octets')
    interval.add_argument('--exact-7p5', dest='hold_interval_ms', action='store_const', const=7.5,
                          help='require the minimum 7.5 ms interval')
    args = parser.parse_args(argv)
    args.held_interval = 0
    if args.hold_interval_ms is not None:
        slots = args.hold_interval_ms / 1.25
        if not args.stream or not 6 <= slots <= 167 or not slots.is_integer():
            parser.error('the held interval requires --stream and 7.5 to 208.75 ms in 1.25 ms units')
        args.held_interval = int(slots)
    record = empty_record()
    if args.pairing:
        record['pairing_authorized'] = False
    if args.stream:
        record.update(commands=0, commands_matching=0, command_bytes=0, command_span_ns=0,
                      write_path='none', notify_path='none', write_mtu=0, notify_mtu=0,
                      notify_span_ns=0, notify_would_block=0)
    loop = GLib.MainLoop()
    try:
        for number in (signal.SIGINT, signal.SIGTERM):
            signal_add(GLib.PRIORITY_DEFAULT, number, lambda: (loop.quit(), False)[1])
        GLib.timeout_add_seconds(args.seconds, lambda: (loop.quit(), False)[1])
        serve(args, record, loop)
    except dbus.DBusException as error:
        record['errors'].append(str(error.get_dbus_name()))
    except SystemExit as error:
        record['errors'].append(str(error))
    except Exception as error:
        record['errors'].append(type(error).__name__)
        raise
    finally:
        args.record.write_text(json.dumps(record, indent=1, sort_keys=True) + '\n')
    return 1 if record['errors'] or not (record['served'] and record['advertised']) else 0


if __name__ == '__main__':
    sys.exit(main())
