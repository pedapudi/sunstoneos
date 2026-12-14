#!/usr/bin/env python3
"""Exercise the Bluetooth peripheral fixture through this host's BlueZ central.

Start with system Python before submitting the run. The tool publishes its
28-byte input, which the board reads as /input/peer, once LE discovery is active. It connects only to the advertiser
carrying the input's random nonce in its Service Data. Its JSON record holds operation
results and timings without device identifiers or attribute values.
"""
import argparse
from contextlib import ExitStack
import json
import math
import secrets
import signal
import socket
import struct
import time
from pathlib import Path

import dbus
import dbus.mainloop.glib
from gi.repository import GLib

try:
    from gi.repository import GLibUnix
    signal_add = GLibUnix.signal_add
except ImportError:
    signal_add = GLib.unix_signal_add

BLUEZ = 'org.bluez'
MANAGER = 'org.freedesktop.DBus.ObjectManager'
PROPERTIES = 'org.freedesktop.DBus.Properties'
ADAPTER = 'org.bluez.Adapter1'
DEVICE = 'org.bluez.Device1'
CLASSIC_BEARER = 'org.bluez.Bearer.BREDR1'
LE_BEARER = 'org.bluez.Bearer.LE1'
SERVICE = 'org.bluez.GattService1'
CHARACTERISTIC = 'org.bluez.GattCharacteristic1'
METHOD_SECONDS = 5
CONNECT_SECONDS = 8
EXCHANGE_SECONDS = 24
STREAM_BYTES = 65536
STREAM_VALUE_BYTES = 244  # 251 link-layer octets minus four L2CAP and three ATT octets.
STREAM_COUNT = (STREAM_BYTES + STREAM_VALUE_BYTES - 1) // STREAM_VALUE_BYTES


class FixtureError(Exception):
    pass


def fixture_uuid(number):
    """The fixed service and characteristic UUID family in bluetooth-check/peripheral.c."""
    return f'a7b8f017-9229-4da4-a703-469d2617f0{number:02x}'


def payload(seed, tag, length=16):
    return bytes(seed[i % len(seed)] ^ ((29 * i + tag) & 0xff) for i in range(length))


def publish_input(path, data):
    temporary = path.with_name(path.name + '.pending')
    temporary.write_bytes(data)
    temporary.replace(path)


class Central:
    def __init__(self):
        self.loop = GLib.MainLoop()
        self.stopped = False
        self.devices = {}
        self.watch = set()
        self.received = {}
        self.adapter = None
        self.device = None
        self.discovering = False
        self.filtered = False
        self.service = fixture_uuid(1)

    def interface(self, path, interface):
        return dbus.Interface(self.bus.get_object(BLUEZ, path, introspect=False), interface)

    def open(self, require_single_adapter=False):
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.bus = dbus.SystemBus()
        self.manager = self.interface('/', MANAGER)
        self.bus.add_signal_receiver(self.added, bus_name=BLUEZ, dbus_interface=MANAGER,
                                     signal_name='InterfacesAdded')
        self.bus.add_signal_receiver(self.changed, bus_name=BLUEZ, dbus_interface=PROPERTIES,
                                     signal_name='PropertiesChanged', path_keyword='path')
        self.bus.add_signal_receiver(self.removed, bus_name=BLUEZ, dbus_interface=MANAGER,
                                     signal_name='InterfacesRemoved')
        managed = self.manager.GetManagedObjects(timeout=METHOD_SECONDS)
        powered = [path for path, interfaces in managed.items()
                   if interfaces.get(ADAPTER, {}).get('Powered')]
        if not powered:
            raise FixtureError('no-powered-adapter')
        if require_single_adapter and len(powered) != 1:
            raise FixtureError('identity-adapter-selection')
        self.adapter = powered[0]
        for path, interfaces in managed.items():
            if DEVICE in interfaces:
                self.update_device(path, interfaces[DEVICE])

    def update_device(self, path, properties):
        if path.rpartition('/')[0] != self.adapter:
            return
        saved = self.devices.setdefault(path, {})
        for key in ('ServiceData', 'ServicesResolved'):
            if key in properties:
                saved[key] = properties[key]
        self.loop.quit()

    def added(self, path, interfaces):
        if DEVICE in interfaces:
            self.update_device(path, interfaces[DEVICE])

    def removed(self, path, interfaces):
        if DEVICE in interfaces:
            self.devices.pop(path, None)
            self.loop.quit()

    def changed(self, interface, changed, invalidated, path):
        if interface == DEVICE:
            saved = self.devices.get(path, {})
            for key in invalidated:
                saved.pop(key, None)
            self.update_device(path, changed)
        elif interface == CHARACTERISTIC and path in self.watch and 'Value' in changed:
            self.received[path] = bytes(changed['Value'])
            self.loop.quit()

    def stop(self):
        self.stopped = True
        self.loop.quit()
        return GLib.SOURCE_REMOVE

    def wait(self, condition, deadline, failure):
        while not self.stopped:
            result = condition()
            if result:
                return result
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise FixtureError(failure)

            def expired():
                self.loop.quit()
                return GLib.SOURCE_CONTINUE  # The caller removes the source after each wake.

            source = GLib.timeout_add(math.ceil(remaining * 1000), expired)
            try:
                self.loop.run()
            finally:
                GLib.source_remove(source)
        raise FixtureError('stopped')

    def discover(self):
        adapter = self.interface(self.adapter, ADAPTER)
        discovery = dbus.Dictionary({'UUIDs': dbus.Array([self.service], signature='s'), 'Transport': 'le'},
                                    signature='sv')
        adapter.SetDiscoveryFilter(discovery, timeout=METHOD_SECONDS)
        self.filtered = True
        adapter.StartDiscovery(timeout=METHOD_SECONDS)
        self.discovering = True

    def stop_discovery(self):
        if self.discovering:
            self.discovering = False
            self.interface(self.adapter, ADAPTER).StopDiscovery(timeout=METHOD_SECONDS)

    def find(self, nonce, deadline):
        def candidate():
            return next((path for path, properties in self.devices.items()
                         if bytes(properties.get('ServiceData', {}).get(self.service, ())) == nonce), None)
        return self.wait(candidate, deadline, 'advertisement-timeout')

    def characteristics(self, deadline, ids=range(2, 7)):
        self.wait(lambda: self.devices.get(self.device, {}).get('ServicesResolved'),
                  deadline, 'service-resolution-timeout')
        managed = self.manager.GetManagedObjects(timeout=method_timeout(deadline))
        paths = {
            path for path, interfaces in managed.items()
            if interfaces.get(SERVICE, {}).get('Device') == self.device
            and interfaces[SERVICE].get('Primary') and interfaces[SERVICE].get('UUID') == self.service
        }
        characteristics = {
            interfaces[CHARACTERISTIC]['UUID']: path for path, interfaces in managed.items()
            if interfaces.get(CHARACTERISTIC, {}).get('Service') in paths
        }
        if any(fixture_uuid(i) not in characteristics for i in ids):
            raise FixtureError('fixture-table-missing')
        return [characteristics[fixture_uuid(i)] for i in ids]

    def close(self, record):
        if self.device is not None:
            try:
                self.interface(self.device, DEVICE).Disconnect(timeout=METHOD_SECONDS)
                record['disconnected'] = True
            except dbus.DBusException as error:
                if error.get_dbus_name() == 'org.bluez.Error.NotConnected':
                    record['disconnected'] = True
                else:
                    record['cleanup_errors'].append('disconnect')
        try:
            self.stop_discovery()
        except dbus.DBusException:
            record['cleanup_errors'].append('stop-discovery')
        if self.filtered:
            try:
                self.interface(self.adapter, ADAPTER).SetDiscoveryFilter(dbus.Dictionary({}, signature='sv'),
                                                                        timeout=METHOD_SECONDS)
            except dbus.DBusException:
                record['cleanup_errors'].append('clear-filter')


def method_timeout(deadline, limit=METHOD_SECONDS):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise FixtureError('exchange-timeout')
    return min(remaining, limit)


def check(record, operation, condition):
    record['checks'][operation] = bool(condition)
    if not condition:
        raise FixtureError(operation)


def prior_bond(interfaces):
    device = interfaces.get(DEVICE, {})
    classic = interfaces.get(CLASSIC_BEARER, {})
    le = interfaces.get(LE_BEARER, {})
    # Device1 covers either bearer. The experimental Classic interface can
    # distinguish a BR/EDR bond when BlueZ exposes it.
    def observed(properties, name):
        return bool(properties[name]) if name in properties else None

    return {'public_identity': device.get('AddressType') == 'public',
            'device_paired': observed(device, 'Paired'),
            'device_bonded': observed(device, 'Bonded'),
            'device_trusted': observed(device, 'Trusted'),
            'device_connected': observed(device, 'Connected'),
            'classic_paired': observed(classic, 'Paired'),
            'classic_bonded': observed(classic, 'Bonded'),
            'le_paired': observed(le, 'Paired'),
            'le_bonded': observed(le, 'Bonded')}


def selected_bond(central, target, interfaces):
    snapshot = dict(interfaces)
    for bearer in (CLASSIC_BEARER, LE_BEARER):
        if {'Paired', 'Bonded'} <= snapshot.get(bearer, {}).keys():
            continue
        try:
            snapshot[bearer] = central.interface(target, PROPERTIES).GetAll(bearer, timeout=METHOD_SECONDS)
        except dbus.DBusException as error:
            if error.get_dbus_name() not in ('org.freedesktop.DBus.Error.InvalidArgs',
                                             'org.freedesktop.DBus.Error.UnknownInterface'):
                raise
    return prior_bond(snapshot)


def connect(central, scoped, device_properties, record, deadline):
    if scoped and any(record['prior_bond'][state] for state in ('device_paired', 'device_bonded')):
        # A lone BR/EDR bond makes Device1.Connect prefer that bearer.
        # Request the verified public LE bearer when BlueZ exposes the method.
        options = dbus.Dictionary({'Address': device_properties['Address'],
                                   'AddressType': 'public'}, signature='sv')
        try:
            connected = central.interface(central.adapter, ADAPTER).ConnectDevice(
                options, timeout=method_timeout(deadline, CONNECT_SECONDS))
        except dbus.DBusException as error:
            if error.get_dbus_name() != 'org.freedesktop.DBus.Error.UnknownMethod':
                raise
            record['explicit_le_available'] = False
        else:
            record['explicit_le_available'] = True
            if connected != central.device:
                raise FixtureError('identity-transport-mismatch')
            return
    central.interface(central.device, DEVICE).Connect(timeout=method_timeout(deadline, CONNECT_SECONDS))


def exchange(central, seed, record, deadline):
    record['stage'] = 'discover-services'
    long_path, stored_path, deferred_path, notify_path, indicate_path = central.characteristics(deadline)
    record['characteristics'] = 5
    long_value = central.interface(long_path, CHARACTERISTIC)
    stored = central.interface(stored_path, CHARACTERISTIC)
    deferred = central.interface(deferred_path, CHARACTERISTIC)
    empty = dbus.Dictionary({}, signature='sv')
    request = dbus.Dictionary({'type': 'request'}, signature='sv')

    record['stage'] = 'long-read'
    raw = bytes(long_value.ReadValue(empty, timeout=method_timeout(deadline)))
    record['read_bytes'] = len(raw)
    check(record, 'long-read', raw == payload(seed, 0, 300))

    record['stage'] = 'stored-write'
    expected = payload(seed, 1)
    stored.WriteValue(dbus.ByteArray(expected), request, timeout=method_timeout(deadline))
    recorded = bytes(stored.ReadValue(empty, timeout=method_timeout(deadline)))
    check(record, 'stored-write', recorded == expected)

    record['stage'] = 'deferred-write'
    deferred.WriteValue(dbus.ByteArray(payload(seed, 2)), request, timeout=method_timeout(deadline))
    record['checks']['deferred-write'] = True
    record['stage'] = 'deferred-read'
    raw = bytes(deferred.ReadValue(empty, timeout=method_timeout(deadline)))
    check(record, 'deferred-read', raw == payload(seed, 3))

    for path, operation, tag in ((notify_path, 'notification', 4), (indicate_path, 'indication', 5)):
        record['stage'] = operation
        central.watch.add(path)
        central.interface(path, CHARACTERISTIC).StartNotify(timeout=method_timeout(deadline))
        central.wait(lambda: path in central.received, deadline, operation + '-timeout')
        check(record, operation, central.received.pop(path) == payload(seed, tag))
        central.watch.remove(path)

    # BlueZ queues the ATT confirmation after publishing the indication's D-Bus value.
    # Wait for another response on the fixed bearer before asking BlueZ to disconnect.
    record['stage'] = 'post-indication-read'
    recorded = bytes(stored.ReadValue(empty, timeout=method_timeout(deadline)))
    check(record, 'post-indication-read', recorded == expected)


def stream_value(seed, sequence, tag):
    length = min(STREAM_VALUE_BYTES, STREAM_BYTES - sequence * STREAM_VALUE_BYTES)
    return struct.pack('<H', sequence) + payload(seed, sequence + tag, length)[2:]


def exact_exchange(central, seed, record, deadline):
    record['stage'] = 'discover-exact-service'
    write_path, notify_path, ready_path = central.characteristics(deadline, range(9, 12))
    empty = dbus.Dictionary({}, signature='sv')
    with ExitStack() as sockets:
        record['stage'] = 'acquire-write'
        fd, write_mtu = central.interface(write_path, CHARACTERISTIC).AcquireWrite(empty, timeout=method_timeout(deadline))
        writer = sockets.enter_context(socket.socket(fileno=fd.take()))
        record['stage'] = 'acquire-notify'
        fd, notify_mtu = central.interface(notify_path, CHARACTERISTIC).AcquireNotify(empty, timeout=method_timeout(deadline))
        reader = sockets.enter_context(socket.socket(fileno=fd.take()))
        record['socket_mtus'] = [int(write_mtu), int(notify_mtu)]
        check(record, 'stream-mtu', min(write_mtu, notify_mtu) >= STREAM_VALUE_BYTES + 3)

        record['stage'] = 'exact-ready'
        central.watch.add(ready_path)
        central.interface(ready_path, CHARACTERISTIC).StartNotify(timeout=method_timeout(deadline))
        central.wait(lambda: ready_path in central.received, deadline, 'exact-ready-timeout')
        check(record, 'exact-ready', central.received.pop(ready_path) == payload(seed, 6))
        central.watch.remove(ready_path)

        record['stage'] = 'write-stream'
        first = time.monotonic_ns()
        for sequence in range(STREAM_COUNT):
            data = stream_value(seed, sequence, 7)
            writer.settimeout(method_timeout(deadline))
            if writer.send(data) != len(data):
                raise FixtureError('short-write')
            record['write_values'] += 1
            record['write_bytes'] += len(data)
        record['write_span_ns'] = time.monotonic_ns() - first

        record['stage'] = 'notification-stream'
        first = None
        for sequence in range(STREAM_COUNT):
            reader.settimeout(method_timeout(deadline))
            data = reader.recv(STREAM_VALUE_BYTES + 1)
            received = time.monotonic_ns()
            if first is None:
                first = received
            if data != stream_value(seed, sequence, 8):
                raise FixtureError('notification-mismatch')
            record['notification_values'] += 1
            record['notification_bytes'] += len(data)
        record['notification_span_ns'] = received - first
        check(record, 'both-streams', record['notification_bytes'] == record['write_bytes'] == STREAM_BYTES)


def run(args, central, record):
    nonce, seed = secrets.token_bytes(12), secrets.token_bytes(16)
    record['stage'] = 'prepare'
    scoped = getattr(args, 'require_new_connection', False)
    exact = getattr(args, 'exact_7p5', False)
    if exact:
        central.service = fixture_uuid(8)
        record.update(write_values=0, write_bytes=0, notification_values=0, notification_bytes=0)
    central.open(require_single_adapter=scoped)
    central.discover()
    started = time.monotonic()
    publish_input(args.input, nonce + seed + (struct.pack('<I', 1) if exact else b''))
    record['stage'] = 'scan'
    target = central.find(nonce, started + args.seconds)
    record['advertisement_seen'] = True
    device_properties = {}
    if args.observe_prior_bond:
        before = central.manager.GetManagedObjects(timeout=METHOD_SECONDS)
        selected = before.get(target, {})
        device_properties = selected.get(DEVICE, {})
        record['prior_bond'] = selected_bond(central, target, selected)
        if scoped and (
                not record['prior_bond']['public_identity'] or
                record['prior_bond']['device_connected'] is not False):
            raise FixtureError('identity-peer-unavailable')
    central.device = target
    found = time.monotonic()
    deadline = found + EXCHANGE_SECONDS
    central.stop_discovery()
    record['stage'] = 'connect'
    connect(central, scoped, device_properties, record, deadline)
    record['connected'] = True
    record['connect_ms'] = round((time.monotonic() - found) * 1000, 3)
    if exact:
        exact_exchange(central, seed, record, deadline)
    else:
        exchange(central, seed, record, deadline)
    record['exchange_ms'] = round((time.monotonic() - found) * 1000, 3)
    record['stage'] = 'complete'


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--input', type=Path, required=True, help='where to publish the run input')
    parser.add_argument('--record', type=Path, required=True, help='where to write operation results')
    parser.add_argument('--seconds', type=int, default=1800, help='maximum scan duration including the board queue wait')
    parser.add_argument('--observe-prior-bond', action='store_true',
                        help='record the nonce-selected board’s bond state before connecting')
    parser.add_argument('--exact-7p5', action='store_true',
                        help='verify a 64 KiB stream each way after the peripheral reports exact timing readiness')
    args = parser.parse_args(argv)
    if args.seconds < 1:
        parser.error('--seconds must be positive')
    record = {'stage': 'prepare', 'advertisement_seen': False, 'connected': False, 'disconnected': False,
              'checks': {}, 'errors': [], 'cleanup_errors': []}
    central = Central()
    signal_sources = []
    try:
        for number in (signal.SIGINT, signal.SIGTERM):
            signal_sources.append(signal_add(GLib.PRIORITY_DEFAULT, number, central.stop))
        run(args, central, record)
    except FixtureError as error:
        record['errors'].append(str(error))
    except dbus.DBusException as error:
        record['errors'].append(error.get_dbus_name() or type(error).__name__)
    except Exception as error:
        record['errors'].append(type(error).__name__)
    finally:
        try:
            central.close(record)
        finally:
            for source in signal_sources:
                if GLib.MainContext.default().find_source_by_id(source):
                    GLib.source_remove(source)
            args.record.write_text(json.dumps(record, indent=1, sort_keys=True) + '\n')
    return int(bool(record['errors'] or record['cleanup_errors']))


if __name__ == '__main__':
    raise SystemExit(main())
