#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Emulate a Classic hands-free unit with a deterministic tone input.

Without options it sends CVSD. --msbc FILE (tools/bluetooth_msbc_tone.py)
offers codec negotiation with mSBC and sends those frames over transparent
eSCO when the gateway selects it. --voice offers voice recognition and
starts two activations with AT+BVRA=1; the board ends the first (+BVRA: 0)
and the second by disconnecting."""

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
BT_VOICE_TRANSPARENT = 0x0003
# HFP 1.9 section 4.34.1 and Table 5.3: HF BRSF bits, the H2 header bytes, and
# one 60-byte mSBC transmit unit every 7.5 ms.
HF_VOICE, HF_CODECS = 8, 128
H2 = (0x08, 0x38, 0xc8, 0xf8)
MSBC_FRAME, MSBC_UNIT, MSBC_PERIOD_NS = 57, 60, 7500000
# The board captures 32 tone periods per activation: 64 ms at either rate.
CAPTURE_SECONDS = 32 / TONE_HZ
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
        self.codec = 1     # CVSD until the gateway selects another codec
        self.msbc = args.msbc.read_bytes() if getattr(args, 'msbc', None) else None
        self.voice = bool(getattr(args, 'voice', False))
        if self.msbc is not None and (not self.msbc or len(self.msbc) % (4 * MSBC_FRAME)):
            raise FixtureError('hfp-msbc-file')

    def line(self, channel, stage, deadline):
        # One complete non-empty line, from the buffer or the channel.
        while True:
            delimiter = self.lines.find(b'\n')
            if delimiter >= 0:
                line = bytes(self.lines[:delimiter]).strip()
                del self.lines[:delimiter + 1]
                if line:
                    return line
                continue
            if len(self.lines) >= 256:
                raise FixtureError('hfp-at-line')
            fragment = self.ready(channel, GLib.IO_IN, lambda: channel.recv(256), stage, deadline)
            if not fragment:
                raise FixtureError('hfp-at-eof')
            self.lines.extend(fragment)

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

    def line_until_bvra_off(self, channel):
        deadline = min(self.deadline, time.monotonic() + METHOD_SECONDS)
        line = self.line(channel, 'hfp-bvra-read', deadline)
        if line != b'+BVRA: 0':
            raise FixtureError('hfp-bvra-off')
        self.record['bvra_off'] += 1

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

    def await_audio(self, channel, listen):
        # The gateway selects a codec (+BCS) before it opens the audio, once per
        # selection; answer it, then take the synchronous request. Without codec
        # negotiation there is no selection.
        if self.msbc is None:
            return self.open_audio(listen)
        deadline = min(self.deadline, time.monotonic() + 4 * METHOD_SECONDS)
        while True:
            if self.lines.find(b'\n') < 0:
                ready = []

                def readable(source):
                    def mark(fd, events):
                        del fd, events
                        ready.append(source)
                        self.loop.quit()
                        return GLib.SOURCE_REMOVE
                    return GLib.io_add_watch(source.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_IN | RX_END, mark)

                watches = [readable(channel), readable(listen)]
                try:
                    self.wait(lambda: bool(ready), 'hfp-audio-request', deadline)
                finally:
                    for watch in watches:
                        if GLib.MainContext.default().find_source_by_id(watch):
                            GLib.source_remove(watch)
                if ready[0] is listen:
                    return self.open_audio(listen)
            line = self.line(channel, 'hfp-codec-read', deadline)
            if not line.startswith(b'+BCS: '):
                raise FixtureError('hfp-unexpected-line')
            codec = int(line[6:])
            if codec not in (1, 2) or (codec == 2 and self.msbc is None):
                raise FixtureError('hfp-codec')
            self.codec = codec
            self.record['codec_selections'].append(codec)
            self.at(channel, b'AT+BCS=%d' % codec, None)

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
            # mSBC needs the transparent air mode on this deferred socket before
            # the accept; the kernel refuses it when the adapter cannot carry it.
            if self.codec == 2:
                connection.setsockopt(SOL_BLUETOOTH, BT_VOICE, struct.pack('=H', BT_VOICE_TRANSPARENT))
            voice, = struct.unpack('=H', connection.getsockopt(SOL_BLUETOOTH, BT_VOICE, 2))
            if voice != (BT_VOICE_TRANSPARENT if self.codec == 2 else BT_VOICE_CVSD_16BIT):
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

    def transmit(self, connection, mtu, channel):
        # CVSD: each write carries one 3 ms interval of signed 16-bit samples
        # (SCO_OPTIONS reports a transport capacity). mSBC: each 7.5 ms one
        # 60-byte H2 unit, in writes no larger than the capacity. The control
        # channel is read meanwhile for the gateway's +BVRA: 0.
        wide = self.codec == 2
        if not wide and mtu < PCM_PACKET_BYTES:
            raise FixtureError('hfp-sco-mtu')
        stream = {'codec': self.codec, 'mtu': mtu, 'sent_bytes': 0, 'units': 0, 'samples': 0,
                  'rx_packets': 0, 'rx_bytes': 0, 'rx_status': {}}
        self.record['streams'].append(stream)
        self.record.update(pcm_packet_bytes=MSBC_UNIT if wide else PCM_PACKET_BYTES)
        period_ns = MSBC_PERIOD_NS if wide else CVSD_PACKET_MS * 1000000
        due = time.monotonic_ns()
        timer = None
        terminal = []
        ended = (ECONNRESET, ENOTCONN, EPIPE)
        frames = len(self.msbc) // MSBC_FRAME if wide else 0

        def stop(error):
            terminal.append(error)
            self.loop.quit()
            return GLib.SOURCE_REMOVE

        def unit():
            index = stream['units']
            frame = self.msbc[(index % frames) * MSBC_FRAME:(index % frames + 1) * MSBC_FRAME]
            return bytes((1, H2[index % 4])) + frame + b'\0'

        def send():
            nonlocal due, timer
            timer = None
            try:
                if wide:
                    data = unit()
                    for offset in range(0, len(data), mtu):
                        piece = data[offset:offset + mtu]
                        if connection.send(piece) != len(piece):
                            return stop(FixtureError('hfp-sco-short-write'))
                    stream['units'] += 1
                    stream['samples'] += 120
                    stream['sent_bytes'] += len(data)
                else:
                    position = self.record['pcm_samples']
                    packet = struct.pack(f'<{PCM_PACKET_SAMPLES}h',
                                         *(TONE[(position + i) % PERIOD] for i in range(PCM_PACKET_SAMPLES)))
                    if connection.send(packet) != len(packet):
                        return stop(FixtureError('hfp-sco-short-write'))
                    self.record['pcm_samples'] += PCM_PACKET_SAMPLES
                    self.record['pcm_packets'] += 1
                    self.record['pcm_bytes'] += len(packet)
                    stream['samples'] += PCM_PACKET_SAMPLES
                    stream['sent_bytes'] += len(packet)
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
                stream['rx_packets'] += 1
                stream['rx_bytes'] += len(packet)
                for level, kind, data in cmsgs:
                    if level == SOL_BLUETOOTH and kind == BT_SCM_PKT_STATUS and len(data) == 1:
                        key = str(data[0])
                        stream['rx_status'][key] = stream['rx_status'].get(key, 0) + 1
            except BlockingIOError:
                pass
            except OSError as error:
                return stop(None if error.errno in ended else error)
            return GLib.SOURCE_CONTINUE

        def control(fd, events):
            del fd
            try:
                if not events & GLib.IO_IN:
                    return GLib.SOURCE_REMOVE
                fragment = channel.recv(256)
            except BlockingIOError:
                return GLib.SOURCE_CONTINUE
            except OSError:
                return GLib.SOURCE_REMOVE
            if not fragment:
                return GLib.SOURCE_REMOVE
            self.lines.extend(fragment)
            while (delimiter := self.lines.find(b'\n')) >= 0:
                line = bytes(self.lines[:delimiter]).strip()
                del self.lines[:delimiter + 1]
                if line == b'+BVRA: 0':
                    self.record['bvra_off'] += 1
                elif line:
                    self.record['unexpected_lines'] += 1
            return GLib.SOURCE_CONTINUE

        watch = GLib.io_add_watch(connection.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_IN | RX_END, read)
        lines = GLib.io_add_watch(channel.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_IN | RX_END, control)
        try:
            send()
            audio_end = time.monotonic() + CAPTURE_SECONDS + 2 * METHOD_SECONDS
            self.wait(lambda: bool(terminal), 'hfp-sco-close', min(self.deadline, audio_end))
        finally:
            if timer is not None:
                GLib.source_remove(timer)
            for source in (watch, lines):
                if GLib.MainContext.default().find_source_by_id(source):
                    GLib.source_remove(source)
        if terminal[0]:
            raise terminal[0]
        if stream['samples'] < CAPTURE_SECONDS * (16000 if wide else SAMPLE_RATE):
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
        # The gateway's hfp_features (apps/bluetooth-check/classic_hfp.c): wideband with --msbc, voice with --voice.
        gateway = (1 if self.msbc is not None else 0) | (2 if self.voice else 0)
        publish_input(self.args.input, self.fixture_uuid.bytes[::-1] + bytes([self.args.inquiry_periods, server, gateway]))
        self.wait(lambda: profile.channel is not None, 'hfp-rfcomm')
        if not self.bond_present(self.properties()):
            raise FixtureError('hfp-bond')
        self.record['bonded'] = True
        self.record['stage'] = 'rfcomm'
        channel = profile.channel
        features = (HF_VOICE if self.voice else 0) | (HF_CODECS if self.msbc is not None else 0)

        def brsf(line):
            if not line.startswith(b'+BRSF: '):
                return False
            self.record['ag_features'] = int(line[7:])
            return True
        self.at(channel, b'AT+BRSF=%d' % features, brsf)
        if features & HF_CODECS and self.record['ag_features'] & 512:
            self.at(channel, b'AT+BAC=1,2', None)
        self.at(channel, b'AT+CIND=?', lambda line: line.startswith(b'+CIND: ') and b'"call"' in line)
        self.at(channel, b'AT+CIND?', lambda line: line == b'+CIND: 0,0,0,0,0,0,0')
        with self.listen_sco() as listen:
            self.at(channel, b'AT+CMER=3,0,0,1', None)
            self.record['stage'] = 'service-level'
            for activation in range(2 if self.voice else 1):
                if self.voice:
                    if not self.record['ag_features'] & 4:
                        raise FixtureError('hfp-ag-voice')
                    self.at(channel, b'AT+BVRA=1', None)
                    self.record['activations'] += 1
                audio, mtu = self.await_audio(channel, listen)
                with audio:
                    self.record['stage'] = 'synchronous'
                    self.transmit(audio, mtu, channel)
                # The board ends the first activation with +BVRA: 0 and the last
                # by disconnecting.
                if activation == 0 and self.voice and self.record['bvra_off'] != 1:
                    self.line_until_bvra_off(channel)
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
    parser.add_argument('--msbc', type=Path, help='mSBC tone frames from tools/bluetooth_msbc_tone.py: offer wideband speech')
    parser.add_argument('--voice', action='store_true', help='offer voice recognition and start two activations')
    args = parser.parse_args()
    if args.replace_identified_fixture_bond and not args.identify_central_input:
        parser.error('--replace-identified-fixture-bond requires --identify-central-input')
    if args.seconds <= 0 or not 1 <= args.inquiry_periods <= 0x30:
        parser.error('a positive deadline and 1 to 48 inquiry periods are required')
    record = {'stage': 'initial', 'bonded': False, 'channels': 0, 'at_responses': 0,
              'pcm_packets': 0, 'pcm_samples': 0, 'pcm_bytes': 0, 'cleanup_errors': [], 'ag_features': None,
              'codec_selections': [], 'activations': 0, 'bvra_off': 0, 'unexpected_lines': 0, 'streams': []}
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
