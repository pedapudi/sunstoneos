#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Emulate a Classic hands-free unit with a deterministic tone input.

Without options it sends CVSD. --msbc FILE (tools/bluetooth_msbc_tone.py)
offers codec negotiation with mSBC and sends those frames over transparent
eSCO when the gateway selects it. --voice offers voice recognition and
starts two activations with AT+BVRA=1; the board ends the first (+BVRA: 0)
and the second by disconnecting. --activations 0 starts one activation after
another, as a person pressing the headset's button again, until the board
disconnects; --segment-seconds is how long the board may hold each.

--reconnect ends the connection three times, each after the board's capture,
and checks that the gateway gets the hands-free unit back: (a) the radio goes
off for a few seconds; (b) it stays off past the gateway's first failed pages;
(c) the unit releases the connection, which the gateway does not page after,
and connects to the gateway itself. After (a) and (b) the gateway pages a
silent loss (0x08) back; when the controller ended the link as it shut down
(0x15), the unit connects itself, as a headset that comes back does. The
board disconnects after the fourth capture.

--another plays two headsets: when the board has released the first after its
capture, the peer forgets the board, so that the board finds and pairs it as a
headset it has never seen."""

import argparse
import fcntl
import os
from errno import EAGAIN, ECONNRESET, EINPROGRESS, ENOPROTOOPT, ENOTCONN, EPIPE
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
from bluetooth_classic_peer import BT_SECURITY_MEDIUM, ClassicPeer
from bluetooth_hid_peer import ADAPTER, DEVICE, FixtureError, publish_input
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
# Between one activation's end and the next press, with --activations 0.
ACTIVATION_PAUSE_SECONDS = 0.5
# Linux include/uapi/linux/rfkill.h: struct rfkill_event and its codes.
RFKILL_EVENT = struct.Struct('=IBBBB')
RFKILL_TYPE_BLUETOOTH, RFKILL_OP_CHANGE = 2, 2
# The board keeps the controller defaults of Core 5.4 Vol 4 Part E sections
# 6.21 and 6.6: it notices a lost link after 20 s and gives up a page after
# 5.12 s. Its first backoff step is 1 s and its longest 64 s (BlueZ
# plugins/policy.c, cited in apps/os/bluetooth-classic.c). One reconnection
# fits within their sum plus a few method timeouts for teardown, security and
# the service level.
SUPERVISION_SECONDS, PAGE_SECONDS, FIRST_BACKOFF_SECONDS, BACKOFF_SECONDS = 20, 5.12, 1, 64
RECONNECT_SECONDS = SUPERVISION_SECONDS + BACKOFF_SECONDS + PAGE_SECONDS + 6 * METHOD_SECONDS
# Each outage starts once the board has had more than its capture: the peer
# sends this much audio. In (a) the radio then stays off long enough for its
# controller to stop answering. In (b) it stays off (unreachable) until the
# gateway has noticed the loss and its first pages (1, 2 and 4 s after its
# failures, each up to a page timeout) have failed. In (c) the peer waits
# this long before it connects, to see that the gateway does not page.
AUDIO_HOLD_SECONDS, OFF_SECONDS, UNREACHABLE_SECONDS, RELEASED_SECONDS = 1, 3, 45, 10
RECONNECTS = ('link-loss', 'unreachable', 'incoming')
ANOTHER = 0x80  # apps/bluetooth-check/classic_hfp.c
# The unit's own connection starts with a page, which can miss; like a
# headset, it pages again. Each attempt ends by the controller's page timeout.
# Board run 1797207260420015337-ada2d2a5 gave one attempt a method timeout,
# less than the page timeout, and it failed. The record keeps the failures.
PAGE_ATTEMPTS = 3
# Core 5.4 Vol 3 Part B sections 4.7 and 4.8: ServiceSearchAttributeRequest
# and its response, the HFP AG class (Assigned Numbers), the protocol
# descriptor list (0x0004) and the RFCOMM UUID followed by its uint8 channel.
SDP_PSM, SDP_SEARCH_ATTRIBUTE, SDP_SEARCH_ATTRIBUTE_RESPONSE = 1, 0x06, 0x07
SDP_AG_QUERY = bytes((0x35, 3, 0x19, 0x11, 0x1f, 0x04, 0x00, 0x35, 3, 0x09, 0x00, 0x04, 0))
SDP_RFCOMM_CHANNEL = bytes((0x19, 0x00, 0x03, 0x08))


# The host has one Bluetooth adapter. Two peers at once share its profiles,
# inquiry marker and power, and void each other's runs, so each peer holds
# this lock for its whole life. A caller that already holds it (a run script
# covering several stages) passes its descriptor in PEER_LOCK_FD.
PEER_LOCK = Path.home() / '.cache/sunstoneos/locks/bluetooth-peer.lock'
PEER_LOCK_FD = 'SUNSTONE_BLUETOOTH_PEER_LOCK_FD'


def hold_peer_lock():
    """Wait for the host's peer lock; the kernel releases it when the process exits."""
    PEER_LOCK.parent.mkdir(parents=True, exist_ok=True)
    handle = open(PEER_LOCK, 'a')
    inherited = os.environ.get(PEER_LOCK_FD)
    if inherited is not None:
        fd = int(inherited)
        own, given = os.fstat(handle.fileno()), os.fstat(fd)
        if (own.st_dev, own.st_ino) != (given.st_dev, given.st_ino):
            raise SystemExit(f'{PEER_LOCK_FD} does not name {PEER_LOCK}')
        handle.close()
        # The caller's open file already holds the lock, so this returns at once.
        fcntl.flock(fd, fcntl.LOCK_EX)
        return fd
    fcntl.flock(handle.fileno(), fcntl.LOCK_EX)
    return handle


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
        self.activations = getattr(args, 'activations', 2)
        self.segment_seconds = getattr(args, 'segment_seconds', CAPTURE_SECONDS)
        self.reconnect = bool(getattr(args, 'reconnect', False))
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

    def transmit(self, connection, mtu, channel, hold=False):
        # CVSD: each write carries one 3 ms interval of signed 16-bit samples
        # (SCO_OPTIONS reports a transport capacity). mSBC: each 7.5 ms one
        # 60-byte H2 unit, in writes no larger than the capacity. The control
        # channel is read meanwhile for the gateway's +BVRA: 0. With hold, the
        # audio stays open after the capture time for the caller to end.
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
            if hold:
                audio_end = time.monotonic() + CAPTURE_SECONDS + AUDIO_HOLD_SECONDS
                self.wait(lambda: bool(terminal) or time.monotonic() >= audio_end, 'hfp-sco-hold',
                          min(self.deadline, audio_end + 1))
                if not terminal:
                    terminal.append(None)
            else:
                audio_end = time.monotonic() + self.segment_seconds + 2 * METHOD_SECONDS
                self.wait(lambda: bool(terminal), 'hfp-sco-close', min(self.deadline, audio_end))
        finally:
            if timer is not None:
                GLib.source_remove(timer)
            for source in (watch, lines):
                if GLib.MainContext.default().find_source_by_id(source):
                    GLib.source_remove(source)
        if terminal[0]:
            raise terminal[0]
        if stream['samples'] < CAPTURE_SECONDS * (16000 if wide else SAMPLE_RATE) and not self.ending():
            raise FixtureError('hfp-sco-incomplete')

    def ending(self):
        # With repeated activations the board's disconnect may cut the last audio short.
        return self.voice and not self.activations

    def repeat(self, activation, profile):
        """Whether to start activation ACTIVATION: two with --voice, one without, or with --activations 0 until the
        board disconnects."""
        if not self.voice:
            return activation == 0
        if self.activations:
            return activation < self.activations
        return profile.channel is not None

    def closed_by_board(self, activation, profile):
        """With --activations 0, a failed step after the first activation is the board's disconnect when the profile
        channel closes within one method interval."""
        if self.activations or not self.voice or not activation:
            return False
        try:
            self.wait(lambda: profile.channel is None, 'hfp-board-close', time.monotonic() + METHOD_SECONDS)
        except FixtureError:
            return False
        return True

    def pause_unless_closed(self, seconds, profile):
        end = time.monotonic() + seconds
        self.wait(lambda: profile.channel is None or time.monotonic() >= end, 'hfp-pause', end + 1)

    def summarize(self):
        """Fold all but the last stream into totals, so that a long run's record stays small."""
        streams = self.record['streams']
        if len(streams) < 2:
            return
        total = self.record.setdefault('stream_totals', {'count': 0, 'units': 0, 'samples': 0, 'sent_bytes': 0,
                                                          'rx_packets': 0, 'rx_bytes': 0, 'rx_status': {}})
        for stream in streams[:-1]:
            total['count'] += 1
            for key in ('units', 'samples', 'sent_bytes', 'rx_packets', 'rx_bytes'):
                total[key] += stream[key]
            for key, count in stream['rx_status'].items():
                total['rx_status'][key] = total['rx_status'].get(key, 0) + count
        del streams[:-1]

    def activations_until_end(self, channel, listen):
        # Activations on one connection: two with --voice, one without, or with --activations 0 one after
        # another until the board disconnects.
        profile = self.profile
        activation = 0
        while self.repeat(activation, profile):
            if self.voice:
                if not self.record['ag_features'] & 4:
                    raise FixtureError('hfp-ag-voice')
                if activation and not self.activations:
                    # A person's press after the last answer: not at once.
                    self.pause_unless_closed(ACTIVATION_PAUSE_SECONDS, profile)
                    if profile.channel is None:
                        break
                try:
                    self.at(channel, b'AT+BVRA=1', None)
                except (FixtureError, OSError):
                    if not self.closed_by_board(activation, profile):
                        raise
                    break
                self.record['activations'] += 1
            try:
                audio, mtu = self.await_audio(channel, listen)
            except (FixtureError, OSError):
                if not self.closed_by_board(activation, profile):
                    raise
                break
            with audio:
                self.record['stage'] = 'synchronous'
                self.transmit(audio, mtu, channel)
            if not self.activations:
                self.summarize()  # a long run of repeated activations keeps its record small
            activation += 1
            # The board ends each activation but the last with +BVRA: 0 and
            # the last by disconnecting.
            if self.voice and self.record['bvra_off'] < activation and self.repeat(activation, profile):
                try:
                    self.line_until_bvra_off(channel)
                except (FixtureError, OSError):
                    if not self.closed_by_board(activation, profile):
                        raise
                    break

    def service_level(self, channel):
        # HFP 1.9 section 4.2.1: the HF starts the service level connection
        # on every RFCOMM connection, whichever side opened it.
        self.lines.clear()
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

    def connection(self, channel, outage=None):
        # One service level connection and its captures. With an outage the
        # peer ends the connection while the audio still runs and returns
        # the next connection's channel.
        self.service_level(channel)
        with self.listen_sco() as listen:
            self.at(channel, b'AT+CMER=3,0,0,1', None)
            self.record['stage'] = 'service-level'
            if outage is None:
                self.activations_until_end(channel, listen)
                return None
            for activation in range(2 if self.voice else 1):
                if self.voice:
                    if not self.record['ag_features'] & 4:
                        raise FixtureError('hfp-ag-voice')
                    self.at(channel, b'AT+BVRA=1', None)
                    self.record['activations'] += 1
                audio, mtu = self.await_audio(channel, listen)
                with audio:
                    self.record['stage'] = 'synchronous'
                    self.transmit(audio, mtu, channel, hold=outage is not None)
                    if outage is not None:
                        return outage()
                # The board ends the first activation with +BVRA: 0 and the last
                # by disconnecting.
                if activation == 0 and self.voice and self.record['bvra_off'] != 1:
                    self.line_until_bvra_off(channel)
        return None

    def pause(self, seconds):
        end = time.monotonic() + seconds
        self.wait(lambda: time.monotonic() >= end, 'hfp-pause', min(self.deadline, end + 1))

    def rfkill(self, blocked):
        # Soft-block only this adapter's switch; the kernel closes the device
        # without disconnecting its links (net/bluetooth/hci_core.c
        # hci_rfkill_set_block), though the controller may end them as it
        # shuts down (lose_link), and its controller is reset at power-on.
        name = str(self.adapter).rsplit('/', 1)[-1]
        switches = list(Path('/sys/class/bluetooth', name).glob('rfkill*'))
        if len(switches) != 1:
            raise FixtureError('hfp-rfkill-switch')
        index = int((switches[0] / 'index').read_text())
        with open('/dev/rfkill', 'wb', buffering=0) as control:
            control.write(RFKILL_EVENT.pack(index, RFKILL_TYPE_BLUETOOTH, RFKILL_OP_CHANGE, int(blocked), 0))

    def power_on(self):
        deadline = min(self.deadline, time.monotonic() + 2 * METHOD_SECONDS)
        while not self.call(self.adapter_properties.Get, ADAPTER, 'Powered'):
            if time.monotonic() >= deadline:
                raise FixtureError('hfp-power-on')
            try:
                self.call(self.adapter_properties.Set, ADAPTER, 'Powered', dbus.Boolean(True, variant_level=1))
            except dbus.DBusException as error:
                if error.get_dbus_name() not in ('org.bluez.Error.Busy', 'org.bluez.Error.InProgress',
                                                 'org.bluez.Error.Blocked', 'org.bluez.Error.Failed'):
                    raise
                self.pause(0.25)

    def lose_link(self, profile, scenario, off_seconds):
        # (a) and (b): the radio goes off, as when the headset's battery runs
        # out or it leaves range. The controller may still end the link as it
        # shuts down (HCI 0x15 in board run 1797204663948351767-aea944bd); the
        # gateway then waits, as after any power-off, and the unit connects
        # itself like a headset that comes back. After a silent loss (0x08)
        # the gateway pages, and the unit waits as long as that can take.
        # The board reports which side opened each connection.
        off = time.monotonic()
        try:
            self.rfkill(True)
            self.pause(off_seconds)
        finally:
            self.rfkill(False)
        linked = lambda: profile.channel is not None or self.devices.get(self.device, {}).get('Connected')
        self.wait(lambda: not linked(), 'hfp-' + scenario + '-close')
        self.power_on()
        reachable = time.monotonic()
        # A paging gateway pages the unit by: when the unit is back before the
        # gateway notices the loss (a), the supervision timeout after the
        # radio went off plus the first backoff step; when its pages failed
        # meanwhile (b), the longest step after the unit is back. Each plus
        # one page and one method timeout.
        paged_by = (off + SUPERVISION_SECONDS + FIRST_BACKOFF_SECONDS if off_seconds < SUPERVISION_SECONDS
                    else reachable + BACKOFF_SECONDS) + PAGE_SECONDS + METHOD_SECONDS
        self.wait(lambda: linked() or time.monotonic() >= paged_by, 'hfp-' + scenario + '-page',
                  min(self.deadline, paged_by + 1))
        if linked():
            self.wait(lambda: profile.channel is not None, 'hfp-' + scenario,
                      min(self.deadline, reachable + RECONNECT_SECONDS))
            channel, opener = profile.channel, 'gateway'
        else:
            channel, opener = self.connect_gateway(), 'unit'
        self.record['reconnections'].append({'scenario': scenario, 'opener': opener,
                                             'seconds': round(time.monotonic() - reachable, 3)})
        return channel

    def query_gateway(self, local, remote):
        for attempt in range(PAGE_ATTEMPTS):
            try:
                return self.query_gateway_once(local, remote)
            except FixtureError as error:
                if not str(error).startswith('hfp-sdp-connect') or attempt + 1 == PAGE_ATTEMPTS:
                    raise
                self.record.setdefault('page_failures', []).append(str(error))

    def query_gateway_once(self, local, remote):
        # The gateway's HFP AG record names the RFCOMM channel to connect.
        with socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP) as query:
            query.setblocking(False)
            query.bind((local, 0, 0, socket.BDADDR_BREDR))
            error = query.connect_ex((remote, SDP_PSM, 0, socket.BDADDR_BREDR))
            if error and error not in (EINPROGRESS, EAGAIN):
                raise FixtureError('hfp-sdp-connect')
            self.hid_writable(query, lambda: None, 'hfp-sdp-connect', PAGE_SECONDS + METHOD_SECONDS)
            request = struct.pack('>BHH', SDP_SEARCH_ATTRIBUTE, 1, len(SDP_AG_QUERY)) + SDP_AG_QUERY
            deadline = min(self.deadline, time.monotonic() + METHOD_SECONDS)
            self.ready(query, GLib.IO_OUT, lambda: query.send(request), 'hfp-sdp-send', deadline)
            response = self.ready(query, GLib.IO_IN, lambda: query.recv(1024), 'hfp-sdp-receive', deadline)
        if (len(response) < 8 or response[0] != SDP_SEARCH_ATTRIBUTE_RESPONSE or
                struct.unpack('>H', response[1:3])[0] != 1 or response[-1] != 0):
            raise FixtureError('hfp-sdp-response')
        at = response.find(SDP_RFCOMM_CHANNEL)
        if at < 0 or at + 4 >= len(response) or not 1 <= response[at + 4] <= 30:
            raise FixtureError('hfp-sdp-ag-record')
        return response[at + 4]

    def connect_gateway(self):
        local = str(self.call(self.adapter_properties.Get, ADAPTER, 'Address'))
        remote = str(self.properties()['Address'])
        server = self.query_gateway(local, remote)
        channel = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_STREAM, socket.BTPROTO_RFCOMM)
        try:
            channel.setblocking(False)
            channel.setsockopt(socket.SOL_BLUETOOTH, socket.BT_SECURITY, bytes((BT_SECURITY_MEDIUM, 0)))
            channel.bind((local, 0))
            error = channel.connect_ex((remote, server))
            if error and error not in (EINPROGRESS, EAGAIN):
                raise FixtureError('hfp-rfcomm-connect')
            self.hid_writable(channel, lambda: None, 'hfp-rfcomm-connect')
            # RFCOMM opens the channel only once the link meets the socket's
            # level (authenticated and encrypted for medium), so the level is the
            # check. A level-and-key-size check failed in board run
            # 1797202800286259080-9d5240cf although the board had encrypted the
            # link with the session key; both values are recorded.
            level, key_size = channel.getsockopt(socket.SOL_BLUETOOTH, socket.BT_SECURITY, 2)
            self.record['incoming_security'] = [level, key_size]
            if level < BT_SECURITY_MEDIUM:
                raise FixtureError('hfp-rfcomm-security')
        except BaseException:
            channel.close()
            raise
        self.record['channels'] += 1
        return channel

    def release_and_connect(self, profile):
        # (c): the unit ends the connection (HCI 0x13). HFP 1.9 section 4.2.2
        # leaves the next connection to the user, so the gateway waits; the
        # unit connects to it.
        self.call(self.interface(self.device, DEVICE).Disconnect)
        released = time.monotonic()
        self.wait(lambda: not self.devices.get(self.device, {}).get('Connected'), 'hfp-release')
        self.wait(lambda: profile.channel is None, 'hfp-release-close')
        self.pause(RELEASED_SECONDS)
        if profile.channel is not None or self.devices.get(self.device, {}).get('Connected'):
            raise FixtureError('hfp-paged-after-release')
        channel = self.connect_gateway()
        self.record['reconnections'].append({'scenario': RECONNECTS[2], 'opener': 'unit',
                                             'seconds': round(time.monotonic() - released, 3)})
        return channel

    def await_closed(self, channel):
        def read():
            try:
                return channel.recv(256)
            except OSError as error:
                if error.errno in (ECONNRESET, ENOTCONN, EPIPE):
                    return b''
                raise
        # The board's disconnection may end the channel with no data left to
        # read (HUP alone, board run 1797208031365862405-9ace08f4): the end is
        # what this waits for.
        while self.ready(channel, GLib.IO_IN | RX_END, read, 'hfp-rfcomm-close'):
            pass

    def run(self):
        self.setup()
        service = uuid.uuid4()
        server = self.available_rfcomm_channel()
        profile = self.register('hands_free', service, Channel=dbus.UInt16(server),
                                ServiceRecord=service_record(service, server))
        self.profile = profile
        # RegisterProfile can succeed even when the server bind failed.
        if str(service) not in self.call(self.adapter_properties.Get, ADAPTER, 'UUIDs'):
            raise FixtureError('hfp-service-not-registered')
        self.register_marker()
        self.require_marker()
        self.enable('Discoverable')
        self.record['stage'] = 'registered'
        # The gateway's hfp_features (apps/bluetooth-check/classic_hfp.c): wideband with --msbc, voice with --voice.
        gateway = (1 if self.msbc is not None else 0) | (2 if self.voice else 0)
        reconnects = len(RECONNECTS) if self.reconnect else 0
        another = getattr(self.args, 'another', False)
        publish_input(self.args.input, self.fixture_uuid.bytes[::-1] +
                      bytes([self.args.inquiry_periods, server, gateway, ANOTHER if another else reconnects]))
        self.wait(lambda: profile.channel is not None, 'hfp-rfcomm')
        if not self.bond_present(self.properties()):
            raise FixtureError('hfp-bond')
        self.record['bonded'] = True
        self.record['stage'] = 'rfcomm'
        if not self.reconnect:
            self.connection(profile.channel)
            self.wait(lambda: profile.channel is None, 'hfp-rfcomm-close')
            if another:
                self.wait(lambda: not self.devices.get(self.device, {}).get('Connected'), 'hfp-released')
                self.forget_bond()
                self.device = self.created_bond = None
                self.record['stage'] = 'forgotten'
                self.wait(lambda: profile.channel is not None, 'hfp-another')
                if not self.bond_present(self.properties()):
                    raise FixtureError('hfp-another-bond')
                self.connection(profile.channel)
                self.wait(lambda: profile.channel is None, 'hfp-another-close')
        else:
            self.record['reconnections'] = []
            channel = self.connection(profile.channel, lambda: self.lose_link(profile, RECONNECTS[0], OFF_SECONDS))
            channel = self.connection(channel, lambda: self.lose_link(profile, RECONNECTS[1], UNREACHABLE_SECONDS))
            channel = self.connection(channel, lambda: self.release_and_connect(profile))
            with channel:
                self.connection(channel)
                self.await_closed(channel)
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
    parser.add_argument('--activations', type=int, default=2,
                        help='with --voice: activations to start; 0 starts them until the board disconnects')
    parser.add_argument('--segment-seconds', type=float, default=CAPTURE_SECONDS,
                        help='the longest the board holds one activation\'s audio')
    parser.add_argument('--reconnect', action='store_true',
                        help='end the connection three ways after each capture and check that the gateway reconnects')
    parser.add_argument('--another', action='store_true',
                        help='after the board releases the connection, forget the board and pair again as another headset')
    args = parser.parse_args()
    if (args.reconnect or args.another) and args.voice or args.reconnect and args.another:
        parser.error('--reconnect, --another and --voice are separate runs')
    if args.replace_identified_fixture_bond and not args.identify_central_input:
        parser.error('--replace-identified-fixture-bond requires --identify-central-input')
    if args.seconds <= 0 or not 1 <= args.inquiry_periods <= 0x30:
        parser.error('a positive deadline and 1 to 48 inquiry periods are required')
    lock = hold_peer_lock()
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
