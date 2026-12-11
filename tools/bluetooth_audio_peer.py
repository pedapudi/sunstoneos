#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Emulate a Classic audio source, sink or AVRCP target through BlueZ.

The board input contains a generated inquiry UUID, the profile and its
duration. The optional private board selector is six address bytes in HCI
order. It is never copied to the result.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import signal
import socket
import struct
import time

import dbus
import dbus.service

from bluetooth_classic_peer import ClassicPeer
from bluetooth_central import METHOD_SECONDS
from bluetooth_hid_peer import ADAPTER, BLUEZ, DEVICE, OBJECT_MANAGER, PROPERTIES, FixtureError, publish_input
from bluetooth_peer import GLib, signal_add

MEDIA = 'org.bluez.Media1'
ENDPOINT = 'org.bluez.MediaEndpoint1'
TRANSPORT = 'org.bluez.MediaTransport1'
MPRIS = 'org.mpris.MediaPlayer2.Player'
PATH = '/org/sunstoneos/bluetooth_audio_peer'
SOURCE = '0000110a-0000-1000-8000-00805f9b34fb'
SINK = '0000110b-0000-1000-8000-00805f9b34fb'
# BlueZ a2dp.c and avctp.c authorize their incoming signaling sockets
# using the profile UUID, independently of the fixture inquiry marker.
ADVANCED_AUDIO = '0000110d-0000-1000-8000-00805f9b34fb'
AVRCP_REMOTE = '0000110e-0000-1000-8000-00805f9b34fb'
CAPABILITIES = bytes.fromhex('3f ff 02 fa')
RTP_HEADER = 12
SBC_HEADER = 1
MAX_FRAMES = 15
AVDTP_PSM = 0x19
AVDTP_DISCOVER, AVDTP_GET_CAPABILITIES, AVDTP_SET_CONFIGURATION = 1, 2, 3
AVDTP_OPEN, AVDTP_START, AVDTP_ACCEPT = 6, 7, 2
AVDTP_MEDIA_TRANSPORT, AVDTP_MEDIA_CODEC = 1, 7
L2CAP_OPTIONS = 1  # Linux net/bluetooth/l2cap.h


def frame_length(data, offset):
    """SBC header length and frame geometry from A2DP 1.3 §12.9."""
    if len(data) - offset < 4 or data[offset] != 0x9c:
        raise FixtureError('sbc-header')
    geometry, pool = data[offset + 1:offset + 3]
    blocks = 4 * (1 + ((geometry >> 4) & 3))
    mode = (geometry >> 2) & 3
    subbands = 8 if geometry & 1 else 4
    channels = 1 if not mode else 2
    if not 2 <= pool <= min(250, subbands * (16 if mode < 2 else 32)):
        raise FixtureError('sbc-bitpool')
    audio_bits = blocks * pool * (channels if mode < 2 else 1)
    if mode == 3:
        audio_bits += subbands
    length = 4 + subbands * channels // 2 + (audio_bits + 7) // 8
    if length > len(data) - offset:
        raise FixtureError('sbc-length')
    return length, blocks * subbands


def split_frames(data):
    offset = 0
    while offset < len(data):
        length, samples = frame_length(data, offset)
        yield data[offset:offset + length], samples
        offset += length


def choose_sbc(capabilities, preference):
    if len(capabilities) != 4 or len(preference) != 4:
        raise FixtureError('sbc-capabilities')
    fields = ((0, 0xf0), (0, 0x0f), (1, 0xf0), (1, 0x0c), (1, 0x03))
    out = bytearray(4)
    for byte, mask in fields:
        option = capabilities[byte] & preference[byte] & mask
        if not option:
            raise FixtureError('sbc-format')
        out[byte] |= option & -option
    out[2] = max(capabilities[2], preference[2])
    out[3] = min(capabilities[3], preference[3])
    if not 2 <= out[2] <= out[3] <= 250:
        raise FixtureError('sbc-bitpool')
    return bytes(out)


def packets(frames, mtu, timestamp, sequence, ssrc):
    """Packetize complete frames. RTP sequence and timestamp use wire wrap."""
    payload = bytearray()
    samples = count = 0
    for frame, samples_in_frame in frames:
        if len(frame) > mtu - RTP_HEADER - SBC_HEADER:
            raise FixtureError('media-mtu')
        if count == MAX_FRAMES or len(payload) + len(frame) > mtu - RTP_HEADER - SBC_HEADER:
            yield rtp_packet(payload, count, timestamp, sequence, ssrc)
            timestamp = (timestamp + samples) & 0xffffffff
            sequence = (sequence + 1) & 0xffff
            payload.clear()
            count = samples = 0
        payload.extend(frame)
        count += 1
        samples += samples_in_frame
    if count:
        yield rtp_packet(payload, count, timestamp, sequence, ssrc)


def rtp_packet(payload, count, timestamp, sequence, ssrc):
    return (b'\x80\x60' + sequence.to_bytes(2, 'big') + timestamp.to_bytes(4, 'big') +
            ssrc.to_bytes(4, 'big') + bytes([count]) + bytes(payload))


def read_packet(packet):
    header = RTP_HEADER + SBC_HEADER
    if len(packet) <= header or packet[0] != 0x80 or packet[1] & 0x7f != 0x60:
        raise FixtureError('rtp-header')
    count = packet[RTP_HEADER]
    if not 1 <= count <= MAX_FRAMES:
        raise FixtureError('sbc-packet-header')
    frames = list(split_frames(packet[header:]))
    if len(frames) != count:
        raise FixtureError('sbc-frame-count')
    return packet[header:], count, sum(samples for _, samples in frames)


class Refused(dbus.DBusException):
    _dbus_error_name = 'org.bluez.Error.NotAuthorized'


class Endpoint(dbus.service.Object):
    def __init__(self, peer):
        self.peer = peer
        super().__init__(peer.bus, PATH + '/endpoint')

    @dbus.service.method(ENDPOINT, in_signature='ay', out_signature='ay', sender_keyword='sender')
    def SelectConfiguration(self, capabilities, sender):
        self.peer.check_sender(sender)
        self.peer.record['configuration_selections'] = self.peer.record.get('configuration_selections', 0) + 1
        return dbus.ByteArray(choose_sbc(bytes(capabilities), self.peer.capabilities))

    @dbus.service.method(ENDPOINT, in_signature='oa{sv}', sender_keyword='sender')
    def SetConfiguration(self, transport, properties, sender):
        self.peer.check_sender(sender)
        device = properties.get('Device')
        if not device or int(properties.get('Codec', -1)) != 0:
            raise Refused()
        self.peer.claim(device, sender, pairing=False)
        configuration = bytes(properties.get('Configuration', b''))
        if choose_sbc(configuration, self.peer.capabilities) != configuration:
            raise Refused()
        if self.peer.transport and self.peer.transport != transport:
            raise Refused()
        self.peer.transport = transport
        self.peer.record['sbc_configuration'] = configuration.hex()
        self.peer.state = properties.get('State', 'idle')
        self.peer.loop.quit()

    @dbus.service.method(ENDPOINT, in_signature='o', sender_keyword='sender')
    def ClearConfiguration(self, transport, sender):
        self.peer.check_sender(sender)
        if self.peer.transport == transport:
            self.peer.transport = None
            self.peer.loop.quit()

    @dbus.service.method(ENDPOINT, sender_keyword='sender')
    def Release(self, sender):
        self.peer.check_sender(sender)
        self.peer.stop()


class Player(dbus.service.Object):
    def __init__(self, peer):
        self.peer = peer
        super().__init__(peer.bus, PATH + '/player')

    def button(self, sender, operation):
        self.peer.check_sender(sender)
        if not self.peer.device or not self.peer.board_bonded:
            raise Refused()
        self.peer.record[operation] += 1
        self.peer.loop.quit()

    @dbus.service.method(MPRIS, sender_keyword='sender')
    def Play(self, sender):
        self.button(sender, 'play')

    @dbus.service.method(MPRIS, sender_keyword='sender')
    def Pause(self, sender):
        self.button(sender, 'pause')

    @dbus.service.method(MPRIS, sender_keyword='sender')
    def Stop(self, sender):
        self.button(sender, 'stop')


class AudioPeer(ClassicPeer):
    def __init__(self, args, record):
        super().__init__(args, record)
        self.transport = None
        self.media = None
        self.board_bonded = self.board_closed = False
        self.endpoint_registered = self.player_registered = False
        self.state = 'idle'
        self.capabilities = CAPABILITIES
        self.frames = b''
        self.selector = None
        if args.sbc:
            fixture = args.sbc.read_bytes()
            self.capabilities, self.frames = fixture[:4], fixture[4:]
            if (choose_sbc(self.capabilities, CAPABILITIES) != self.capabilities or
                    not self.frames):
                raise FixtureError('sbc-fixture')
        if args.peer_file:
            selector = args.peer_file.read_bytes()
            if len(selector) != 6 or not any(selector):
                raise FixtureError('peer-selector')
            self.selector = '/dev_' + '_'.join(f'{byte:02X}' for byte in reversed(selector))

    def check_sender(self, sender):
        if sender != self.bluez:
            raise Refused()

    def claim(self, device, sender, pairing):
        if self.selector is not None and str(device) != str(self.adapter) + self.selector:
            raise Refused()
        if not pairing and not self.devices.get(device, {}).get('Bonded'):
            raise Refused()
        super().claim(device, sender, pairing)
        self.board_bonded = not pairing
        self.loop.quit()

    def observe(self, interface, changes, invalidated, path):
        super().observe(interface, changes, invalidated, path)
        if self.device is None and path == self.selected_device and path not in self.prior_bonds:
            properties = self.devices[path]
            if properties.get('Connected') and properties.get('Bonded') and not properties.get('Trusted'):
                self.claim(path, self.bluez, pairing=False)
        if path == self.device:
            self.board_bonded = bool(self.devices[path].get('Bonded'))
            if 'Connected' in changes and not changes['Connected']:
                self.board_closed = True
            self.loop.quit()

    def transport_changed(self, interface, changes, invalidated, path):
        del interface, invalidated
        if path == self.transport and 'State' in changes:
            self.state = changes['State']
            self.loop.quit()

    def prepare(self):
        self.setup()
        self.media = self.interface(self.adapter, MEDIA)
        self.bus.add_signal_receiver(self.transport_changed, bus_name=BLUEZ, signal_name='PropertiesChanged',
                                     dbus_interface=PROPERTIES, arg0=TRANSPORT, path_keyword='path')
        if self.args.role != 'control' and not self.args.direct_avdtp:
            self.endpoint = Endpoint(self)
            profile_uuid = SOURCE if self.args.role == 'source' else SINK
            self.call(self.media.RegisterEndpoint, dbus.ObjectPath(PATH + '/endpoint'),
                      dbus.Dictionary({'UUID': profile_uuid, 'Codec': dbus.Byte(0),
                                       'Capabilities': dbus.ByteArray(self.capabilities)}, signature='sv'))
            self.endpoint_registered = True
            if self.args.role == 'sink':
                self.profile_uuids.add(ADVANCED_AUDIO)
        if self.args.play:
            self.player = Player(self)
            self.call(self.media.RegisterPlayer, dbus.ObjectPath(PATH + '/player'),
                      dbus.Dictionary({'PlaybackStatus': 'Stopped', 'CanControl': dbus.Boolean(True),
                                       'CanPlay': dbus.Boolean(True), 'CanPause': dbus.Boolean(True)},
                                      signature='sv'))
            self.player_registered = True
            self.profile_uuids.add(AVRCP_REMOTE)
        self.register_marker()
        self.require_marker()
        self.enable('Discoverable')
        profile = {'source': 8, 'sink': 4, 'control': 16}[self.args.role]
        publish_input(self.args.input, self.fixture_uuid.bytes[::-1] + bytes([profile, self.args.inquiry_periods]))

    def transfer(self, sock, read_mtu, write_mtu):
        digest = hashlib.sha256()
        previous = None
        next_packet = None
        error = None
        done = False
        started = time.monotonic_ns()
        source = self.args.role == 'source'
        if source:
            seed = int.from_bytes(os.urandom(10), 'big')
            queue = packets(split_frames(self.frames), write_mtu, (seed >> 16) & 0xffffffff,
                            seed & 0xffff, seed >> 48)

        def advance(fd, events):
            nonlocal done, error, previous, next_packet
            del fd
            try:
                if source:
                    if next_packet is None:
                        next_packet = next(queue, None)
                    if next_packet is None:
                        done = True
                    elif events & GLib.IO_OUT:
                        if sock.send(next_packet) != len(next_packet):
                            raise FixtureError('media-short-write')
                        self.observe_packet(next_packet, digest)
                        next_packet = None
                elif events & GLib.IO_IN:
                    packet = sock.recv(read_mtu)
                    if len(packet) < RTP_HEADER + SBC_HEADER + 4:
                        raise FixtureError('media-short-read')
                    sequence = int.from_bytes(packet[2:4], 'big')
                    timestamp = int.from_bytes(packet[4:8], 'big')
                    if previous and previous != (sequence, timestamp):
                        raise FixtureError('media-rtp-gap')
                    samples = self.observe_packet(packet, digest)
                    previous = ((sequence + 1) & 0xffff, (timestamp + samples) & 0xffffffff)
                    done = self.record['packets'] == self.args.packets
                if not done and events & (GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL):
                    raise FixtureError('media-closed')
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except (OSError, FixtureError) as failure:
                error = failure
                done = True
            if done:
                self.loop.quit()
                return GLib.SOURCE_REMOVE
            return GLib.SOURCE_CONTINUE

        sock.setblocking(False)
        readiness = GLib.IO_OUT if source else GLib.IO_IN
        watch = GLib.io_add_watch(sock.fileno(), GLib.PRIORITY_DEFAULT,
                                  readiness | GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL, advance)
        try:
            self.wait(lambda: done, 'media-transfer')
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        if error:
            raise error
        self.record['media_ns'] = time.monotonic_ns() - started
        self.record['sbc_sha256'] = digest.hexdigest()
        expected = self.args.digest or (hashlib.sha256(self.frames).hexdigest() if self.frames else None)
        if expected and self.record['sbc_sha256'] != expected:
            raise FixtureError('sbc-digest')

    def observe_packet(self, packet, digest):
        payload, count, samples = read_packet(packet)
        digest.update(payload)
        self.record['packets'] += 1
        self.record['sbc_bytes'] += len(payload)
        self.record['frames'] += count
        return samples

    def acquire(self, transport):
        result = []

        def completed(*reply):
            result.append(reply)
            self.loop.quit()

        def failed(error):
            result.append(error)
            self.loop.quit()

        transport.Acquire(reply_handler=completed, error_handler=failed, timeout=METHOD_SECONDS)
        self.wait(lambda: result, 'acquire', min(self.deadline, time.monotonic() + METHOD_SECONDS))
        if isinstance(result[0], dbus.DBusException):
            raise result[0]
        return result[0]

    def connect_sink(self):
        scoped = self.selected_device is not None and self.device == self.selected_device
        manager = self.interface('/', OBJECT_MANAGER)
        self.record['stage'] = 'source-connecting'
        if scoped:
            endpoints = []
            for path, interfaces in self.call(manager.GetManagedObjects).items():
                endpoint = interfaces.get(ENDPOINT, {})
                if (endpoint.get('Device') != self.device or endpoint.get('UUID') != SINK or
                        endpoint.get('Codec') != 0):
                    continue
                try:
                    configuration = choose_sbc(bytes(endpoint['Capabilities']), self.capabilities)
                except (KeyError, FixtureError):
                    continue
                if configuration == self.capabilities:
                    endpoints.append(path)
            self.record['compatible_sink_endpoints'] = len(endpoints)
            if len(endpoints) == 1:
                self.record['source_selection'] = 'explicit-endpoint'
                self.call(self.interface(endpoints[0], ENDPOINT).SetConfiguration,
                          dbus.ObjectPath(PATH + '/endpoint'),
                          dbus.Dictionary({'Capabilities': dbus.ByteArray(self.capabilities)}, signature='sv'))
                self.record['stage'] = 'source-profile-connected'
                return

        self.record['source_selection'] = 'connect-profile'
        connect = self.interface(self.device, DEVICE).ConnectProfile
        try:
            self.call(connect, SINK)
        except dbus.DBusException as error:
            # Bonding can start BlueZ's own SDP browse. ConnectProfile
            # rejects an overlapping browse, then permits the request once
            # service resolution has completed.
            if error.get_dbus_name() != 'org.bluez.Error.InProgress':
                raise
            self.record['stage'] = 'source-sdp'
            self.wait(lambda: self.transport or self.devices[self.device].get('ServicesResolved'),
                      'remote-sdp', min(self.deadline, time.monotonic() + METHOD_SECONDS))
            if self.transport is None:
                self.record['stage'] = 'source-connecting'
                self.call(connect, SINK)
        self.record['stage'] = 'source-profile-connected'
        if scoped and self.transport is None:
            managed = self.call(manager.GetManagedObjects)
            if self.transport is None and any(
                    transport.get('Device') == self.device and transport.get('UUID') == SOURCE
                    for interfaces in managed.values() if (transport := interfaces.get(TRANSPORT))):
                raise FixtureError('source-endpoint-not-selected')

    def delay_source(self):
        delay = self.args.after_bond_seconds
        if not delay:
            return
        if time.monotonic() + delay >= self.deadline:
            raise FixtureError('source-delay-exceeds-deadline')
        self.record['stage'] = 'source-after-bond-delay'
        elapsed = False

        def ready():
            nonlocal elapsed
            elapsed = True
            self.loop.quit()
            return GLib.SOURCE_REMOVE

        timer = GLib.timeout_add(math.ceil(delay * 1000), ready)
        try:
            self.wait(lambda: elapsed or self.board_closed, 'source-after-bond-delay')
            if self.board_closed:
                raise FixtureError('source-disconnected-during-delay')
        finally:
            if GLib.MainContext.default().find_source_by_id(timer):
                GLib.source_remove(timer)
        self.record['after_bond_delay_elapsed'] = True

    def avdtp_exchange(self, channel, label, signal_id, parameters=b''):
        packet = bytes((label << 4, signal_id)) + parameters
        if self.hid_writable(channel, lambda: channel.send(packet), 'avdtp-command') != len(packet):
            raise FixtureError('avdtp-command-short-write')

        replies = []

        def read(unused, events):
            try:
                replies.append(channel.recv(256) if events & GLib.IO_IN else b'')
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except OSError:
                replies.append(b'')
            self.loop.quit()
            return GLib.SOURCE_REMOVE

        watch = GLib.io_add_watch(channel.fileno(), GLib.PRIORITY_DEFAULT,
                                  GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL, read)
        try:
            self.wait(lambda: bool(replies), 'avdtp-response', min(self.deadline, time.monotonic() + METHOD_SECONDS))
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        reply = replies[0]
        if reply[:2] != bytes((label << 4 | AVDTP_ACCEPT, signal_id)):
            raise FixtureError('avdtp-response')
        return reply[2:]

    def avdtp_supports_fixture(self, capabilities):
        transport = False
        codec = None
        while capabilities:
            if len(capabilities) < 2 or len(capabilities) < 2 + capabilities[1]:
                raise FixtureError('avdtp-capabilities')
            category, length = capabilities[:2]
            data, capabilities = capabilities[2:2 + length], capabilities[2 + length:]
            if category == AVDTP_MEDIA_TRANSPORT:
                if length or transport:
                    raise FixtureError('avdtp-capabilities')
                transport = True
            elif category == AVDTP_MEDIA_CODEC and length == 6 and data[:2] == b'\x00\x00':
                if codec is not None:
                    raise FixtureError('avdtp-capabilities')
                codec = data[2:]
        try:
            return transport and codec is not None and choose_sbc(codec, self.capabilities) == self.capabilities
        except FixtureError:
            return False

    def direct_avdtp_source(self):
        if self.selected_device is None or self.device != self.selected_device:
            raise FixtureError('avdtp-board-identity-required')
        properties = self.properties()
        if (properties.get('AddressType') != 'public' or not properties.get('Connected') or
                not self.bond_present(properties) or properties.get('Trusted', True)):
            raise FixtureError('avdtp-board-bond-changed')
        local = str(self.call(self.adapter_properties.Get, ADAPTER, 'Address'))
        remote = str(properties['Address'])
        self.record['source_selection'] = 'direct-avdtp'
        self.record['stage'] = 'avdtp-signaling'
        # The Classic socket helper checks the selected address, PSM and
        # negotiated encryption on each outbound BR/EDR channel.
        with self.open_hid_channel(local, remote, AVDTP_PSM) as signaling:
            endpoints = self.avdtp_exchange(signaling, 0, AVDTP_DISCOVER)
            if len(endpoints) % 2:
                raise FixtureError('avdtp-discovery')
            remote_sinks = [bytes((seid & 0xfc,)) for seid, kind in zip(endpoints[::2], endpoints[1::2])
                            if 1 <= seid >> 2 <= 0x3e and not seid & 3 and kind == 8]
            if len(remote_sinks) != 1:
                raise FixtureError('avdtp-sink-selection')
            sink, = remote_sinks
            caps = self.avdtp_exchange(signaling, 1, AVDTP_GET_CAPABILITIES, sink)
            if not self.avdtp_supports_fixture(caps):
                raise FixtureError('avdtp-sbc-fixture')
            self.record['avdtp_control_ready'] = True
            self.delay_source()
            self.record['stage'] = 'avdtp-configuration'
            # Local SEID 1, Media Transport, Audio/SBC Media Codec.
            config = sink + b'\x04\x01\x00\x07\x06\x00\x00' + self.capabilities
            if (self.avdtp_exchange(signaling, 2, AVDTP_SET_CONFIGURATION, config) or
                    self.avdtp_exchange(signaling, 3, AVDTP_OPEN, sink)):
                raise FixtureError('avdtp-response-length')
            self.record['sbc_configuration'] = self.capabilities.hex()
            self.record['stage'] = 'avdtp-media'
            with self.open_hid_channel(local, remote, AVDTP_PSM) as media:
                if self.avdtp_exchange(signaling, 4, AVDTP_START, sink):
                    raise FixtureError('avdtp-response-length')
                # Linux struct l2cap_options begins with omtu and imtu.
                write_mtu, read_mtu = struct.unpack('=HH', media.getsockopt(socket.SOL_L2CAP, L2CAP_OPTIONS, 4))
                self.transfer(media, read_mtu, write_mtu)
                self.wait(lambda: self.board_closed, 'board-disconnect')

    def run(self):
        self.prepare()
        self.record['stage'] = 'marker-registered' if self.args.direct_avdtp else 'endpoint-registered'
        if self.args.role in ('source', 'control'):
            self.wait(lambda: self.device is not None, 'board-connection')
            self.record['stage'] = 'board-bond'
            self.board_bonded = self.bond_present(self.properties())
            self.wait(lambda: self.board_bonded, 'board-bond')
            self.record['bonded'] = True
        if self.args.role == 'control':
            self.wait(lambda: self.record['play'] >= self.args.play, 'media-play')
            self.wait(lambda: self.board_closed, 'board-disconnect')
        elif self.args.direct_avdtp:
            self.direct_avdtp_source()
        else:
            if self.args.role == 'source':
                self.delay_source()
                self.connect_sink()
            self.wait(lambda: self.transport is not None and self.board_bonded, 'media-config')
            if self.args.role == 'sink':
                self.state = self.call(self.interface(self.transport, PROPERTIES).Get, TRANSPORT, 'State')
                self.wait(lambda: self.state == 'pending', 'media-start')
            transport = self.interface(self.transport, TRANSPORT)
            fd, read_mtu, write_mtu = self.acquire(transport)
            self.record['stage'] = 'media-acquired'
            try:
                with socket.socket(fileno=fd.take()) as sock:
                    self.transfer(sock, int(read_mtu), int(write_mtu))
                    if self.args.play:
                        self.wait(lambda: self.record['play'] >= self.args.play, 'media-play')
                    self.wait(lambda: self.board_closed, 'board-disconnect')
            finally:
                if self.transport and not self.board_closed:
                    self.call(transport.Release, cleanup=True)
        self.record['bonded'] = self.board_bonded
        self.record['stage'] = 'complete'

    def close(self):
        if self.bus is not None:
            for registered, method, suffix in (
                (self.endpoint_registered, 'UnregisterEndpoint', '/endpoint'),
                (self.player_registered, 'UnregisterPlayer', '/player'),
            ):
                if registered:
                    try:
                        self.call(getattr(self.media, method), dbus.ObjectPath(PATH + suffix), cleanup=True)
                    except (dbus.DBusException, FixtureError):
                        self.record['cleanup_errors'].append(method)
        super().close()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--role', choices=('source', 'sink', 'control'), required=True)
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--peer-file', type=Path)
    parser.add_argument('--identify-central-input', type=Path, help='identify the board through an inbound LE exchange')
    parser.add_argument('--replace-identified-fixture-bond', action='store_true')
    parser.add_argument('--inquiry-periods', type=int, default=8)
    parser.add_argument('--sbc', type=Path)
    parser.add_argument('--packets', type=int)
    parser.add_argument('--play', type=int, default=0)
    parser.add_argument('--digest')
    parser.add_argument('--seconds', type=float, default=60)
    parser.add_argument('--after-bond-seconds', type=float, default=0,
                        help='delay source profile setup after bonding with the identified board')
    parser.add_argument('--direct-avdtp', action='store_true',
                        help='stream directly over authenticated L2CAP to the identified board')
    parser.add_argument('--record', type=Path, required=True)
    args = parser.parse_args()
    if args.replace_identified_fixture_bond and not args.identify_central_input:
        parser.error('--replace-identified-fixture-bond requires --identify-central-input')
    if args.identify_central_input and args.peer_file:
        parser.error('use a single peer identity input')
    if (not math.isfinite(args.after_bond_seconds) or args.after_bond_seconds < 0 or
            (args.after_bond_seconds and (args.role != 'source' or not args.identify_central_input))):
        parser.error('--after-bond-seconds requires a nonnegative delay, --role source and --identify-central-input')
    if args.direct_avdtp and (args.role != 'source' or not args.identify_central_input or args.play):
        parser.error('--direct-avdtp is for the identified source-only fixture')
    if (args.seconds <= 0 or not 1 <= args.inquiry_periods <= 0x30 or args.play < 0 or
            args.role == 'source' and not args.sbc or
            args.role == 'sink' and (not args.packets or args.packets < 1) or
            args.role == 'control' and not args.play):
        parser.error('source requires SBC input, sink requires packets, and control requires plays')
    record = {'stage': 'initial', 'packets': 0, 'frames': 0, 'sbc_bytes': 0, 'channels': 0,
              'play': 0, 'pause': 0, 'stop': 0, 'bonded': False, 'cleanup_errors': []}
    peer = None
    try:
        peer = AudioPeer(args, record)
        for signum in (signal.SIGINT, signal.SIGTERM):
            signal_add(GLib.PRIORITY_DEFAULT, signum, peer.stop)
        if args.identify_central_input:
            peer.identify_inbound(args.identify_central_input, False, args.replace_identified_fixture_bond)
        peer.run()
    except FixtureError as error:
        record['error'] = str(error)
    except dbus.DBusException as error:
        record['error'] = error.get_dbus_name() or 'dbus'
    except (OSError, ValueError) as error:
        record['error'] = type(error).__name__
    finally:
        if peer:
            peer.close()
        publish_input(args.record, (json.dumps(record, sort_keys=True) + '\n').encode())
    return int(record['stage'] != 'complete' or bool(record['cleanup_errors']))


if __name__ == '__main__':
    raise SystemExit(main())
