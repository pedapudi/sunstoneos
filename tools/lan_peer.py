#!/usr/bin/env python3
"""The radio data stage's measurement peer on the local network (apps/os/board-radio.c, lan_submit).

Run it on a host on the board's network for one queued stage 7 run; it serves one exchange and writes its measurements
as JSON. Submit the run with `board.py submit ... --no-wait`, start the peer with --entry set to the entry ID (or the
result path submit prints), then wait with `board.py watch ID`. The board finds the peer by a UDP broadcast to PORT
that names its run: ASK followed by the boot's epoch (8 bytes, little-endian), which the runner draws at launch and
stages in the boot contract the OS reads it from (tools/board_images.py prepare; os_boot()->epoch, apps/os/radio.c);
the peer reads it from the entry's run/bundle/prepared.json (entry_epoch). The peer answers only an ask naming its
entry's epoch, with ANSWER and the same 8 bytes, so a board never pairs with a peer started for another run (two boards
run at once, and a peer waits through other workers' runs before its own). The board then connects over TCP. The peer
then:

1. measures the idle round trip for IDLE_S with ICMP echoes, then sends 'G';
2. sends the go message, 'G' and UP_S in milliseconds (16 bits, little-endian); the board sends zero bytes for that
   long, then one nonzero byte. The peer times the upload from its first byte to that byte, with the board's reference
   flow control, and reads the board's station report (REPORT: b'SSTA', the firmware's rate_info for the station's
   transmissions and its failed transmissions, little-endian); it then does the same with the board's current flow
   control. A fixed 4 MiB lasted 0.15 to 1 s, too short for a congestion-controlled sender that lost a segment in its
   first flight to recover; UP_S gives at least 5 s after the first second;
3. sends zero bytes for DOWN_S, then one nonzero byte, and times them to the board's 'D', which the board sends after
   that byte. A fixed 4 MiB lasted 0.2 to 1.4 s, inside this host's slow start, so its rate depended on when the first
   loss fell; DOWN_S gives at least 5 s of transfer after the first second;
4. reads the board's frame stream to its end: FRAMES slots at FRAME_RATE a second, FRAME_BYTES each, every frame led by
   a 16-byte header (b'SSFR', its slot, the microseconds from the stream's origin to its first send, the frames the board
   skipped so far).

Unless --no-tcp-info, this host's TCP state for the connection (TCP_INFO) is sampled every TCP_SAMPLE_S through all
phases (each sample takes the socket's lock, which the download's sender also takes) and summarized
per phase: windows, round trips and the congestion window as spreads, and the time limited by the board's receive
window, by this host's send buffer and busy at all as changes over the phase.

Echoes go to the board and to this host's default gateway every PING_S through all four phases, so each phase's round
trip on the board's side can be read beside this host's own leg to the access point. Echoes use an unprivileged ICMP
socket (net.ipv4.ping_group_range must include the user's group).

A frame's latency runs from its slot to its last byte here. The board's clock and this host's are related by the
smallest difference between a frame's first bytes arriving here and the board's first send of it; that smallest
difference is the clock offset plus the network's shortest one-way delay, so latencies read short by that one-way delay,
which is at most half the smallest idle round trip.

The output's timeline lists this host's own events in seconds from the connection: each receive call's bytes, each
send call's bytes in the download, the TCP state every TCP_SAMPLE_S (TCP_TIMELINE: the bytes the board acknowledged and
the bytes received, the segments in flight, the congestion window in segments, the smoothed round trip and its
variation in microseconds, and the segments retransmitted so far), each echo's send time and round trip, and each
phase's start; origin_monotonic_s is the connection's start on this host's CLOCK_MONOTONIC, to place counters sampled
outside the peer (such as /proc/net/netstat) on the same clock. board_stream_origin_s places the frame stream's origin,
which the board's event timeline also records (include/radio_timeline.h stream_origin_us), on the same clock, by the
frame exchange above; it reads late by the network's shortest one-way delay. A receive call returns what arrived since
the last, so its time bounds the segments it holds from above.

With --ceiling the peer serves the driver-level measurement instead (include/aic8800_ceiling.h, a board built with
SUNSTONE_RADIO_CEILING): it sends 'G' after CEILING_IDLE_S without echoes; after the board's 'C' it records every
datagram the board sends to PORT (its arrival, id, the board's time packing it and whether it is a VO frame); after the
board's 'X' it sends CEILING_RX_BYTES-byte datagrams to the board's PORT as fast as its socket takes them for
CEILING_BLAST_S, then 'E', reads the board's report (the head and each array, decoded as the header file lays them out)
and answers 'K'.

The output holds counts, sizes, times and rates only: no address, port beyond PORT, name or MAC.
"""
import argparse
import json
import math
import os
import select
import socket
import struct
import threading
import time

# These match apps/os/board-radio.c (LAN_*).
PORT = 41730
ASK = b'sunstone-lan-peer?'
ANSWER = b'sunstone-lan-peer!'
RUN_BYTES = 8
QUEUE = os.path.expanduser('~/.cache/sunstoneos/board-queue')
UP_S = 6.0
DOWN_S = 6.0
# Rates are also given from AFTER_S into each transfer to its end, past the sender's start.
AFTER_S = 1.0
DOWN_CHUNK_BYTES = 1048576
FRAME_BYTES = 100000
FRAMES = 150
FRAME_RATE = 30
HEAD = struct.Struct('<4sIII')
REPORT = struct.Struct('<4sII')
# Reference flow control, then current (apps/os/radio.h BOARD_RADIO_LAN_UPLOADS).
UPLOADS = ('up', 'up_current')
# hal_desc.h FORMATMOD_* for union rwnx_rate_ctrl_info formatModTx.
TX_FORMATS = ['non-HT', 'non-HT-dup-OFDM', 'HT-MF', 'HT-GF', 'VHT', 'HE-SU', 'HE-MU', 'HE-ER']
# The peer's own choices.
IDLE_S = 3.0
PING_S = 0.01
PING_LOST_S = 1.0
QUIET_S = 2.0
# The ceiling measurement (include/aic8800_ceiling.h).
CEILING_IDLE_S = 0.5
CEILING_AFTER_X_S = 0.3
CEILING_BLAST_S = 1.0
CEILING_RX_BYTES = 1472  # a 1,500-byte IPv4 datagram
CEILING_MAGIC_TX = 0x45435353
CEILING_MAGIC_RX = 0x58525353
CEILING_SEGMENTS = 4
CEILING_HEAD = struct.Struct('<%dI' % (24 + CEILING_SEGMENTS))
CEILING_HEAD_FIELDS = ('magic', 'bytes', 'version', 'credits', 'transfers', 'confirms', 'reads', 'rx', 'vo',
                       'stations', 'indications', 'tx_start_us', *('segment_%d_us' % i for i in range(CEILING_SEGMENTS)), 'tx_end_us',
                       'rx_start_us', 'rx_end_us', 'be_packed', 'vo_packed',
                       'hostids', 'rx_other', 'rx_amsdu', 'credit_pool', 'reserve', 'rx_dropped', 'network_us')
CEILING_ARRAYS = (('credits', 32768, struct.Struct('<IBBBx'), ('us', 'value', 'lent', 'reserve')),
                  ('transfers', 16384, struct.Struct('<IIIIBBxx'), ('us', 'first', 'last', 'hostid', 'frames', 'vo')),
                  ('confirms', 16384, struct.Struct('<III'), ('us', 'index', 'status')),
                  ('reads', 32768, struct.Struct('<II'), ('us', 'bytes')),
                  ('rx', 131072, struct.Struct('<HHB3xI'), ('sequence', 'read', 'tid', 'peer')),
                  ('vo', 512, struct.Struct('<III'), ('id', 'packed_us', 'cmd53_us')),
                  ('stations', 256, struct.Struct('<III'), ('us', 'rate', 'failed')),
                  ('indications', 32, struct.Struct('<IBBbx'), ('us', 'station', 'tid', 'credits')))



def now():
    return time.monotonic_ns() / 1e9


def default_gateway():
    """This host's IPv4 default gateway, from the kernel's routing table; held in memory only."""
    with open('/proc/net/route') as f:
        for line in f.read().splitlines()[1:]:
            fields = line.split()
            if fields[1] == '00000000' and int(fields[3], 16) & 2:
                return socket.inet_ntoa(struct.pack('<I', int(fields[2], 16)))
    return None


class Pinger(threading.Thread):
    """ICMP echoes to each target every PING_S, each tagged with the phase current when it was sent."""

    def __init__(self, targets):
        super().__init__(daemon=True)
        self.phase = 'idle'
        self.stop = threading.Event()
        self.probes = {}
        self.sockets = {}
        for name, address in targets.items():
            if not address:
                continue
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_ICMP)
            s.connect((address, 0))
            s.setblocking(False)
            self.sockets[s] = name
            self.probes[name] = {}

    def run(self):
        seq = 0
        due = now()
        while not self.stop.is_set():
            t = now()
            if t >= due:
                seq = (seq + 1) & 0xffff
                for s, name in self.sockets.items():
                    try:
                        s.send(struct.pack('!BBHHH', 8, 0, 0, 0, seq) + b'sunstone')
                        self.probes[name][seq] = [now(), self.phase, None]
                    except OSError:
                        pass
                due += PING_S
                if due < t:
                    due = t + PING_S
            ready, _, _ = select.select(list(self.sockets), [], [], max(0.0, due - now()))
            for s in ready:
                while True:
                    try:
                        reply = s.recv(2048)
                    except BlockingIOError:
                        break
                    at = now()
                    if len(reply) >= 8 and reply[0] == 0:
                        probe = self.probes[self.sockets[s]].get(struct.unpack_from('!H', reply, 6)[0])
                        if probe and probe[2] is None:
                            probe[2] = at - probe[0]

    def timeline(self, origin):
        """Each echo as [seconds sent from origin, round trip in ms or None, phase], per target."""
        return {name: [[round(sent - origin, 6), None if rtt is None else round(rtt * 1000, 3), phase]
                       for sent, phase, rtt in probes.values()] for name, probes in self.probes.items()}

    def retag(self, since, phase):
        """Move the probes sent at or after since to phase."""
        for probes in self.probes.values():
            for probe in probes.values():
                if probe[0] >= since:
                    probe[1] = phase

    def summary(self, end):
        result = {}
        for name, probes in self.probes.items():
            phases = {}
            for sent, phase, rtt in probes.values():
                if sent > end - PING_LOST_S:
                    continue
                entry = phases.setdefault(phase, {'rtt': [], 'lost': 0})
                if rtt is None:
                    entry['lost'] += 1
                else:
                    entry['rtt'].append(rtt * 1000)
            result[name] = {phase: dict(spread(entry['rtt']), sent=len(entry['rtt']) + entry['lost'], lost=entry['lost'])
                            for phase, entry in phases.items()}
        return result


# struct tcp_info (include/uapi/linux/tcp.h), read through tcpi_total_rto_time (248 bytes; Linux 6.7 or later). Times
# in microseconds, except total_rto_time in milliseconds; windows in bytes after scaling.
TCP_INFO_BYTES = 248
TCP_FIELDS = {'unacked': ('I', 24), 'rtt_us': ('I', 68), 'rttvar_us': ('I', 72), 'snd_cwnd': ('I', 80),
              'rcv_rtt_us': ('I', 92), 'rcv_space': ('I', 96), 'total_retrans': ('I', 100), 'bytes_acked': ('Q', 120),
              'bytes_received': ('Q', 128), 'data_segs_in': ('I', 152), 'data_segs_out': ('I', 156),
              'busy_us': ('Q', 168), 'rwnd_limited_us': ('Q', 176), 'sndbuf_limited_us': ('Q', 184),
              'bytes_retrans': ('Q', 208), 'dsack_dups': ('I', 216), 'reord_seen': ('I', 220),
              'rcv_ooopack': ('I', 224), 'snd_wnd': ('I', 228), 'rcv_wnd': ('I', 232), 'total_rto': ('H', 240),
              'total_rto_recoveries': ('H', 242), 'total_rto_time': ('I', 244)}
TCP_TIMELINE = ('bytes_acked', 'bytes_received', 'unacked', 'snd_cwnd', 'rtt_us', 'rttvar_us', 'total_retrans')
# Counters reported as their change over a phase; the rest as p50, p99 and maximum of the samples.
TCP_COUNTERS = ('total_retrans', 'bytes_acked', 'bytes_received', 'data_segs_in', 'data_segs_out', 'busy_us',
                'rwnd_limited_us', 'sndbuf_limited_us', 'bytes_retrans', 'dsack_dups', 'reord_seen', 'rcv_ooopack',
                'total_rto', 'total_rto_recoveries', 'total_rto_time')
TCP_SAMPLE_S = 0.01


def tcp_info(connection):
    raw = connection.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, TCP_INFO_BYTES)
    if len(raw) < TCP_INFO_BYTES:
        return None
    sample = {name: struct.unpack_from('<' + kind, raw, at)[0] for name, (kind, at) in TCP_FIELDS.items()}
    # Byte 5 tcpi_options (1 timestamps, 2 SACK, 4 window scaling); byte 6 the send scale (low 4 bits), receive (high).
    sample['options'], sample['snd_wscale'], sample['rcv_wscale'] = raw[5], raw[6] & 15, raw[6] >> 4
    return sample


class TcpSampler(threading.Thread):
    """This host's TCP state for the board's connection every TCP_SAMPLE_S, tagged with the pinger's phase. In the
    uploads this host receives: rcv_wnd is the window it advertises and rcv_rtt_us its receive-side estimate. In the
    download it sends: snd_wnd is the board's advertised window, snd_cwnd (segments) its own congestion window, and
    rwnd_limited_us, sndbuf_limited_us and busy_us the time it was limited by the board's window, by its own send
    buffer, and sending at all."""

    def __init__(self, connection, pinger):
        super().__init__(daemon=True)
        self.connection, self.pinger = connection, pinger
        self.stop = threading.Event()
        self.samples = []
        self.timeline = []

    def run(self):
        while not self.stop.is_set():
            try:
                sample = tcp_info(self.connection)
            except OSError:
                break
            if sample:
                self.samples.append((self.pinger.phase, sample))
                self.timeline.append([now(), *(sample[name] for name in TCP_TIMELINE)])
            self.stop.wait(TCP_SAMPLE_S)

    def summary(self):
        result = {}
        phases = {}
        for phase, sample in self.samples:
            phases.setdefault(phase, []).append(sample)
        # A phase's counters change from the last sample before it, so the time between samples counts once.
        before = {}
        previous = None
        for phase, sample in self.samples:
            if phase not in before:
                before[phase] = previous or sample
            previous = sample
        for phase, samples in phases.items():
            first, last = before[phase], samples[-1]
            entry = {'samples': len(samples)}
            entry.update({name: last[name] - first[name] for name in TCP_COUNTERS})
            for name in TCP_FIELDS:
                if name not in TCP_COUNTERS:
                    values = sorted(s[name] for s in samples)
                    entry[name] = {'min': values[0], 'p50': values[(len(values) - 1) // 2], 'max': values[-1]}
            result[phase] = entry
        if self.samples:
            last = self.samples[-1][1]
            result['options'] = {'timestamps': bool(last['options'] & 1), 'sack': bool(last['options'] & 2),
                                 'window_scaling': bool(last['options'] & 4), 'snd_wscale': last['snd_wscale'],
                                 'rcv_wscale': last['rcv_wscale']}
        return result


def spread(values):
    """p50, p99 and maximum, in the values' unit, by nearest rank."""
    if not values:
        return {'p50': None, 'p99': None, 'max': None}
    v = sorted(values)
    def rank(p): return round(v[max(0, math.ceil(p * len(v)) - 1)], 3)
    return {'p50': rank(0.5), 'p99': rank(0.99), 'max': round(v[-1], 3)}


def after_rate(received, first, last):
    """Mbit/s of the receive calls from AFTER_S after first to last, in seconds from the connection."""
    start = first + AFTER_S
    got = sum(n for at, n in received if start < at <= last)
    return round(got * 8 / (last - start) / 1e6, 3) if last > start else None


def phase_counters(marks):
    """Per phase, from TCP_INFO read at its start and the next phase's: its length, the counters' change and their rate
    a second. In the download this host sends: total_retrans are its retransmitted segments and total_rto its timeouts,
    with total_rto_time the time spent recovering from them. In the uploads it receives: rcv_ooopack counts segments
    that arrived out of order, after a lost one."""
    out = {}
    for (name, at, info), (_, next_at, next_info) in zip(marks, marks[1:]):
        if not info or not next_info or next_at <= at:
            continue
        seconds = next_at - at
        entry = {'seconds': round(seconds, 4)}
        entry.update({key: next_info[key] - info[key] for key in TCP_COUNTERS})
        entry['per_s'] = {key: round(entry[key] / seconds, 2) for key in
                          ('total_retrans', 'rcv_ooopack', 'total_rto', 'dsack_dups', 'reord_seen')}
        out[name] = entry
    return out


def receive_exact(connection, count):
    data = bytearray()
    while len(data) < count:
        chunk = connection.recv(min(1 << 20, count - len(data)))
        if not chunk:
            raise EOFError('the board closed early')
        data += chunk
    return data


def entry_epoch(entry):
    """The run's boot epoch from the runner's prepared plan, or None before the runner has prepared the launch. entry
    is an entry ID, an entry directory, or a path inside one (such as the result path board.py submit prints)."""
    path = entry if os.sep in entry else os.path.join(QUEUE, 'entries', entry)
    while path and not os.path.isfile(os.path.join(path, 'entry.json')):
        parent = os.path.dirname(path)
        if parent == path:
            raise ValueError('not inside a board queue entry: ' + entry)
        path = parent
    try:
        with open(os.path.join(path, 'run', 'bundle', 'prepared.json')) as f:
            return json.load(f)['epoch']
    except FileNotFoundError:
        return None


def discover(deadline, entry, window=None):
    """Answer the asks that name entry's run until its board connects; return the connection and the board's address.
    With window (first, last) in seconds from now, for a card boot, whose board epoch stage 2 stamps and no runner
    prepares: answer the first ask of any run that arrives inside the window, then only that run's; the run answered is
    kept (paired_run) to be compared with the one the board's own result records."""
    opened = now()
    paired = []
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    udp.bind(('', PORT))
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(('', PORT))
    listener.listen(1)
    asks = 0
    board = None
    try:
        while now() < deadline:
            ready, _, _ = select.select([udp, listener], [], [], max(0.0, deadline - now()))
            if udp in ready:
                data, source = udp.recvfrom(2048)
                run = int.from_bytes(data[len(ASK):], 'little') if len(data) == len(ASK) + RUN_BYTES else None
                if window is not None and run is not None and data.startswith(ASK) and not paired and \
                        window[0] <= now() - opened <= window[1]:
                    paired.append(run)
                if len(data) == len(ASK) + RUN_BYTES and data.startswith(ASK) and \
                        run == (paired[0] if window is not None and paired else entry_epoch(entry) if window is None else -1):
                    asks += 1
                    board = source[0]
                    udp.sendto(ANSWER + data[len(ASK):], source)
            if listener in ready:
                connection, source = listener.accept()
                if board is None or source[0] != board:
                    connection.close()
                    continue
                return connection, board, asks if window is None else {'asks': asks, 'paired_run': paired[0]}
        raise TimeoutError('no board connected before the deadline; asks answered: %d' % asks)
    finally:
        udp.close()
        listener.close()


def frames(connection):
    """Read the frame stream to its end: the board's close, or QUIET_S without bytes once a frame has arrived (the
    board's close discards the socket without a FIN, so the stream's end may only show as silence). Returns per-frame
    (slot, board start us, skipped, first arrival, last arrival) and how the stream ended."""
    got = []
    buffer = bytearray()
    first = None
    connection.settimeout(QUIET_S)
    while True:
        try:
            chunk = connection.recv(1 << 20)
        except socket.timeout:
            if got:
                return got, 'quiet'
            continue
        at = now()
        if not chunk:
            break
        if first is None:
            first = at
        buffer += chunk
        while len(buffer) >= FRAME_BYTES:
            magic, slot, start_us, skipped = HEAD.unpack_from(buffer, 0)
            if magic != b'SSFR':
                raise ValueError('frame header')
            got.append((slot, start_us, skipped, first, at))
            del buffer[:FRAME_BYTES]
            first = at if buffer else None
    if buffer:
        raise ValueError('the stream ended inside a frame')
    return got, 'closed'


def stream_origin(got):
    """This host's clock at the board's stream origin, read late by the shortest one-way delay."""
    return min(first - start_us / 1e6 for _, start_us, _, first, _ in got)


def frame_summary(got, end):
    if not got:
        return {'received': 0, 'missed': FRAMES}
    offset = stream_origin(got)
    latency = [(last - offset - slot / FRAME_RATE) * 1000 for slot, _, _, _, last in got]
    send = [(last - offset - start_us / 1e6) * 1000 for _, start_us, _, _, last in got]
    slots = [g[0] for g in got]
    return {'slots': FRAMES, 'received': len(got), 'missed': FRAMES - len(got),
            'skipped_by_board': got[-1][2] + (FRAMES - 1 - slots[-1]),
            'in_order': slots == sorted(set(slots)),
            'latency_ms': spread(latency), 'send_to_received_ms': spread(send),
            'delivered_mbit_s': round(len(got) * FRAME_BYTES * 8 / (FRAMES / FRAME_RATE) / 1e6, 2), 'end': end}


class Watched:
    """The connection to the board, noting when bytes from it first and last arrived and how the connection ended
    (the board's close, a reset or a timeout), in seconds from the connection."""

    def __init__(self, connection):
        self.connection, self.start, self.first, self.last, self.bytes, self.end = connection, now(), None, None, 0, None
        self.received = []  # [time, bytes] per receive call that returned bytes

    def recv(self, n):
        try:
            data = self.connection.recv(n)
        except socket.timeout:
            self.end = self.end or ('timeout', round(now() - self.start, 3))
            raise
        except ConnectionResetError:
            self.end = self.end or ('reset', round(now() - self.start, 3))
            raise
        if not data:
            self.end = self.end or ('closed', round(now() - self.start, 3))
        else:
            at = now() - self.start
            self.received.append([round(at, 6), len(data)])
            self.first = at if self.first is None else self.first
            self.last, self.bytes = at, self.bytes + len(data)
        return data

    def summary(self):
        return {'first_byte_s': None if self.first is None else round(self.first, 3),
                'last_byte_s': None if self.last is None else round(self.last, 3), 'bytes': self.bytes,
                'end': None if self.end is None else {'kind': self.end[0], 'at_s': self.end[1]}}

    def __getattr__(self, name):
        return getattr(self.connection, name)


class CeilingReceiver(threading.Thread):
    """The board's datagrams: [arrival in seconds from origin, id, board time packed in us, VO]."""

    def __init__(self, origin):
        super().__init__(daemon=True)
        self.origin, self.frames, self.other, self.stop = origin, [], 0, threading.Event()
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 25)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.socket.bind(('', PORT))
        self.socket.settimeout(0.1)

    def run(self):
        buffer = bytearray(2048)
        while not self.stop.is_set():
            try:
                n = self.socket.recv_into(buffer)
            except socket.timeout:
                continue
            at = now()
            if n >= 13:
                magic, ident, packed = struct.unpack_from('<III', buffer, 0)
                if magic == CEILING_MAGIC_TX:
                    self.frames.append([round(at - self.origin, 7), ident, packed, buffer[12]])
                    continue
            self.other += 1


def serve_ceiling(connection, board, blast_s=CEILING_BLAST_S):
    origin = connection.start
    result = {'asks_answered': None}
    marks = {}
    receiver = CeilingReceiver(origin)
    receiver.start()
    try:
        time.sleep(CEILING_IDLE_S)
        marks['g_s'] = round(now() - origin, 6)
        connection.sendall(b'G')
        if receive_exact(connection, 1) != b'C':
            raise ValueError('the board did not start the TX measurement')
        marks['c_s'] = round(now() - origin, 6)
        if receive_exact(connection, 1) != b'X':
            raise ValueError('the board did not end the TX measurement')
        marks['x_s'] = round(now() - origin, 6)
        time.sleep(CEILING_AFTER_X_S)
        receiver.stop.set()
        receiver.join()
        blast = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        blast.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 22)
        blast.connect((board, PORT))
        payload = bytearray(CEILING_RX_BYTES)
        struct.pack_into('<I', payload, 0, CEILING_MAGIC_RX)
        sent = errors = 0
        start = now()
        end = start + blast_s
        while True:
            struct.pack_into('<I', payload, 4, sent)
            try:
                blast.send(payload)
                sent += 1
            except OSError:
                errors += 1
            if not (sent + errors) & 63 and now() >= end:
                break
        stop = now()
        blast.close()
        marks.update(blast_start_s=round(start - origin, 6), blast_end_s=round(stop - origin, 6), blast_sent=sent,
                     blast_errors=errors, blast_frames_s=round(sent / (stop - start)))
        connection.sendall(b'E')
        head = dict(zip(CEILING_HEAD_FIELDS, CEILING_HEAD.unpack(receive_exact(connection, CEILING_HEAD.size))))
        if head['magic'] != 0x4c435353:
            raise ValueError('ceiling report header')
        body = receive_exact(connection, head['bytes'] - CEILING_HEAD.size)
        marks['report_s'] = round(now() - origin, 6)
        connection.sendall(b'K')
        board_side = {'head': head}
        at = 0
        for name, capacity, layout, fields in CEILING_ARRAYS:
            kept = min(head[name], capacity)
            board_side[name] = [list(layout.unpack_from(body, at + i * layout.size)) for i in range(kept)]
            board_side[name + '_fields'] = fields
            at += kept * layout.size
        result['ceiling'] = {'peer': marks, 'board': board_side}
    except (OSError, EOFError, ValueError) as error:
        result['error'] = type(error).__name__ + ': ' + str(error).replace(board, 'board')
        result['ceiling'] = {'peer': marks}
    finally:
        receiver.stop.set()
        receiver.join()
        result.setdefault('ceiling', {})['tx_frames'] = receiver.frames
        result['ceiling']['tx_other'] = receiver.other
        connection.close()
    return result


def serve(entry, wait_s, ceiling=False, sample_tcp=True, blast_s=CEILING_BLAST_S, down_s=DOWN_S, window=None):
    connection, board, asks = discover(now() + wait_s, entry, window)
    connection = Watched(connection)
    connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    connection.settimeout(60)
    if ceiling:
        result = serve_ceiling(connection, board, blast_s)
        result['asks_answered'] = asks
        return result
    pinger = Pinger({'board': board, 'gateway': default_gateway()})
    pinger.start()
    sampler = TcpSampler(connection, pinger)
    if sample_tcp:
        sampler.start()
    result = {'asks_answered': asks}
    phases, sent, got = [], [], []

    marks = []  # [phase, time, TCP_INFO] at each phase's start, and at AFTER_S into the download

    def phase(name):
        pinger.phase = name
        phases.append([round(now() - connection.start, 6), name])
        marks.append([name, now(), tcp_info(connection)])
    progress = None  # the upload's first-byte time, bytes and last-byte time, kept if the upload does not finish
    name = UPLOADS[0]
    pending = bytearray()  # bytes after an upload's end byte: the start of its station report
    try:
        time.sleep(IDLE_S)
        for name in UPLOADS:
            phase(name)
            connection.sendall(b'G' + round(UP_S * 1000).to_bytes(2, 'little'))
            data = connection.recv(1 << 20)
            first = now()
            count, ended = 0, False
            progress = [first, 0, first]
            while True:
                if not data:
                    raise EOFError('the board closed during the upload')
                end = next((i for i, byte in enumerate(data) if byte), None)
                if end is not None:
                    count += end + 1
                    pending = bytearray(data[end + 1:])
                    break
                count += len(data)
                progress[1:] = [count, now()]
                data = connection.recv(1 << 20)
            last = now()
            result[name] = {'bytes': count, 'seconds': round(last - first, 4),
                            'mbit_s': round(count * 8 / (last - first) / 1e6, 3),
                            'after_mbit_s': after_rate(connection.received, first - connection.start,
                                                       last - connection.start)}
            progress = None
            report = pending[:REPORT.size]
            pending = pending[REPORT.size:]
            if pending:
                raise ValueError('bytes after the station report')
            report += receive_exact(connection, REPORT.size - len(report)) if len(report) < REPORT.size else b''
            magic, rate, failed = REPORT.unpack(bytes(report))
            if magic != b'SSTA':
                raise ValueError('station report header')
            result[name]['station'] = {'tx_format': TX_FORMATS[rate >> 11 & 7], 'tx_mcs': rate & 127,
                                       'tx_bandwidth_mhz': 20 << (rate >> 7 & 3), 'tx_gi_preamble': rate >> 9 & 3,
                                       'tx_retries': rate >> 29 & 7, 'tx_rate_raw': rate, 'tx_failed': failed}
        phase('down')
        start = now()
        chunk = memoryview(bytes(DOWN_CHUNK_BYTES))
        count = 0
        while now() - start < down_s:
            n = connection.send(chunk)
            sent.append([round(now() - connection.start, 6), n])
            count += n
            if len(marks) and marks[-1][0] == 'down' and now() - start >= AFTER_S:
                marks.append(['down_after', now(), tcp_info(connection)])
        connection.sendall(b'E')
        count += 1
        if receive_exact(connection, 1) != b'D':
            raise ValueError('the board did not acknowledge the download')
        end = now()
        result['down'] = {'bytes': count, 'seconds': round(end - start, 4),
                          'mbit_s': round(count * 8 / (end - start) / 1e6, 3)}
        phase('frames')
        got, end = frames(connection)
        result['frames'] = frame_summary(got, end)
        phase('after')
        if got:
            pinger.retag(got[-1][4], 'after')
    except (OSError, EOFError, ValueError) as error:
        result['error'] = type(error).__name__ + ': ' + str(error).replace(board, 'board')
        if progress and name not in result:
            first, count, last = progress
            result[name] = {'bytes': count, 'seconds': round(last - first, 4), 'finished': False,
                            'mbit_s': round(count * 8 / (last - first) / 1e6, 3) if last > first else None}
    finally:
        sampler.stop.set()
        if sample_tcp:
            sampler.join()
        result['tcp'] = sampler.summary()
        marks.append(['end', now(), tcp_info(connection)])
        result['tcp_phases'] = phase_counters(marks)
        if 'down' in result and result['tcp_phases'].get('down_after'):
            after = result['tcp_phases']['down_after']
            result['down']['after_mbit_s'] = round(after['bytes_acked'] * 8 / after['seconds'] / 1e6, 3)
        connection.close()
        end = now()
        time.sleep(PING_LOST_S)
        pinger.stop.set()
        pinger.join()
        result['rtt_ms'] = pinger.summary(end + PING_LOST_S)
        result['from_board'] = connection.summary()
        result['timeline'] = {
            'origin_monotonic_s': round(connection.start, 6),
            'board_stream_origin_s': round(stream_origin(got) - connection.start, 6) if got else None,
            'phases': phases, 'received': connection.received, 'sent': sent,
            'tcp': [[round(t - connection.start, 6), *rest] for t, *rest in sampler.timeline],
            'pings': pinger.timeline(connection.start)}
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--out', required=True, help='JSON file for the measurements')
    p.add_argument('--entry', help="the run's board queue entry: its ID, or the result path board.py submit --no-wait prints")
    p.add_argument('--card-boot', metavar='FIRST:LAST',
                   help='a card boot (no prepared run): pair with the first ask of any run that arrives FIRST to LAST seconds '
                        'after this peer starts, and record that run (paired_run) to compare with the one the board records')
    p.add_argument('--wait', type=float, default=600, help='seconds to wait for the board to ask and connect')
    p.add_argument('--ceiling', action='store_true', help='serve the driver-level measurement (aic8800_ceiling.h)')
    p.add_argument('--blast-s', type=float, default=CEILING_BLAST_S,
                   help='with --ceiling, seconds to send datagrams to the board (default %(default)s)')
    p.add_argument('--no-tcp-info', action='store_true', help='do not sample TCP_INFO (it takes the socket lock)')
    p.add_argument('--down-seconds', type=float, default=DOWN_S,
                   help='seconds of download (default %(default)s); a longer one loads the station for the length of a '
                        'composition measurement (docs/designs/one-os-image.md)')
    p.add_argument('--idle-seconds', type=float, default=IDLE_S,
                   help="seconds of idle round trips before the uploads (default %(default)s); the board waits for 'G' up "
                        'to its traffic bound, so a longer idle phase moves the uploads later in the run')
    p.add_argument('--up-seconds', type=float, default=UP_S,
                   help='seconds of each upload (default %(default)s, at most 65.535: the go message carries 16-bit ms)')
    a = p.parse_args()
    if not 0 < a.up_seconds <= 65.535:
        p.error('--up-seconds must be in (0, 65.535]')
    globals().update(IDLE_S=a.idle_seconds, UP_S=a.up_seconds)
    if (a.entry is None) == (a.card_boot is None):
        p.error('give --entry or --card-boot')
    window = tuple(float(x) for x in a.card_boot.split(':')) if a.card_boot else None
    if window is None:
        entry_epoch(a.entry)  # refuses an entry that is not in the queue before waiting
    try:
        result = serve(a.entry, a.wait, a.ceiling, not a.no_tcp_info, a.blast_s, a.down_seconds, window)
    except (OSError, TimeoutError) as error:
        result = {'error': type(error).__name__ + ': ' + str(error)}
    tmp = a.out + '.part'
    with open(tmp, 'w') as f:
        json.dump(result, f, indent=2)
        f.write('\n')
    os.replace(tmp, a.out)
    if not a.ceiling:
        print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
