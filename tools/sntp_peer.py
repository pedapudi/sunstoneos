#!/usr/bin/env python3
"""An SNTP server on a high port, serving this host's clock to a board run (docs/designs/wall-clock.md).

The board takes this host and port as its time server from DHCP option 42 or the card's file /sunstone/time, one line
"a.b.c.d port" (apps/os/radio.c). Each request in
client mode gets a server reply (RFC 4330 5): version as asked, stratum, root delay, root dispersion, reference
identifier and leap indicator from chrony's tracking (chronyc -c tracking), so the board's error bound covers this
host's own distance from UTC. The receive time is the kernel's time stamp of the datagram (SO_TIMESTAMPNS) and the
transmit time is taken just before the reply is sent, both from CLOCK_REALTIME, which chrony disciplines.

--out writes one JSON record: per request its arrival order, the request's transmit field (the board's random number,
which it checks as the reply's origin), the receive and transmit times in nanoseconds since 1970, and chrony's tracking
at the time. It holds no address. The server stops after --count requests or --wait seconds."""
import argparse
import json
import socket
import struct
import subprocess
import time

NTP_UNIX_SECONDS = 2208988800
SO_TIMESTAMPNS = getattr(socket, 'SO_TIMESTAMPNS', 35)
# Python's clock reads and the kernel's time stamps resolve well below a microsecond: 2^-20 s.
PRECISION = -20


def tracking():
    """chrony's stratum, root delay and dispersion (seconds), reference identifier and leap status, or None."""
    try:
        fields = subprocess.run(['chronyc', '-c', 'tracking'], capture_output=True, text=True, check=True,
                                timeout=5).stdout.strip().split(',')
        return {'refid': int(fields[0], 16), 'stratum': int(fields[2]), 'system_offset': abs(float(fields[4])),
                'root_delay': float(fields[10]), 'root_dispersion': float(fields[11]), 'leap': fields[13]}
    except (OSError, subprocess.SubprocessError, ValueError, IndexError):
        return None


def ntp(ns):
    seconds, rest = divmod(ns, 1000000000)
    return struct.pack('>II', (seconds + NTP_UNIX_SECONDS) & 0xffffffff, (rest << 32) // 1000000000)


def short(seconds):
    return struct.pack('>I', min(int(seconds * 65536), 0xffffffff))


def reply(request, received_ns, state):
    leap = 0 if state['leap'] == 'Normal' else 3
    version = request[0] >> 3 & 7
    # The system clock's own offset from chrony's estimate adds to the dispersion.
    header = struct.pack('>BBbb', leap << 6 | version << 3 | 4, min(state['stratum'] + 1, 15), 6, PRECISION)
    reference = ntp(received_ns - 1000000000)
    body = (short(state['root_delay']) + short(state['root_dispersion'] + state['system_offset']) +
            struct.pack('>I', state['refid']) + reference + request[40:48] + ntp(received_ns))
    return header + body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=41730)
    parser.add_argument('--count', type=int, default=16, help='requests to answer before stopping')
    parser.add_argument('--wait', type=float, default=600, help='seconds before stopping')
    parser.add_argument('--out', required=True)
    args = parser.parse_args()
    state = tracking()
    if state is None:
        raise SystemExit('chronyc tracking is not available: the reply would carry no distance from UTC')
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
    sock.bind(('0.0.0.0', args.port))
    # The reference identifier is chrony's upstream server's address: it goes to the board, not into the record.
    kept = lambda tracked: {k: v for k, v in tracked.items() if k != 'refid'}
    record = {'port': args.port, 'started_ns': time.time_ns(), 'tracking': [kept(state)], 'requests': []}
    end = time.monotonic() + args.wait
    while len(record['requests']) < args.count and time.monotonic() < end:
        sock.settimeout(max(0.1, end - time.monotonic()))
        try:
            data, ancillary, _, source = sock.recvmsg(512, socket.CMSG_SPACE(16))
        except socket.timeout:
            break
        received = next((struct.unpack('=qq', d[:16]) for level, kind, d in ancillary
                         if level == socket.SOL_SOCKET and kind == SO_TIMESTAMPNS), None)
        received_ns = received[0] * 1000000000 + received[1] if received else time.time_ns()
        if len(data) < 48 or data[0] & 7 != 3:
            continue
        if time.monotonic() - record.get('tracked', 0) > 16:
            state = tracking() or state
            record['tracking'].append(kept(state))
            record['tracked'] = time.monotonic()
        answer = reply(data, received_ns, state)
        transmit_ns = time.time_ns()
        sock.sendto(answer + ntp(transmit_ns), source)
        record['requests'].append({'index': len(record['requests']), 'nonce': data[40:48].hex(),
                                   'receive_ns': received_ns, 'transmit_ns': transmit_ns,
                                   'kernel_stamp': received is not None})
    record.pop('tracked', None)
    with open(args.out, 'w') as f:
        json.dump(record, f, indent=1)
    print('answered %d requests' % len(record['requests']))


if __name__ == '__main__':
    main()
