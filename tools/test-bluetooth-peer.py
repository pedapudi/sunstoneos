#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise LE GATT server AcquireWrite/AcquireNotify sockets and D-Bus fallback."""

import secrets
import socket
import uuid

import dbus
import dbus.mainloop.glib
from gi.repository import GLib

from bluetooth_peer import (
    Application, CHARACTERISTIC, Characteristic, NotPermitted, NotSupported,
    OBJECT_MANAGER, PROPERTIES, ROOT, STREAM_BYTES, STREAM_CHUNK, STREAM_COUNT,
    Service, empty_record, notification, stream_length,
)


def make_stream_record():
    record = empty_record()
    record.update(commands=0, commands_matching=0, command_bytes=0, command_span_ns=0,
                  write_path='none', notify_path='none', write_mtu=0, notify_mtu=0,
                  notify_span_ns=0, notify_would_block=0)
    return record


def call_async(loop, fn, *args):
    box = {}

    def on_reply(*values):
        box['reply'] = values
        loop.quit()

    def on_error(error):
        box['error'] = error
        loop.quit()

    fn(*args, reply_handler=on_reply, error_handler=on_error)
    loop.run()
    if 'error' in box:
        raise box['error']
    return box['reply']


def expect_dbus_error(loop, error_name, fn, *args):
    try:
        call_async(loop, fn, *args)
    except dbus.DBusException as error:
        assert error.get_dbus_name() == error_name, f'got {error.get_dbus_name()}, expected {error_name}'
    else:
        raise AssertionError(f'expected {error_name}')


def exercise_non_stream():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    server_bus, client_bus = (dbus.SessionBus(private=True) for _ in range(2))
    for bus in (server_bus, client_bus):
        bus.set_exit_on_disconnect(False)
    loop = GLib.MainLoop()
    try:
        record = empty_record()
        svc_uuid, ch_uuid = str(uuid.uuid4()), str(uuid.uuid4())
        svc = Service(server_bus, ROOT + '/service0', svc_uuid)
        ch = Characteristic(server_bus, ROOT + '/service0/char0', svc.path, ch_uuid,
                            ['notify'], record, seed=b'\x11' * 16, stream=False)
        app = Application(server_bus, [svc, ch])
        mgr = dbus.Interface(client_bus.get_object(server_bus.get_unique_name(), ROOT, introspect=False),
                             OBJECT_MANAGER)
        (managed,) = call_async(loop, mgr.GetManagedObjects)
        props = managed[ch.path][CHARACTERISTIC]
        assert 'NotifyAcquired' not in props and 'WriteAcquired' not in props
        proxy = dbus.Interface(client_bus.get_object(server_bus.get_unique_name(), ch.path, introspect=False),
                               CHARACTERISTIC)
        empty = dbus.Dictionary({}, signature='sv')
        expect_dbus_error(loop, NotSupported._dbus_error_name, proxy.AcquireNotify, empty)
        expect_dbus_error(loop, NotSupported._dbus_error_name, proxy.AcquireWrite, empty)
        ch.close()
        app.remove_from_connection()
        ch.remove_from_connection()
        svc.remove_from_connection()
    finally:
        server_bus.close()
        client_bus.close()


def exercise_stream_sockets():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    server_bus, client_bus = (dbus.SessionBus(private=True) for _ in range(2))
    for bus in (server_bus, client_bus):
        bus.set_exit_on_disconnect(False)
    loop = GLib.MainLoop()
    try:
        record = make_stream_record()
        seed = secrets.token_bytes(16)
        svc = Service(server_bus, ROOT + '/service0', str(uuid.uuid4()))
        notify_ch = Characteristic(server_bus, ROOT + '/service0/char2', svc.path, str(uuid.uuid4()),
                                   ['notify'], record, seed=seed, stream=True)
        cmd_ch = Characteristic(server_bus, ROOT + '/service0/char3', svc.path, str(uuid.uuid4()),
                                ['write-without-response'], record, seed=seed, stream=True)
        app = Application(server_bus, [svc, notify_ch, cmd_ch])

        mgr = dbus.Interface(client_bus.get_object(server_bus.get_unique_name(), ROOT, introspect=False),
                             OBJECT_MANAGER)
        (managed,) = call_async(loop, mgr.GetManagedObjects)
        assert bool(managed[notify_ch.path][CHARACTERISTIC]['NotifyAcquired']) is False
        assert 'WriteAcquired' not in managed[notify_ch.path][CHARACTERISTIC]
        assert bool(managed[cmd_ch.path][CHARACTERISTIC]['WriteAcquired']) is False
        assert 'NotifyAcquired' not in managed[cmd_ch.path][CHARACTERISTIC]

        # 1. AcquireWrite: transfer all 269 Write Command packets over SEQPACKET socket
        cmd_proxy = dbus.Interface(
            client_bus.get_object(server_bus.get_unique_name(), cmd_ch.path, introspect=False), CHARACTERISTIC)
        cmd_props = dbus.Interface(
            client_bus.get_object(server_bus.get_unique_name(), cmd_ch.path, introspect=False), PROPERTIES)
        opts = dbus.Dictionary({'mtu': dbus.UInt16(247), 'link': 'LE'}, signature='sv')
        ufd, mtu = call_async(loop, cmd_proxy.AcquireWrite, opts)
        assert int(mtu) == 247
        assert record['write_path'] == 'socket' and record['write_mtu'] == 247
        (acquired,) = call_async(loop, cmd_props.Get, CHARACTERISTIC, 'WriteAcquired')
        assert bool(acquired) is True
        expect_dbus_error(loop, NotPermitted._dbus_error_name, cmd_proxy.WriteValue,
                          dbus.Array(b'x', signature='y'), dbus.Dictionary({}, signature='sv'))

        peer_write = socket.socket(fileno=ufd.take())
        peer_write.setblocking(False)
        sent_seq = 0

        def pump_writes(sock, condition):
            nonlocal sent_seq
            while sent_seq < STREAM_COUNT:
                pkt = notification(seed, sent_seq, stream_length(sent_seq))
                try:
                    n = sock.send(pkt)
                except BlockingIOError:
                    return GLib.SOURCE_CONTINUE
                assert n == len(pkt)
                sent_seq += 1
            sock.close()
            return GLib.SOURCE_REMOVE

        GLib.io_add_watch(peer_write, GLib.PRIORITY_DEFAULT, GLib.IO_OUT, pump_writes)

        def check_writes_done():
            if cmd_ch.write_sock is None and record['commands'] == STREAM_COUNT:
                loop.quit()
                return False
            return True

        wcheck = GLib.timeout_add(10, check_writes_done)
        wlimit = GLib.timeout_add(5000, lambda: (loop.quit(), False)[1])
        loop.run()
        for sid in (wcheck, wlimit):
            if GLib.MainContext.default().find_source_by_id(sid):
                GLib.source_remove(sid)
        assert record['commands'] == STREAM_COUNT
        assert record['commands_matching'] == STREAM_COUNT
        assert record['command_bytes'] == STREAM_BYTES
        assert record['command_span_ns'] >= 0
        assert cmd_ch.write_sock is None
        (acquired,) = call_async(loop, cmd_props.Get, CHARACTERISTIC, 'WriteAcquired')
        assert bool(acquired) is False

        # 2. AcquireNotify: receive all 269 notifications over SEQPACKET socket,
        # forcing backpressure with a small SO_RCVBUF so BlockingIOError / IO_OUT is exercised.
        ntf_proxy = dbus.Interface(
            client_bus.get_object(server_bus.get_unique_name(), notify_ch.path, introspect=False), CHARACTERISTIC)
        ntf_props = dbus.Interface(
            client_bus.get_object(server_bus.get_unique_name(), notify_ch.path, introspect=False), PROPERTIES)
        ufd, mtu = call_async(loop, ntf_proxy.AcquireNotify, opts)
        assert int(mtu) == 247
        assert record['notify_path'] == 'socket' and record['notify_mtu'] == 247
        assert record['subscriptions'] == 1
        (acquired,) = call_async(loop, ntf_props.Get, CHARACTERISTIC, 'NotifyAcquired')
        assert bool(acquired) is True
        expect_dbus_error(loop, NotPermitted._dbus_error_name, ntf_proxy.StartNotify)

        peer_read = socket.socket(fileno=ufd.take())
        peer_read.setblocking(False)
        notify_ch.notify_sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
        peer_read.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        received = []

        def drain_notify(sock, condition):
            while True:
                try:
                    data = sock.recv(STREAM_CHUNK + 16)
                except BlockingIOError:
                    break
                if not data:
                    loop.quit()
                    return GLib.SOURCE_REMOVE
                received.append(data)
            if len(received) == STREAM_COUNT:
                loop.quit()
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        # Delay starting reads briefly so the sender hits SO_SNDBUF backpressure if small.
        def start_reader():
            GLib.io_add_watch(peer_read, GLib.PRIORITY_DEFAULT, GLib.IO_IN | GLib.IO_HUP, drain_notify)
            return False

        GLib.timeout_add(150, start_reader)
        nlimit = GLib.timeout_add(5000, lambda: (loop.quit(), False)[1])
        loop.run()
        if GLib.MainContext.default().find_source_by_id(nlimit):
            GLib.source_remove(nlimit)
        assert len(received) == STREAM_COUNT
        assert record['notifications_sent'] == STREAM_COUNT
        assert record['notify_would_block'] > 0
        for seq, pkt in enumerate(received):
            assert pkt == notification(seed, seq, stream_length(seq))
        assert notify_ch.notify_sock is not None  # stays open until remote closes
        peer_read.close()

        def check_notify_closed():
            if notify_ch.notify_sock is None:
                loop.quit()
                return False
            return True

        cwatch = GLib.timeout_add(10, check_notify_closed)
        climit = GLib.timeout_add(2000, lambda: (loop.quit(), False)[1])
        loop.run()
        for sid in (cwatch, climit):
            if GLib.MainContext.default().find_source_by_id(sid):
                GLib.source_remove(sid)
        assert notify_ch.notify_sock is None
        assert not record['errors']
        (acquired,) = call_async(loop, ntf_props.Get, CHARACTERISTIC, 'NotifyAcquired')
        assert bool(acquired) is False

        notify_ch.close()
        cmd_ch.close()
        app.remove_from_connection()
        notify_ch.remove_from_connection()
        cmd_ch.remove_from_connection()
        svc.remove_from_connection()
    finally:
        server_bus.close()
        client_bus.close()


def exercise_stream_dbus_fallback():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    server_bus, client_bus = (dbus.SessionBus(private=True) for _ in range(2))
    for bus in (server_bus, client_bus):
        bus.set_exit_on_disconnect(False)
    loop = GLib.MainLoop()
    try:
        record = make_stream_record()
        seed = secrets.token_bytes(16)
        svc = Service(server_bus, ROOT + '/service0', str(uuid.uuid4()))
        notify_ch = Characteristic(server_bus, ROOT + '/service0/char2', svc.path, str(uuid.uuid4()),
                                   ['notify'], record, seed=seed, stream=True)
        cmd_ch = Characteristic(server_bus, ROOT + '/service0/char3', svc.path, str(uuid.uuid4()),
                                ['write-without-response'], record, seed=seed, stream=True)

        # Fallback WriteValue path (BlueZ did not acquire write socket)
        cmd_proxy = dbus.Interface(
            client_bus.get_object(server_bus.get_unique_name(), cmd_ch.path, introspect=False), CHARACTERISTIC)
        empty = dbus.Dictionary({}, signature='sv')
        for seq in range(STREAM_COUNT):
            pkt = notification(seed, seq, stream_length(seq))
            call_async(loop, cmd_proxy.WriteValue, dbus.Array(pkt, signature='y'), empty)
        assert record['write_path'] == 'dbus'
        assert record['commands'] == STREAM_COUNT and record['commands_matching'] == STREAM_COUNT
        assert record['command_bytes'] == STREAM_BYTES

        # Fallback StartNotify + PropertiesChanged path
        received = []

        def on_changed(interface, changed, invalidated):
            if interface == CHARACTERISTIC and 'Value' in changed:
                received.append(bytes(changed['Value']))
                if len(received) == STREAM_COUNT:
                    loop.quit()

        client_bus.add_signal_receiver(on_changed, bus_name=server_bus.get_unique_name(),
                                       dbus_interface=PROPERTIES, signal_name='PropertiesChanged',
                                       path=notify_ch.path)
        ntf_proxy = dbus.Interface(
            client_bus.get_object(server_bus.get_unique_name(), notify_ch.path, introspect=False), CHARACTERISTIC)
        call_async(loop, ntf_proxy.StartNotify)
        limit = GLib.timeout_add(5000, lambda: (loop.quit(), False)[1])
        loop.run()
        if GLib.MainContext.default().find_source_by_id(limit):
            GLib.source_remove(limit)
        assert record['notify_path'] == 'dbus'
        assert record['subscriptions'] == 1 and record['notifications_sent'] == STREAM_COUNT
        assert len(received) == STREAM_COUNT
        for seq, pkt in enumerate(received):
            assert pkt == notification(seed, seq, stream_length(seq))
        assert not record['errors']

        notify_ch.close()
        cmd_ch.close()
        notify_ch.remove_from_connection()
        cmd_ch.remove_from_connection()
        svc.remove_from_connection()
    finally:
        server_bus.close()
        client_bus.close()


if __name__ == '__main__':
    exercise_non_stream()
    exercise_stream_sockets()
    exercise_stream_dbus_fallback()
    print('LE GATT server AcquireWrite/AcquireNotify socket and D-Bus fallback checks passed')
