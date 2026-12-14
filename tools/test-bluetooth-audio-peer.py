#!/usr/bin/env python3
"""Test the Classic audio peer with a fake BlueZ bus and packet sockets."""
import argparse
from contextlib import nullcontext
import os
import socket
import struct
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch
from xml.etree import ElementTree

import dbus
import dbus.mainloop.glib
import dbus.service
from dbus.types import UnixFd

import bluetooth_audio_peer as audio
import bluetooth_hfp_peer as hfp
from bluetooth_classic_peer import MANAGER
from bluetooth_hid_peer import ADAPTER, AGENT, OBJECT_MANAGER

ADAPTER_PATH = '/org/bluez/controller'
BOARD = ADAPTER_PATH + '/test_board'
OTHER = ADAPTER_PATH + '/other'
PRIOR = ADAPTER_PATH + '/prior'
TRANSPORT = BOARD + '/fd0'
REMOTE_SINK = BOARD + '/remote_sink'
AGENT_MANAGER = 'org.bluez.AgentManager1'
FIXTURE_RFCOMM_CHANNEL = 12


class BlueZ(dbus.service.Object):
    SUPPORTS_MULTIPLE_OBJECT_PATHS = True

    def __init__(self, bus, role, fixture, hfp_published=True, source_selection=None):
        super().__init__(bus, '/')
        self.bus, self.role, self.fixture = bus, role, fixture
        self.bus.set_exit_on_disconnect(False)
        self.other_sender = dbus.SessionBus(private=True)
        self.other_sender.set_exit_on_disconnect(False)
        self.name = dbus.service.BusName(audio.BLUEZ, bus=bus, do_not_queue=True)
        for path in ('/org/bluez', ADAPTER_PATH, BOARD, TRANSPORT, REMOTE_SINK):
            self.add_to_connection(bus, path)
        self.connected = self.bonded = False
        self.flags = {'Discoverable': False, 'Pairable': False}
        self.agent_mode_pending = False
        self.profiles = {}
        self.agent = self.endpoint = self.player = None
        self.error = None
        self.closed = self.removed = False
        self.sockets = ()
        self.marker = self.hf_io = self.hf_audio = None
        self.hfp_profile = self.hfp_uuid = None
        self.hfp_published = hfp_published
        self.at_requests = self.pcm_samples = self.connect_calls = 0
        # HFP reconnection: connections opened, the last one the board ends,
        # and the peer's tone position when the current connection opened.
        self.hfp_connections, self.hfp_last, self.pcm_base = 0, 1, 0
        self.source_selection = source_selection
        self.explicit_configurations = 0
        self.foreign_configured = False
        self.authorized = False

    def close(self):
        for sock in self.sockets:
            sock.close()
        self.other_sender.close()
        self.bus.close()

    def defer(self, callback, *args):
        def run():
            try:
                callback(*args)
            except Exception as error:
                self.error = error
                self.peer.loop.quit()
            return audio.GLib.SOURCE_REMOVE
        audio.GLib.idle_add(run)

    @dbus.service.method(OBJECT_MANAGER, out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        managed = {ADAPTER_PATH: {ADAPTER: {'Powered': dbus.Boolean(True)}, audio.MEDIA: {}},
                   PRIOR: {audio.DEVICE: {'Connected': dbus.Boolean(True), 'Bonded': dbus.Boolean(True)}}}
        if self.role == 'source' and self.bonded:
            endpoint = {'Device': dbus.ObjectPath(OTHER), 'UUID': audio.SINK, 'Codec': dbus.Byte(0),
                        'Capabilities': dbus.ByteArray(audio.CAPABILITIES)}
            managed[OTHER + '/remote_sink'] = {audio.ENDPOINT: endpoint}
            if self.source_selection == 'explicit-endpoint':
                managed[REMOTE_SINK] = {audio.ENDPOINT: {**endpoint, 'Device': dbus.ObjectPath(BOARD)}}
            if self.foreign_configured:
                managed[TRANSPORT] = {audio.TRANSPORT: {'Device': dbus.ObjectPath(BOARD), 'UUID': audio.SOURCE}}
        return managed

    @dbus.service.method(AGENT_MANAGER, in_signature='os', sender_keyword='sender')
    def RegisterAgent(self, path, capability, sender):
        assert capability == 'NoInputNoOutput'
        self.agent = (sender, path)

    @dbus.service.method(AGENT_MANAGER, in_signature='o')
    def RequestDefaultAgent(self, path):
        assert self.agent[1] == path
        self.agent_mode_pending = True

    def complete_agent_mode(self):
        self.flags['Pairable'] = True
        message = dbus.lowlevel.SignalMessage(ADAPTER_PATH, audio.PROPERTIES, 'PropertiesChanged')
        message.append(ADAPTER, dbus.Dictionary({'Pairable': dbus.Boolean(True)}, signature='sv'),
                       dbus.Array([], signature='s'), signature='sa{sv}as')
        self.bus.send_message(message)

    @dbus.service.method(AGENT_MANAGER, in_signature='o')
    def UnregisterAgent(self, path):
        assert self.agent[1] == path
        self.agent = None
        self.flags['Pairable'] = False

    @dbus.service.method(MANAGER, in_signature='osa{sv}', sender_keyword='sender')
    def RegisterProfile(self, path, uuid, options, sender):
        assert path not in self.profiles and options['Role'] == 'server'
        assert options['RequireAuthentication'] and options['RequireAuthorization']
        record = ElementTree.fromstring(options['ServiceRecord'])
        classes = [item.attrib['value'] for item in record.findall("attribute[@id='0x0001']/sequence/uuid")]
        if path.endswith('/inquiry_marker'):
            assert classes == [uuid] and 'Channel' not in options
            assert record.find("attribute[@id='0x0004']") is None
            self.marker = uuid
        else:
            assert self.role == 'hfp' and path.endswith('/hands_free')
            assert classes == [uuid, '0x111e', '0x1203']
            channel = record.find("attribute[@id='0x0004']/sequence/sequence/uint8")
            assert options['Channel'] == int(channel.attrib['value'], 16) == FIXTURE_RFCOMM_CHANNEL
            self.hfp_uuid = uuid
            self.hfp_profile = (sender, path)
        self.profiles[path] = uuid

    @dbus.service.method(MANAGER, in_signature='o')
    def UnregisterProfile(self, path):
        del self.profiles[path]

    @dbus.service.method(audio.PROPERTIES, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        assert interface == audio.DEVICE
        return {'Connected': dbus.Boolean(self.connected), 'Bonded': dbus.Boolean(self.bonded),
                'Trusted': dbus.Boolean(False), 'Address': dbus.String('fixture-board'),
                'AddressType': dbus.String('public')}

    @dbus.service.method(audio.PROPERTIES, in_signature='ss', out_signature='v')
    def Get(self, interface, field):
        if interface == audio.TRANSPORT:
            assert field == 'State'
            return 'pending'
        assert interface == ADAPTER
        if field == 'UUIDs':
            services = [self.marker] if self.marker else []
            if self.hfp_uuid and self.hfp_published:
                services.append(self.hfp_uuid)
            return dbus.Array(services, signature='s')
        if field == 'Address':
            return dbus.String('02:00:00:00:00:01')
        if field == 'Pairable' and self.agent_mode_pending:
            self.agent_mode_pending = False
            self.defer(self.complete_agent_mode)
        return dbus.Boolean(self.flags[field])

    @dbus.service.method(audio.PROPERTIES, in_signature='ssv')
    def Set(self, interface, field, value):
        assert interface == ADAPTER and field == 'Discoverable' and value.variant_level == 1
        self.flags[field] = bool(value)

    def changed(self, properties):
        message = dbus.lowlevel.SignalMessage(BOARD, audio.PROPERTIES, 'PropertiesChanged')
        message.append(audio.DEVICE, dbus.Dictionary(properties, signature='sv'),
                       dbus.Array([], signature='s'), signature='sa{sv}as')
        self.bus.send_message(message)

    @dbus.service.method(ADAPTER, in_signature='o')
    def RemoveDevice(self, path):
        assert path == BOARD and self.closed
        self.removed = True

    @dbus.service.method(audio.MEDIA, in_signature='oa{sv}', sender_keyword='sender')
    def RegisterEndpoint(self, path, properties, sender):
        assert properties['UUID'] == (audio.SOURCE if self.role == 'source' else audio.SINK)
        assert properties['Codec'] == 0 and bytes(properties['Capabilities']) == self.fixture[:4]
        self.endpoint = sender, path

    @dbus.service.method(audio.MEDIA, in_signature='o')
    def UnregisterEndpoint(self, path):
        assert self.endpoint[1] == path
        self.endpoint = None

    @dbus.service.method(audio.MEDIA, in_signature='oa{sv}', sender_keyword='sender')
    def RegisterPlayer(self, path, properties, sender):
        assert properties['CanPlay']
        self.player = sender, path

    @dbus.service.method(audio.MEDIA, in_signature='o')
    def UnregisterPlayer(self, path):
        assert self.player[1] == path
        self.player = None

    def remote(self, target, interface):
        return dbus.Interface(self.bus.get_object(*target, introspect=False), interface)

    def pair(self):
        self.connected = True
        self.changed({'Connected': dbus.Boolean(True), 'Bonded': dbus.Boolean(False),
                      'Trusted': dbus.Boolean(False)})
        self.remote(self.agent, AGENT).RequestAuthorization(
            dbus.ObjectPath(BOARD), reply_handler=self.paired, error_handler=self.failed)

    def paired(self):
        active = {'sink': audio.ADVANCED_AUDIO, 'control': audio.AVRCP_REMOTE,
                  'hfp': self.hfp_uuid}.get(self.role, self.marker)
        related = audio.AVRCP_REMOTE if self.role == 'sink' else audio.ADVANCED_AUDIO
        hid = '00001124-0000-1000-8000-00805f9b34fb'
        checks = iter([
            (self.bus, BOARD, active, False, False),
            (self.other_sender, BOARD, active, True, False),
            (self.bus, BOARD, related, True, False),
            (self.bus, BOARD, hid, True, False),
            (self.bus, PRIOR, active, True, False),
            (self.bus, OTHER, active, True, False),
            (self.bus, BOARD, active, True, True),
        ])

        def check_next():
            case = next(checks, None)
            if case is None:
                self.authorized = True
                self.authorized_profile()
                return
            bus, device, uuid, bonded, allowed = case
            if bonded and not self.bonded:
                self.bonded = True
                self.changed({'Bonded': dbus.Boolean(True)})
                self.peer.added(dbus.ObjectPath(OTHER), {audio.DEVICE: {'Connected': True, 'Bonded': True}})
            remote = dbus.Interface(bus.get_object(*self.agent, introspect=False), AGENT)

            def success():
                if not allowed:
                    return self.failed(AssertionError('unrelated service authorization succeeded'))
                check_next()

            def rejected(error):
                if allowed or error.get_dbus_name() != 'org.bluez.Error.Rejected':
                    return self.failed(error)
                check_next()

            remote.AuthorizeService(dbus.ObjectPath(device), uuid, reply_handler=success, error_handler=rejected)

        check_next()

    def authorized_profile(self):
        if self.role == 'sink':
            self.configure(lambda: None, self.failed)
        if self.role == 'source':
            self.changed({'ServicesResolved': dbus.Boolean(True)})
        if self.role == 'control':
            self.remote(self.player, audio.MPRIS).Play(reply_handler=self.disconnected,
                                                       error_handler=self.failed)
        if self.role == 'hfp':
            self.open_hfp()

    def open_hfp(self, offer=True):
        control, remote = socket.socketpair()
        media, peer_media = socket.socketpair(type=socket.SOCK_SEQPACKET)
        self.sockets += (control, remote, media, peer_media)
        self.hf_io, self.hf_audio = remote, media
        # The peer's audio socket is nonblocking (HandsFreePeer.open_audio).
        media.setblocking(False)
        self.hfp_connections += 1
        self.at_requests = self.pcm_samples = 0
        self.pcm_base = self.peer.record['pcm_samples']
        final = self.hfp_connections == self.hfp_last
        commands = {
            b'AT+BRSF=0\r': b'+BRSF: 0',
            b'AT+CIND=?\r': b'+CIND: ("service",(0,1)),("call",(0,1))',
            b'AT+CIND?\r': b'+CIND: 0,0,0,0,0,0,0',
            b'AT+CMER=3,0,0,1\r': b'',
        }
        pending = bytearray()

        def respond(fd, events):
            del fd, events
            try:
                pending.extend(remote.recv(64))
                if pending.endswith(b'\r'):
                    value = commands[bytes(pending)]
                    if value:
                        remote.sendall(b'\r\n' + value + b'\r\n')
                    remote.sendall(b'\r\nOK\r\n')
                    pending.clear()
                    self.at_requests += 1
            except Exception as error:
                self.failed(error)
                return audio.GLib.SOURCE_REMOVE
            return self.at_requests != len(commands)

        def capture(fd, events):
            del fd, events
            try:
                packet = peer_media.recv(255)
                assert len(packet) == 48
                if not self.pcm_samples:
                    peer_media.sendall(bytes(48))
                samples = struct.unpack(f'<{len(packet) // 2}h', packet)
                position = self.pcm_base + self.pcm_samples
                assert self.at_requests == len(commands)
                assert samples == tuple(hfp.TONE[(position + i) % hfp.PERIOD] for i in range(len(samples)))
                self.pcm_samples += len(samples)
                if self.pcm_samples >= hfp.CAPTURE_SAMPLES:
                    # Only the last connection ends from the board; the peer
                    # ends the others while its audio runs.
                    if final:
                        peer_media.close()
                        remote.close()
                        self.disconnected()
                    return audio.GLib.SOURCE_REMOVE
            except Exception as error:
                self.failed(error)
                return audio.GLib.SOURCE_REMOVE
            return audio.GLib.SOURCE_CONTINUE

        for sock, callback in ((remote, respond), (peer_media, capture)):
            audio.GLib.io_add_watch(sock.fileno(), audio.GLib.PRIORITY_DEFAULT, audio.GLib.IO_IN, callback)
        if not offer:
            control.setblocking(False)
            return control
        self.remote(self.hfp_profile, 'org.bluez.Profile1').NewConnection(
            dbus.ObjectPath(BOARD), UnixFd(control.fileno()), dbus.Dictionary({}, signature='sv'),
            reply_handler=lambda: None, error_handler=self.failed)

    def failed(self, error):
        self.error = error
        self.peer.loop.quit()

    def configure(self, complete, failed, explicit=None):
        endpoint = self.remote(self.endpoint, audio.ENDPOINT)

        def configured(capabilities):
            assert bytes(capabilities) == self.fixture[:4]
            state = 'idle' if self.role == 'source' else 'pending'
            endpoint.SetConfiguration(
                dbus.ObjectPath(TRANSPORT),
                dbus.Dictionary({'Device': dbus.ObjectPath(BOARD), 'Codec': dbus.Byte(0),
                                 'Configuration': dbus.ByteArray(capabilities), 'State': state},
                                signature='sv'),
                reply_handler=complete, error_handler=failed)

        if explicit is not None:
            configured(explicit)
        else:
            endpoint.SelectConfiguration(dbus.ByteArray(self.fixture[:4]), reply_handler=configured,
                                         error_handler=failed)

    @dbus.service.method(audio.ENDPOINT, in_signature='oa{sv}', sender_keyword='sender', path_keyword='path',
                         async_callbacks=('success', 'error'))
    def SetConfiguration(self, endpoint, properties, sender, path, success, error):
        assert self.source_selection == 'explicit-endpoint' and path == REMOTE_SINK
        assert (sender, endpoint) == self.endpoint
        self.explicit_configurations += 1
        self.configure(success, error, explicit=properties['Capabilities'])

    @dbus.service.method(audio.DEVICE, in_signature='s', async_callbacks=('success', 'error'))
    def ConnectProfile(self, uuid, success, error):
        assert self.role == 'source' and uuid == audio.SINK and self.source_selection != 'explicit-endpoint'
        self.connect_calls += 1
        if self.connect_calls == 1:
            error(dbus.DBusException('busy', name='org.bluez.Error.InProgress'))
            return
        assert self.authorized
        if self.source_selection == 'foreign-endpoint':
            self.foreign_configured = True
            success()
            self.disconnected()
        else:
            self.configure(success, error)

    def drop_hfp(self):
        # The board's ends of the current connection close, as a lost link does.
        for sock in (self.hf_io, self.hf_audio):
            sock.shutdown(socket.SHUT_RDWR)

    def reopen_hfp(self):
        # The gateway pages the peer back once it is reachable.
        audio.GLib.timeout_add(50, lambda: self.defer(self.open_hfp) and False)

    @dbus.service.method(audio.DEVICE)
    def Disconnect(self):
        self.drop_hfp()
        self.connected = False
        self.changed({'Connected': dbus.Boolean(False)})

    def disconnected(self):
        self.closed = True
        self.connected = False
        self.changed({'Connected': dbus.Boolean(False)})

    def open_direct_avdtp(self, unused_local, remote, psm):
        assert self.source_selection == 'direct-avdtp' and remote == 'fixture-board' and psm == audio.AVDTP_PSM
        assert self.bonded and self.connected and self.endpoint is None
        if self.sockets:
            assert self.direct_commands == 4
            return self.sockets[2]
        signaling, board_signaling = socket.socketpair(type=socket.SOCK_SEQPACKET)
        media, board_media = socket.socketpair(type=socket.SOCK_SEQPACKET)

        class Media(socket.socket):
            def getsockopt(self, level, option, length):
                assert (level, option, length) == (socket.SOL_L2CAP, audio.L2CAP_OPTIONS, 4)
                return struct.pack('=HH', 672, 672)

        media = Media(fileno=media.detach())
        self.sockets = signaling, board_signaling, media, board_media
        self.direct_commands = 0
        commands = (
            (b'\x00\x01', b'\x02\x01\x04\x08'),
            (b'\x10\x02\x04', b'\x12\x02\x01\x00\x07\x06\x00\x00' + audio.CAPABILITIES),
            (b'\x20\x03\x04\x04\x01\x00\x07\x06\x00\x00' + self.fixture[:4], b'\x22\x03'),
            (b'\x30\x06\x04', b'\x32\x06'),
            (b'\x40\x07\x04', b'\x42\x07'),
        )

        def respond(unused, events):
            assert events & audio.GLib.IO_IN
            if self.direct_commands == 2:
                assert self.peer.record['avdtp_control_ready'] and self.peer.record['after_bond_delay_elapsed']
            request, reply = commands[self.direct_commands]
            assert board_signaling.recv(64) == request
            board_signaling.sendall(reply)
            self.direct_commands += 1
            return self.direct_commands < len(commands)

        def capture(unused, events):
            assert events & audio.GLib.IO_IN and self.direct_commands == len(commands)
            data, frames, _ = audio.read_packet(board_media.recv(672))
            assert data == self.fixture[4:] and frames == 4
            self.disconnected()
            return audio.GLib.SOURCE_REMOVE

        for channel, handler in ((board_signaling, respond), (board_media, capture)):
            audio.GLib.io_add_watch(channel.fileno(), audio.GLib.PRIORITY_DEFAULT, audio.GLib.IO_IN, handler)
        return signaling

    @dbus.service.method(audio.TRANSPORT, out_signature='hqq')
    def Acquire(self):
        self.sockets = socket.socketpair(type=socket.SOCK_SEQPACKET)
        exported, board = self.sockets
        if self.role == 'sink':
            frames = audio.split_frames(self.fixture[4:])
            data = next(audio.packets(frames, 672, 0, 0, 1))
            assert board.send(data) == len(data)
            self.defer(self.disconnected)
        else:
            def inspect(fd, condition):
                del fd, condition
                try:
                    data, frames, _ = audio.read_packet(board.recv(672))
                    assert data == self.fixture[4:] and frames == 4
                    self.disconnected()
                except Exception as error:
                    self.failed(error)
                return audio.GLib.SOURCE_REMOVE
            audio.GLib.io_add_watch(board.fileno(), audio.GLib.PRIORITY_DEFAULT, audio.GLib.IO_IN, inspect)
        return UnixFd(exported.fileno()), dbus.UInt16(672), dbus.UInt16(672)

    @dbus.service.method(audio.TRANSPORT)
    def Release(self):
        pass


def exercise(role, fixture, source_selection=None):
    bus = dbus.SessionBus(private=True)
    fake = BlueZ(bus, role, fixture.read_bytes(), source_selection=source_selection)
    args = SimpleNamespace(role=role, seconds=5, sbc=fixture if role != 'control' else None,
                           peer_file=None, packets=1, play=int(role == 'control'),
                           inquiry_periods=8, input=Path('mock-audio-input.bin'),
                           digest=None, after_bond_seconds=0.002 if source_selection in
                           ('explicit-endpoint', 'direct-avdtp') else 0,
                           direct_avdtp=source_selection == 'direct-avdtp')
    record = {'packets': 0, 'sbc_bytes': 0, 'frames': 0, 'play': 0, 'cleanup_errors': []}
    peer = fake.peer = audio.AudioPeer(args, record)
    if role == 'source':
        peer.selected_device = BOARD

    def publish(path, data):
        assert path == args.input and data[:16] == peer.fixture_uuid.bytes[::-1]
        assert len(data) == 18 and data[16] == {'source': 8, 'sink': 4, 'control': 16}[role]
        fake.defer(fake.pair)

    try:
        with (patch.object(audio, 'publish_input', side_effect=publish),
              patch.object(peer, 'open_hid_channel', side_effect=fake.open_direct_avdtp)):
            peer.run()
    except audio.FixtureError as error:
        if fake.error:
            raise fake.error
        assert source_selection == 'foreign-endpoint' and str(error) == 'source-endpoint-not-selected'
    finally:
        try:
            peer.close()
        finally:
            fake.close()
    assert fake.error is None and record['bonded']
    assert fake.authorized and record['pairing_callbacks']['service-authorized'] == 1
    assert fake.removed and not any(fake.flags.values()) and not record['cleanup_errors']
    assert all(value is None for value in (fake.endpoint, fake.player, fake.agent)) and not fake.profiles
    if source_selection == 'foreign-endpoint':
        assert record['stage'] == 'source-profile-connected' and not record['packets'] and not fake.sockets
        return
    assert record['stage'] == 'complete'
    if role == 'control':
        assert record['play'] == 1
    else:
        assert record['packets'] == 1 and record['frames'] == 4 and record['sbc_bytes'] == 332
    if role == 'source':
        if source_selection == 'direct-avdtp':
            assert record['source_selection'] == source_selection and fake.direct_commands == 5
            assert not fake.connect_calls and not fake.explicit_configurations
        elif source_selection == 'explicit-endpoint':
            assert record['source_selection'] == source_selection
            assert record['after_bond_delay_elapsed']
            assert record['compatible_sink_endpoints'] == fake.explicit_configurations == 1
            assert not fake.connect_calls and not record.get('configuration_selections')
        else:
            assert record['source_selection'] == 'connect-profile'
            assert fake.connect_calls == 2 and not record['compatible_sink_endpoints']
            assert record['configuration_selections'] == 1
    if role in ('source', 'sink'):
        assert record['sbc_configuration'] == fixture.read_bytes()[:4].hex()


def exercise_hfp():
    bus = dbus.SessionBus(private=True)
    fake = BlueZ(bus, 'hfp', b'')
    args = SimpleNamespace(seconds=5, inquiry_periods=8, input=Path('mock-hfp-input.bin'))
    record = dict(channels=0, at_responses=0, pcm_samples=0, pcm_packets=0, pcm_bytes=0, cleanup_errors=[],
                  codec_selections=[], activations=0, bvra_off=0, unexpected_lines=0, streams=[])
    peer = fake.peer = hfp.HandsFreePeer(args, record)

    def publish(path, data):
        assert path == args.input
        assert data == peer.fixture_uuid.bytes[::-1] + bytes([8, FIXTURE_RFCOMM_CHANNEL, 0, 0])
        assert fake.marker == str(peer.fixture_uuid) and fake.hfp_uuid != fake.marker
        assert set(fake.profiles.values()) == {fake.marker, fake.hfp_uuid}
        fake.defer(fake.pair)

    try:
        allocate = peer.available_rfcomm_channel

        def fake_allocate():
            probe = Mock()
            probe.getsockname.return_value = ('02:00:00:00:00:01', FIXTURE_RFCOMM_CHANNEL)
            socket_api = SimpleNamespace(AF_BLUETOOTH=socket.AF_BLUETOOTH, SOCK_STREAM=socket.SOCK_STREAM,
                                         BTPROTO_RFCOMM=socket.BTPROTO_RFCOMM, socket=Mock(return_value=nullcontext(probe)))
            with patch.object(hfp, 'socket', socket_api):
                channel = allocate()
            socket_api.socket.assert_called_once_with(socket.AF_BLUETOOTH, socket.SOCK_STREAM, socket.BTPROTO_RFCOMM)
            probe.bind.assert_called_once_with(('02:00:00:00:00:01', 0))
            probe.listen.assert_called_once_with(1)
            return channel

        with (patch.object(hfp, 'publish_input', side_effect=publish),
              patch.object(peer, 'available_rfcomm_channel', side_effect=fake_allocate),
              patch.object(peer, 'listen_sco', return_value=nullcontext()),
              patch.object(peer, 'open_audio', side_effect=lambda _: (fake.hf_audio, 96))):
            peer.run()
    except hfp.FixtureError:
        if fake.error:
            raise fake.error
        raise
    finally:
        try:
            peer.close()
        finally:
            fake.close()
    assert record['stage'] == 'complete' and record['bonded'] and record['channels'] == 1
    assert fake.authorized and record['pairing_callbacks']['service-authorized'] == 1
    assert fake.at_requests == record['at_responses'] == 4 and fake.removed
    assert record['pcm_samples'] == fake.pcm_samples >= hfp.CAPTURE_SAMPLES
    assert record['pcm_bytes'] == 2 * fake.pcm_samples == 48 * record['pcm_packets']
    assert record['streams'][0]['rx_packets'] == 1 and record['streams'][0]['rx_bytes'] == 48
    assert fake.agent is None and not fake.profiles and not record['cleanup_errors']


def exercise_hfp_reconnect(gateway_pages=True):
    """Three outages, each after a capture, then the board's disconnection.
    gateway_pages: after (a) and (b) the gateway pages the peer back, as after
    a silent loss (0x08); otherwise it waits, as after the controller's
    power-off (0x15), and the peer connects itself once a paging gateway
    would have paged (the board's timings are shortened here; (a) is still
    back before the gateway notices the loss, (b) is not)."""
    bus = dbus.SessionBus(private=True)
    fake = BlueZ(bus, 'hfp', b'')
    fake.hfp_last = 4
    args = SimpleNamespace(seconds=60, inquiry_periods=8, input=Path('mock-hfp-input.bin'), reconnect=True)
    record = dict(channels=0, at_responses=0, pcm_samples=0, pcm_packets=0, pcm_bytes=0, cleanup_errors=[],
                  codec_selections=[], activations=0, bvra_off=0, unexpected_lines=0, streams=[])
    peer = fake.peer = hfp.HandsFreePeer(args, record)
    switches = []

    def publish(path, data):
        assert data[-4:] == bytes([8, FIXTURE_RFCOMM_CHANNEL, 0, len(hfp.RECONNECTS)])
        fake.defer(fake.pair)

    def rfkill(blocked):
        switches.append(blocked)
        if blocked:
            fake.drop_hfp()
            fake.connected = False
            fake.changed({'Connected': dbus.Boolean(False)})

    def connect_gateway():
        assert not fake.connected
        fake.connected = True
        record['channels'] += 1
        return fake.open_hfp(offer=False)

    try:
        with (patch.object(hfp, 'publish_input', side_effect=publish),
              patch.object(peer, 'available_rfcomm_channel', return_value=FIXTURE_RFCOMM_CHANNEL),
              patch.object(peer, 'listen_sco', return_value=nullcontext()),
              patch.object(peer, 'open_audio', side_effect=lambda _: (fake.hf_audio, 96)),
              patch.object(peer, 'rfkill', side_effect=rfkill),
              patch.object(peer, 'power_on', side_effect=fake.reopen_hfp if gateway_pages else None),
              patch.multiple(hfp, SUPERVISION_SECONDS=4, FIRST_BACKOFF_SECONDS=0, BACKOFF_SECONDS=0,
                             PAGE_SECONDS=0),
              patch.object(peer, 'pause') as pause,
              patch.object(peer, 'connect_gateway', side_effect=connect_gateway)):
            peer.run()
    except hfp.FixtureError:
        if fake.error:
            raise fake.error
        raise
    finally:
        try:
            peer.close()
        finally:
            fake.close()
    assert record['stage'] == 'complete' and record['channels'] == 4 and fake.hfp_connections == 4
    assert switches == [True, False, True, False]
    assert [c.args[0] for c in pause.call_args_list if c.args[0] in (hfp.OFF_SECONDS, hfp.UNREACHABLE_SECONDS)] == \
        [hfp.OFF_SECONDS, hfp.UNREACHABLE_SECONDS]
    assert [r['scenario'] for r in record['reconnections']] == list(hfp.RECONNECTS)
    openers = ['gateway', 'gateway'] if gateway_pages else ['unit', 'unit']
    assert [r['opener'] for r in record['reconnections']] == openers + ['unit']
    assert record['at_responses'] == 16 and len(record['streams']) == 4
    assert all(stream['samples'] >= hfp.CAPTURE_SAMPLES for stream in record['streams'])
    assert fake.removed and not record['cleanup_errors']


def exercise_sdp_query():
    """The peer reads the RFCOMM channel from the gateway's HFP AG record,
    paging again after a page that fails."""
    record = {}
    peer = hfp.HandsFreePeer(SimpleNamespace(seconds=5), record)
    class Board(socket.socket):
        def bind(self, address):
            assert address == ('local', 0, 0, 0)

        def connect_ex(self, address):
            assert address == ('remote', hfp.SDP_PSM, 0, 0)
            return 0

    near, gateway = socket.socketpair(type=socket.SOCK_SEQPACKET)
    board = Board(fileno=near.detach())
    missed, unanswered = socket.socketpair(type=socket.SOCK_SEQPACKET)
    first = Board(fileno=missed.detach())
    pages = iter((hfp.FixtureError('hfp-sdp-connect-timeout'), None))

    def page(*args):
        outcome = next(pages)
        if outcome:
            raise outcome
    # The record of drivers/bluetooth/bt_sdp_server.c: one attribute list
    # with the protocol descriptor list, L2CAP then RFCOMM channel 1.
    lists = bytes((0x35, 0x13, 0x35, 0x11, 0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00,
                   0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x01))
    gateway.send(struct.pack('>BHHH', hfp.SDP_SEARCH_ATTRIBUTE_RESPONSE, 1, len(lists) + 3, len(lists)) +
                 lists + b'\0')
    sockets = SimpleNamespace(AF_BLUETOOTH=socket.AF_BLUETOOTH, SOCK_SEQPACKET=socket.SOCK_SEQPACKET,
                              BTPROTO_L2CAP=socket.BTPROTO_L2CAP, BDADDR_BREDR=0,
                              socket=Mock(side_effect=[first, board]))
    with (patch.object(hfp, 'socket', sockets), patch.object(peer, 'hid_writable', side_effect=page),
          patch.object(peer, 'ready', side_effect=lambda sock, readiness, operation, *rest: operation())):
        peer.loop = None
        assert peer.query_gateway('local', 'remote') == 1
    request = gateway.recv(64)
    assert request[0] == hfp.SDP_SEARCH_ATTRIBUTE and request[5:] == hfp.SDP_AG_QUERY
    assert record['page_failures'] == ['hfp-sdp-connect-timeout'] and first.fileno() == -1
    gateway.close()
    unanswered.close()


def exercise_unpublished_hfp():
    bus = dbus.SessionBus(private=True)
    fake = BlueZ(bus, 'hfp', b'', hfp_published=False)
    record = dict(channels=0, at_responses=0, pcm_samples=0, pcm_packets=0, cleanup_errors=[])
    peer = fake.peer = hfp.HandsFreePeer(SimpleNamespace(seconds=5, inquiry_periods=8), record)
    try:
        with (patch.object(peer, 'available_rfcomm_channel', return_value=FIXTURE_RFCOMM_CHANNEL),
              patch.object(hfp, 'publish_input') as publish):
            try:
                peer.run()
            except hfp.FixtureError as error:
                assert str(error) == 'hfp-service-not-registered'
            else:
                raise AssertionError('unpublished HFP service accepted')
            publish.assert_not_called()
    finally:
        try:
            peer.close()
        finally:
            fake.close()
    assert fake.hfp_uuid and not fake.marker
    assert fake.agent is None and not fake.profiles and not record['cleanup_errors']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sbc', type=Path, required=True)
    args = parser.parse_args()
    os.environ['DBUS_SYSTEM_BUS_ADDRESS'] = os.environ['DBUS_SESSION_BUS_ADDRESS']
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    for role in ('source', 'sink', 'control'):
        exercise(role, args.sbc)
    exercise('source', args.sbc, 'explicit-endpoint')
    exercise('source', args.sbc, 'foreign-endpoint')
    exercise('source', args.sbc, 'direct-avdtp')
    exercise_hfp()
    exercise_hfp_reconnect()
    exercise_hfp_reconnect(gateway_pages=False)
    exercise_sdp_query()
    exercise_unpublished_hfp()
    print('Classic audio peer roles, scoped A2DP endpoint selection and missing HFP advertisement checks passed.')


if __name__ == '__main__':
    main()
