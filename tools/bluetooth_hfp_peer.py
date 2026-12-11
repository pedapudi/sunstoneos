#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Emulate a Classic hands-free unit with a deterministic CVSD input."""

import argparse
from errno import ECONNRESET, ENOPROTOOPT, ENOTCONN, EPIPE
import json
import math
from pathlib import Path
import signal
import socket
import struct
import time
import uuid

import dbus

from bluetooth_central import METHOD_SECONDS
from bluetooth_classic_peer import ClassicPeer
from bluetooth_hid_peer import ADAPTER, FixtureError, publish_input
from bluetooth_peer import GLib, signal_add

SAMPLE_RATE, TONE_HZ = 8000, 500
PERIOD = SAMPLE_RATE // TONE_HZ
TONE = tuple(round(8192 * math.sin(2 * math.pi * i / PERIOD)) for i in range(PERIOD))
CAPTURE_SAMPLES = 32 * PERIOD
# Core 5.4 Vol. 4 Part B §2.1.1 Table 2.1 uses a 3 ms HCI
# packet interval for one 8 kHz, 16-bit voice channel.
CVSD_PACKET_MS = 3
PCM_PACKET_SAMPLES = SAMPLE_RATE * CVSD_PACKET_MS // 1000
PCM_PACKET_BYTES = PCM_PACKET_SAMPLES * 2
HCI_SCO_MAX_PAYLOAD = 255
# Linux include/net/bluetooth/{bluetooth,sco}.h. The SCO socket defaults
# to HCI CVSD signed 16-bit PCM in net/bluetooth/sco.c.
SOL_BLUETOOTH, BT_DEFER_SETUP, SOL_SCO, SCO_OPTIONS = 274, 7, 17, 1
BT_VOICE, BT_VOICE_CVSD_16BIT, BT_PKT_STATUS, BT_SCM_PKT_STATUS = 11, 0x0060, 16, 3
RX_END = GLib.IO_HUP | GLib.IO_ERR | GLib.IO_NVAL


def service_record(service, channel):
    # HFP 1.9 section 6.3. The standard HF class matches the board's SDP
    # query. BlueZ uses the private UUID to authorize the RFCOMM service.
    return (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<record><attribute id="0x0001"><sequence>'
        f'<uuid value="{service}"/><uuid value="0x111e"/><uuid value="0x1203"/>'
        '</sequence></attribute><attribute id="0x0004"><sequence>'
        '<sequence><uuid value="0x0100"/></sequence>'
        f'<sequence><uuid value="0x0003"/><uint8 value="0x{channel:02x}"/></sequence>'
        '</sequence></attribute><attribute id="0x0005"><sequence>'
        '<uuid value="0x1002"/></sequence></attribute><attribute id="0x0009"><sequence>'
        '<sequence><uuid value="0x111e"/><uint16 value="0x0109"/></sequence>'
        '</sequence></attribute><attribute id="0x0311"><uint16 value="0x0000"/></attribute></record>'
    )


class HandsFreePeer(ClassicPeer):
    def __init__(self, args, record):
        super().__init__(args, record)
        self.lines = bytearray()

    def ready(self, sock, readiness, operation, stage, deadline=None):
        done = []

        def advance(fd, events):
            del fd
            try:
                if not events & readiness:
                    raise FixtureError(stage + '-closed')
                result = operation()
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except (OSError, FixtureError) as error:
                result = error
            done.append(result)
            self.loop.quit()
            return GLib.SOURCE_REMOVE

        watch = GLib.io_add_watch(sock.fileno(), GLib.PRIORITY_DEFAULT, readiness | RX_END, advance)
        try:
            self.wait(lambda: bool(done), stage, deadline)
        finally:
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        if isinstance(done[0], Exception):
            raise done[0]
        return done[0]

    def at(self, channel, command, expected):
        # The board uses its HCI command timeout for one AT response.
        deadline = min(self.deadline, time.monotonic() + METHOD_SECONDS)
        request = command + b'\r'
        if self.ready(channel, GLib.IO_OUT, lambda: channel.send(request), 'hfp-at-write', deadline) != len(request):
            raise FixtureError('hfp-at-short-write')
        while True:
            delimiter = self.lines.find(b'\n')
            if delimiter < 0:
                if len(self.lines) >= 256:
                    raise FixtureError('hfp-at-line')
                fragment = self.ready(channel, GLib.IO_IN, lambda: channel.recv(256), 'hfp-at-read', deadline)
                if not fragment:
                    raise FixtureError('hfp-at-eof')
                self.lines.extend(fragment)
                continue
            line = bytes(self.lines[:delimiter]).strip()
            del self.lines[:delimiter + 1]
            if not line:
                continue
            if line == b'OK':
                if expected is not None:
                    raise FixtureError('hfp-at-missing-response')
                self.record['at_responses'] += 1
                return
            if expected is None or not expected(line):
                raise FixtureError('hfp-at-response')
            expected = None

    def available_rfcomm_channel(self):
        # Linux assigns a free server channel when it listens on channel zero.
        # BlueZ binds it again when registering the matching SDP record.
        address = self.call(self.adapter_properties.Get, ADAPTER, 'Address')
        with socket.socket(socket.AF_BLUETOOTH, socket.SOCK_STREAM, socket.BTPROTO_RFCOMM) as probe:
            probe.bind((str(address), 0))
            probe.listen(1)
            _, channel = probe.getsockname()
        if not 1 <= channel <= 30:
            raise FixtureError('hfp-rfcomm-channel')
        return channel

    def listen_sco(self):
        listen = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_SCO)
        try:
            address = self.call(self.adapter_properties.Get, ADAPTER, 'Address')
            listen.bind(str(address))
            listen.setsockopt(SOL_BLUETOOTH, BT_DEFER_SETUP, 1)
            listen.listen(1)
            listen.setblocking(False)
        except BaseException:
            listen.close()
            raise
        return listen

    def open_audio(self, listen):
        # A deferred socket must match the already authenticated RFCOMM peer
        # before the first recv accepts the synchronous link.
        remote = self.properties()['Address']
        while True:
            connection, address = self.ready(listen, GLib.IO_IN, listen.accept, 'hfp-sco-request')
            if str(address).upper() == str(remote).upper():
                break
            connection.close()
        try:
            connection.setblocking(False)
            voice, = struct.unpack('=H', connection.getsockopt(SOL_BLUETOOTH, BT_VOICE, 2))
            if voice != BT_VOICE_CVSD_16BIT:
                raise FixtureError('hfp-sco-voice-setting')
            try:
                connection.setsockopt(SOL_BLUETOOTH, BT_PKT_STATUS, 1)
            except OSError as error:
                if error.errno != ENOPROTOOPT:
                    raise
            if connection.recv(1):
                raise FixtureError('hfp-sco-defer')
            self.ready(connection, GLib.IO_OUT, lambda: None, 'hfp-sco-connected')
            mtu, = struct.unpack('=H', connection.getsockopt(SOL_SCO, SCO_OPTIONS, 2))
            return connection, mtu
        except BaseException:
            connection.close()
            raise

    def transmit(self, connection, mtu):
        # SCO_OPTIONS reports a transport capacity. Each write carries one
        # 3 ms interval of signed 16-bit samples.
        if mtu < PCM_PACKET_BYTES:
            raise FixtureError('hfp-sco-mtu')
        self.record.update(pcm_bytes=0, sco_rx_packets=0, sco_rx_bytes=0,
                           sco_rx_status={}, pcm_packet_bytes=PCM_PACKET_BYTES)
        period_ns = CVSD_PACKET_MS * 1000000
        due = time.monotonic_ns()
        timer = None
        terminal = []
        ended = (ECONNRESET, ENOTCONN, EPIPE)

        def stop(error):
            terminal.append(error)
            self.loop.quit()
            return GLib.SOURCE_REMOVE

        def send():
            nonlocal due, timer
            timer = None
            position = self.record['pcm_samples']
            packet = struct.pack(f'<{PCM_PACKET_SAMPLES}h',
                                 *(TONE[(position + i) % PERIOD] for i in range(PCM_PACKET_SAMPLES)))
            try:
                if connection.send(packet) != len(packet):
                    return stop(FixtureError('hfp-sco-short-write'))
                self.record['pcm_samples'] += PCM_PACKET_SAMPLES
                self.record['pcm_packets'] += 1
                self.record['pcm_bytes'] += len(packet)
            except BlockingIOError:
                pass
            except OSError as error:
                return stop(None if error.errno in ended else error)
            now = time.monotonic_ns()
            due = max(due + period_ns, now)
            timer = GLib.timeout_add((due - now + 999999) // 1000000, send)
            return GLib.SOURCE_REMOVE

        def read(fd, events):
            del fd
            try:
                if not events & GLib.IO_IN:
                    return stop(None)
                packet, cmsgs, _, _ = connection.recvmsg(HCI_SCO_MAX_PAYLOAD, socket.CMSG_SPACE(1))
                if not packet:
                    return stop(None)
                self.record['sco_rx_packets'] += 1
                self.record['sco_rx_bytes'] += len(packet)
                for level, kind, data in cmsgs:
                    if level == SOL_BLUETOOTH and kind == BT_SCM_PKT_STATUS and len(data) == 1:
                        status = self.record['sco_rx_status']
                        key = str(data[0])
                        status[key] = status.get(key, 0) + 1
            except BlockingIOError:
                pass
            except OSError as error:
                return stop(None if error.errno in ended else error)
            return GLib.SOURCE_CONTINUE

        watch = GLib.io_add_watch(connection.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_IN | RX_END, read)
        try:
            send()
            audio_end = time.monotonic() + CAPTURE_SAMPLES / SAMPLE_RATE + METHOD_SECONDS
            self.wait(lambda: bool(terminal), 'hfp-sco-close', min(self.deadline, audio_end))
        finally:
            if timer is not None:
                GLib.source_remove(timer)
            if GLib.MainContext.default().find_source_by_id(watch):
                GLib.source_remove(watch)
        if terminal[0]:
            raise terminal[0]
        if self.record['pcm_samples'] < CAPTURE_SAMPLES:
            raise FixtureError('hfp-sco-incomplete')

    def run(self):
        self.setup()
        service = uuid.uuid4()
        server = self.available_rfcomm_channel()
        profile = self.register('hands_free', service, Channel=dbus.UInt16(server),
                                ServiceRecord=service_record(service, server))
        # RegisterProfile can succeed even when the server bind failed.
        if str(service) not in self.call(self.adapter_properties.Get, ADAPTER, 'UUIDs'):
            raise FixtureError('hfp-service-not-registered')
        self.register_marker()
        self.require_marker()
        self.enable('Discoverable')
        self.record['stage'] = 'registered'
        publish_input(self.args.input, self.fixture_uuid.bytes[::-1] + bytes([self.args.inquiry_periods, server]))
        self.wait(lambda: profile.channel is not None, 'hfp-rfcomm')
        if not self.bond_present(self.properties()):
            raise FixtureError('hfp-bond')
        self.record['bonded'] = True
        self.record['stage'] = 'rfcomm'
        channel = profile.channel
        self.at(channel, b'AT+BRSF=0', lambda line: line == b'+BRSF: 0')
        self.at(channel, b'AT+CIND=?', lambda line: line.startswith(b'+CIND: ') and b'"call"' in line)
        self.at(channel, b'AT+CIND?', lambda line: line == b'+CIND: 0,0,0,0,0,0,0')
        with self.listen_sco() as listen:
            self.at(channel, b'AT+CMER=3,0,0,1', None)
            self.record['stage'] = 'service-level'
            audio, mtu = self.open_audio(listen)
            with audio:
                self.record['stage'] = 'synchronous'
                self.transmit(audio, mtu)
        self.wait(lambda: profile.channel is None, 'hfp-rfcomm-close')
        self.record['stage'] = 'complete'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--record', type=Path, required=True)
    parser.add_argument('--seconds', type=float, default=180)
    parser.add_argument('--inquiry-periods', type=int, default=8)
    parser.add_argument('--identify-central-input', type=Path, help='identify the board through an inbound LE exchange')
    parser.add_argument('--replace-identified-fixture-bond', action='store_true')
    args = parser.parse_args()
    if args.replace_identified_fixture_bond and not args.identify_central_input:
        parser.error('--replace-identified-fixture-bond requires --identify-central-input')
    if args.seconds <= 0 or not 1 <= args.inquiry_periods <= 0x30:
        parser.error('a positive deadline and 1 to 48 inquiry periods are required')
    record = {'stage': 'initial', 'bonded': False, 'channels': 0, 'at_responses': 0,
              'pcm_packets': 0, 'pcm_samples': 0, 'cleanup_errors': []}
    peer = HandsFreePeer(args, record)
    for signum in (signal.SIGINT, signal.SIGTERM):
        signal_add(GLib.PRIORITY_DEFAULT, signum, peer.stop)
    try:
        if args.identify_central_input:
            peer.identify_inbound(args.identify_central_input, False, args.replace_identified_fixture_bond)
        peer.run()
    except FixtureError as error:
        record['error'] = str(error)
    except dbus.DBusException as error:
        record['error'] = error.get_dbus_name() or 'dbus'
    except OSError as error:
        record['error'] = type(error).__name__
        record['errno'] = error.errno
    finally:
        peer.close()
        publish_input(args.record, (json.dumps(record, sort_keys=True) + '\n').encode())
    return int(record['stage'] != 'complete' or bool(record['cleanup_errors']))


if __name__ == '__main__':
    raise SystemExit(main())
