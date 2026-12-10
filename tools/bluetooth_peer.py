#!/usr/bin/env python3
"""This host's Bluetooth adapter as the peer of one bluetooth-check run (apps/bluetooth-check, stage 3 of
docs/designs/bluetooth-bringup.md).

The peer draws a fresh random 128-bit service UUID, a characteristic UUID and a 16-byte value, and writes them as the
run's 48-byte input (UUIDs little-endian, as ATT carries them, then the value) to --input. Through BlueZ's D-Bus API it
then registers one GATT application with that primary service and one readable characteristic holding the value, and
one LE advertisement: connectable undirected (BlueZ type 'peripheral') listing only the service UUID, with no local
name. The board finds the advertiser by the UUID, so no address appears in the run's configuration. The peer serves
for --seconds, or until SIGINT or SIGTERM, then unregisters both and writes a JSON record to --record: the counts of
characteristic reads and of connections and disconnections that BlueZ reported. The record holds no address or name,
and the adapter's address and name are never read.

Run it with the system Python, which has dbus-python and PyGObject; no root is needed. Start it before the session is
built, since the session carries the input's SHA-256:

    python3 tools/bluetooth_peer.py --input BUILD/peer-input.bin --record BUILD/peer.json --seconds 1800 &
    tools/session.py build IMAGE --input BUILD/peer-input.bin --device radio --device bluetooth ...
"""
import argparse
import json
import secrets
import signal
import sys
import uuid
from pathlib import Path

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

try:
    from gi.repository import GLibUnix
    signal_add = GLibUnix.signal_add
except ImportError:  # PyGObject before GLibUnix
    signal_add = GLib.unix_signal_add

BLUEZ = 'org.bluez'
OBJECT_MANAGER = 'org.freedesktop.DBus.ObjectManager'
PROPERTIES = 'org.freedesktop.DBus.Properties'
ROOT = '/org/sunstoneos/bluetooth_peer'
# BlueZ's advertising interval bounds in milliseconds (doc/org.bluez.LEAdvertisement.rst, MinInterval and MaxInterval).
# 100 ms is the fast connectable range's lower end that the Core Specification Supplement's GAP guidance suggests for
# a peripheral waiting for a connection; BlueZ's own default is 1.28 s. A board scan of 10.24 s then sees about 100
# advertising events, enough that the passive scan's channel cycling does not miss the peer.
INTERVAL_MS = 100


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


class Characteristic(dbus.service.Object):
    def __init__(self, bus, path, service_path, characteristic, value, record):
        self.path, self.service_path, self.characteristic = path, service_path, characteristic
        self.value, self.record = value, record
        super().__init__(bus, path)

    def values(self):
        return {'org.bluez.GattCharacteristic1': {
            'Service': dbus.ObjectPath(self.service_path), 'UUID': self.characteristic,
            'Flags': dbus.Array(['read'], signature='s')}}

    @dbus.service.method(PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.values()[interface]

    @dbus.service.method('org.bluez.GattCharacteristic1', in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        self.record['reads'] += 1
        offset = int(options.get('offset', 0))
        return dbus.Array(self.value[offset:], signature='y')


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


def adapter_path(bus):
    """The first adapter that offers both GATT and LE advertising managers; its address is not read."""
    managed = dbus.Interface(bus.get_object(BLUEZ, '/'), OBJECT_MANAGER).GetManagedObjects()
    for path, interfaces in sorted(managed.items()):
        if 'org.bluez.GattManager1' in interfaces and 'org.bluez.LEAdvertisingManager1' in interfaces:
            if not interfaces.get('org.bluez.Adapter1', {}).get('Powered'):
                raise SystemExit('bluetooth_peer: the adapter is not powered')
            return path
    raise SystemExit('bluetooth_peer: no adapter offers GATT and LE advertising')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--input', type=Path, required=True, help='where to write the run\'s 48-byte input')
    parser.add_argument('--record', type=Path, required=True, help='where to write the JSON counts at the end')
    parser.add_argument('--seconds', type=int, default=1800, help='how long to serve (the run waits in the queue first)')
    args = parser.parse_args(argv)

    service, characteristic = str(uuid.uuid4()), str(uuid.uuid4())
    value = secrets.token_bytes(16)
    args.input.write_bytes(uuid.UUID(service).bytes[::-1] + uuid.UUID(characteristic).bytes[::-1] + value)
    record = {'reads': 0, 'connections': 0, 'disconnections': 0, 'advertised': False, 'served': False}

    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    adapter = adapter_path(bus)
    loop = GLib.MainLoop()
    service_object = Service(bus, ROOT + '/service0', service)
    objects = [service_object,
               Characteristic(bus, ROOT + '/service0/char0', service_object.path, characteristic, value, record)]
    application = Application(bus, objects)
    advertisement = Advertisement(bus, ROOT + '/advertisement0', service)
    gatt = dbus.Interface(bus.get_object(BLUEZ, adapter), 'org.bluez.GattManager1')
    advertising = dbus.Interface(bus.get_object(BLUEZ, adapter), 'org.bluez.LEAdvertisingManager1')

    def connected(interface, changed, invalidated, path=None):
        # Device paths carry the peer's address; only the count is kept.
        if interface == 'org.bluez.Device1' and 'Connected' in changed:
            record['connections' if changed['Connected'] else 'disconnections'] += 1
    bus.add_signal_receiver(connected, dbus_interface=PROPERTIES, signal_name='PropertiesChanged',
                            bus_name=BLUEZ, path_keyword='path')

    failures = []

    def failed(error):
        failures.append(str(error.get_dbus_name()))
        loop.quit()
    gatt.RegisterApplication(dbus.ObjectPath(ROOT), {}, reply_handler=lambda: record.update(served=True),
                             error_handler=failed)
    advertising.RegisterAdvertisement(dbus.ObjectPath(advertisement.path), {},
                                      reply_handler=lambda: record.update(advertised=True), error_handler=failed)
    for number in (signal.SIGINT, signal.SIGTERM):
        signal_add(GLib.PRIORITY_DEFAULT, number, lambda: (loop.quit(), False)[1])
    GLib.timeout_add_seconds(args.seconds, lambda: (loop.quit(), False)[1])
    loop.run()
    for call, path in ((advertising.UnregisterAdvertisement, advertisement.path), (gatt.UnregisterApplication, ROOT)):
        try:
            call(dbus.ObjectPath(path))
        except dbus.DBusException:
            pass
    record['errors'] = failures
    args.record.write_text(json.dumps(record, indent=1, sort_keys=True) + '\n')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
