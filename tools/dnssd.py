"""Browse the SunstoneOS IPv4 SSH service with Multicast DNS (RFC 6762 and 6763)."""
import base64
from dataclasses import dataclass
import random
import re
import socket
import struct
import time


GROUP = (socket.inet_ntoa(bytes((224, 0, 0, 251))), 5353)
SERVICE = (b'_ssh', b'_tcp', b'local')
A, PTR, TXT, SRV = 1, 12, 16, 33
HEADER = struct.Struct('!6H')
RR = struct.Struct('!HHIH')
LABEL = re.compile(rb'[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?')
RUN = re.compile(rb'[0-9a-f]{16}')
FINGERPRINT = re.compile(rb'SHA256:[A-Za-z0-9+/]{43}')
# RFC 6762 §17 caps the entire IP packet at 9000 bytes.
PACKET_BYTES = 9000
# The browse window covers the initial query and one RFC 6762 §5.2 retransmission.
BROWSE_SECONDS = 2.5


def encode_name(labels):
    return b''.join(bytes((len(label),)) + label for label in labels) + b'\0'


def read_name(packet, pos):
    """Read a DNS name and return where its original wire encoding ends."""
    labels, end, wire_bytes = [], None, 1
    ceiling = pos
    while pos < len(packet):
        size = packet[pos]
        if size >= 0xc0 and pos + 1 < len(packet):
            target = ((size & 0x3f) << 8) | packet[pos + 1]
            # DNS compression can only refer to an earlier occurrence. Each
            # pointer traversal must move behind the entire previous segment.
            if target >= pos or (end is not None and target >= ceiling):
                break
            if end is None:
                end = pos + 2
            ceiling = pos = target
            continue
        pos += 1
        if size == 0:
            return tuple(labels), end if end is not None else pos
        if size > 63 or pos + size > len(packet) or wire_bytes + size + 1 > 255:
            break
        labels.append(packet[pos:pos + size].lower())
        wire_bytes += size + 1
        pos += size
    raise ValueError('invalid DNS name')


def read_response(packet):
    """Parse IN records from a response, including the additional section."""
    _, flags, questions, answers, authority, additional = HEADER.unpack_from(packet)
    if flags & 0xf80f != 0x8000:
        return []
    pos = HEADER.size
    for _ in range(questions):
        _, pos = read_name(packet, pos)
        pos += 4
    records = []
    for _ in range(answers + authority + additional):
        owner, pos = read_name(packet, pos)
        kind, category, ttl, size = RR.unpack_from(packet, pos)
        pos += RR.size
        end = pos + size
        if end > len(packet):
            raise ValueError('incomplete DNS record')
        value = None
        if category & 0x7fff == 1:
            if kind == PTR and owner == SERVICE:
                value, after = read_name(packet, pos)
                if after != end:
                    raise ValueError('invalid PTR length')
                if value[1:] != SERVICE:
                    value = None
            elif kind in (SRV, TXT) and owner[1:] == SERVICE:
                if kind == SRV:
                    if size < 7:
                        raise ValueError('invalid SRV length')
                    port = struct.unpack_from('!H', packet, pos + 4)[0]
                    target, after = read_name(packet, pos + 6)
                    if after != end:
                        raise ValueError('invalid SRV target length')
                    value = (port, target) if port else None
                else:
                    value = packet[pos:end]
            elif kind == A and len(owner) == 2 and owner[1] == b'local' and size == 4:
                if any(packet[pos:end]):
                    value = socket.inet_ntoa(packet[pos:end])
        if value is not None:
            records.append((owner, kind, ttl, bool(category & 0x8000), value))
        pos = end
    return records


def text_fields(raw):
    """Decode the service's name, optional run epoch, and SSH key fingerprint."""
    fields = {}
    pos = 0
    while pos < len(raw):
        end = pos + 1 + raw[pos]
        if end > len(raw):
            return None
        key, sep, value = raw[pos + 1:end].partition(b'=')
        fields.setdefault(key.lower(), value if sep else b'')
        pos = end
    name = fields.get(b'name', b'')
    fingerprint = fields.get(b'fp', b'')
    run = fields.get(b'run')
    if not LABEL.fullmatch(name) or not FINGERPRINT.fullmatch(fingerprint):
        return None
    # Canonical base64 omits the padding in OpenSSH's fingerprint display.
    encoded = fingerprint[7:]
    if base64.b64encode(base64.b64decode(encoded + b'=')).rstrip(b'=') != encoded:
        return None
    if run is not None and (not RUN.fullmatch(run) or int(run, 16) == 0):
        return None
    return name.decode('ascii'), int(run, 16) if run else None, fingerprint.decode('ascii')


@dataclass(frozen=True)
class Board:
    name: str
    run: int | None
    fingerprint: str
    port: int
    addresses: tuple[str, ...]


class Records:
    """An in-memory DNS record cache for one browse on one link."""

    def __init__(self):
        self.sets = {}

    def update(self, packet, now):
        try:
            records = read_response(packet)
        except (ValueError, struct.error):
            return
        for owner, kind, ttl, flush, value in records:
            group = self.sets.setdefault((owner, kind), {})
            if not ttl:
                if value in group:
                    received, ttl, expires = group[value]
                    group[value] = received, ttl, min(expires, now + 1)
                continue
            if flush:
                # RFC 6762 §10.2 preserves records received in the last
                # second because one RRset can arrive in several packets.
                for old, (received, length, expires) in group.items():
                    if old != value and received <= now - 1:
                        group[old] = received, length, min(expires, now + 1)
            group[value] = now, ttl, now + ttl

    def expire(self, now):
        self.sets = {key: live for key, group in self.sets.items()
                     if (live := {value: times for value, times in group.items() if times[2] > now})}

    def get(self, owner, kind):
        return self.sets.get((owner, kind), {})

    def scan(self):
        """Return complete boards and the queries needed to complete partial records."""
        boards, missing = [], [(SERVICE, PTR)]
        for instance in self.get(SERVICE, PTR):
            servers, texts = self.get(instance, SRV), self.get(instance, TXT)
            missing.extend((instance, kind) for kind, group in ((SRV, servers), (TXT, texts)) if not group)
            if len(servers) != 1:
                continue
            port, target = next(iter(servers))
            if len(target) != 2 or target[1] != b'local':
                continue
            addresses = self.get(target, A)
            if not addresses:
                missing.append((target, A))
            if len(texts) != 1 or not addresses:
                continue
            fields = text_fields(next(iter(texts)))
            if fields is not None and fields[0].lower().encode('ascii') == target[0]:
                boards.append(Board(*fields, port, tuple(sorted(addresses))))
        return boards, missing

    def query(self, owner, kind, now):
        # Pending SRV/TXT/A questions have no known answers. Suppress a
        # repeated PTR answer only while at least half of its lifetime remains.
        question = encode_name(owner) + struct.pack('!HH', kind, 1)
        answers = []
        size = HEADER.size + len(question)
        if kind == PTR:
            for value, (_, ttl, expires) in self.get(owner, kind).items():
                remaining = int(expires - now)
                if 2 * remaining < ttl:
                    continue
                body = encode_name(value)
                # The answer owner compresses to the question at offset 12.
                answer = b'\xc0\x0c' + RR.pack(PTR, 1, remaining, len(body)) + body
                # Fit an Ethernet IPv4/UDP payload (RFC 6762 §17).
                if size + len(answer) > 1500 - 20 - 8:
                    break
                answers.append(answer)
                size += len(answer)
        return HEADER.pack(0, 0, 1, len(answers), 0, 0) + question + b''.join(answers)


def multicast_socket():
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, 'SO_REUSEPORT'):
            udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        udp.bind(('', GROUP[1]))
        udp.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(GROUP[0]) + bytes(4))
        udp.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
        return udp
    except OSError:
        udp.close()
        raise


def browse(seconds=BROWSE_SECONDS, select=None, ended=None):
    """Snapshot all boards, or return early when select(board list) matches.

    An optional ended predicate tests whether a queued run has already
    completed. It raises an explanatory error when there is nothing to join.
    """
    cache, retries = Records(), {}
    start = time.monotonic()
    deadline = start + seconds
    # RFC 6762 §5.2 staggers the first query when several browsers start.
    first = start + random.uniform(0.020, 0.120)
    with multicast_socket() as udp:
        while True:
            if ended:
                ended()
            now = time.monotonic()
            cache.expire(now)
            boards, questions = cache.scan()
            if select is not None and (match := select(boards)) is not None:
                return match
            if now >= deadline:
                return boards if select is None else None
            wake = deadline
            for question in set(questions):
                at, interval = retries.get(question, (first, 1))
                if now >= at:
                    udp.sendto(cache.query(*question, now), GROUP)
                    at = now + interval
                    retries[question] = at, interval * 2
                wake = min(wake, at)
            if ended:
                wake = min(wake, now + 0.5)  # The board queue's watch interval.
            udp.settimeout(wake - now)
            try:
                packet, source = udp.recvfrom(PACKET_BYTES)
            except TimeoutError:
                continue
            if source[1] == GROUP[1]:
                cache.update(packet, time.monotonic())
