"""One OS shell command over USB0 (SS_HOST_CONSOLE_OP, include/sunstone_session.h).

An OS image whose session grants usb-device enumerates USB0 with the ROM's IDs 1f3a:efe8, because the host's access rule
grants only those IDs on a board's port (tools/usb-access.py session_rule). bcdDevice 0x0100 tells it from the ROM's FEL
device, 0x02b3 (usb-access.py discover()). The client opens the device, resets the channel with the vendor control
request, drains what an earlier client left on the IN endpoint, sends the command line and reads frames until the command
finishes.

Used by tools/sunstone.py (usb run) and tools/board.py (--usb0-run). The caller holds the port's board lock; nothing here
opens a device other than the node it is given."""
from pathlib import Path
import re
import struct
import time

ROOT = Path(__file__).resolve().parents[1]
VENDOR, PRODUCT = 0x1f3a, 0xefe8
OS_REVISION = '0100'    # apps/board/usb0_service.h USB0_BCD
OUT_ENDPOINT, IN_ENDPOINT = 0x02, 0x81
REQUEST = struct.Struct('<BBHIQ')       # struct ss_host_request (include/sunstone_app.h)
FRAME = struct.Struct('<8I2Q16s')        # struct ss_host_frame (include/sunstone_session.h)
REPLY_BYTES = 4096                       # the payload a reply may carry; the OS sends less when its page is smaller
DRAIN_MS = 50                            # one IN read that finds nothing ends the drain


def header_constant(name):
    text = (ROOT / 'include/sunstone_session.h').read_text()
    return int(re.search(r'^#define %s (?:UINT32_C\()?(0x[0-9a-fA-F]+|[0-9]+)u?\)?' % name, text, re.M).group(1), 0)


CONSOLE_OP, RUN = header_constant('SS_HOST_CONSOLE_OP'), header_constant('SS_HOST_CONSOLE_RUN')
RESULT_OP, MEMORY_OP = header_constant('SS_HOST_RESULT_OP'), header_constant('SS_HOST_MEMORY_OP')
# struct ss_result (include/sunstone_app.h): magic, version, bytes, epoch, generation, status, payload_bytes; the status
# values of apps/os/host.py.
RESULT_HEADER = struct.Struct('<7Q')
RESULT_FINISHED, RESULT_FAILED = 1, 2
POLL_S = 0.1
LINE_MAX, REFUSED = header_constant('SS_HOST_CONSOLE_LINE_MAX'), header_constant('SS_HOST_REFUSED')
RESET_REQUEST, FRAME_MAGIC = header_constant('SS_HOST_RESET_REQUEST'), header_constant('SS_FRAME_MAGIC')
OUTPUT, DONE = 0, 1     # SS_HOST_CONSOLE_OUTPUT, SS_HOST_CONSOLE_DONE
# The bulk wait for a frame and the bound of each OUT transfer and control request. A console client that gets no frame
# in one wait asks again; the OS ends a running command whose host has not asked for a wait and a transfer.
TRANSFER_MS = header_constant('SS_HOST_CONSOLE_WAIT_MS')


class Refused(RuntimeError):
    """The OS answered with SS_HOST_REFUSED; the message is its reason."""


def frame(raw, op):
    """Decode one reply: (state, total, offset, payload). Raises ValueError for anything but a frame for OP."""
    if len(raw) < FRAME.size:
        raise ValueError('A %d-byte reply is shorter than the frame header.' % len(raw))
    magic, version, state, size, total, offset, _, actual, _, _, _ = FRAME.unpack_from(raw)
    if magic != FRAME_MAGIC or version != 1 or actual != op or size != len(raw) - FRAME.size or state not in (OUTPUT, DONE, REFUSED):
        raise ValueError('Not a frame for op 0x%x: %s' % (op, raw[:FRAME.size].hex()))
    return state, total, offset, raw[FRAME.size:]


class Channel:
    """The OS device at NODE, opened, configured and reset (SS_HOST_RESET_REQUEST)."""

    def __init__(self, node, usb=None):
        if usb is None:
            import usb.core
            import usb.util
        self.usb = usb
        self.device = usb.core.find(idVendor=VENDOR, idProduct=PRODUCT, bus=int(node.parent.name), address=int(node.name))
        if self.device is None:
            raise RuntimeError('The OS USB device left before it was opened.')
        if '%04x' % self.device.bcdDevice != OS_REVISION:
            raise RuntimeError('The device is not the OS USB device (bcdDevice %04x).' % self.device.bcdDevice)
        try:
            self.device.get_active_configuration()
        except usb.core.USBError:
            self.device.set_configuration()
        self.reset()

    def reset(self):
        """Reset the channel, then read away anything an earlier client's transfer left on the IN endpoint."""
        self.device.ctrl_transfer(0x40, RESET_REQUEST, 0, 0, None, TRANSFER_MS)
        self.drained = 0
        for _ in range(64):
            try:
                self.drained += len(self.device.read(IN_ENDPOINT, FRAME.size + REPLY_BYTES, DRAIN_MS))
            except self.usb.core.USBTimeoutError:
                return
        raise RuntimeError('The IN endpoint kept sending after the channel reset.')

    def send(self, op, flags=0, count=0, offset=0, argument=0, payload=b''):
        data = REQUEST.pack(op, flags, count, offset, argument) + payload
        if self.device.write(OUT_ENDPOINT, data, TRANSFER_MS) != len(data):
            raise RuntimeError('Incomplete request.')

    def receive(self, op, deadline, again=None):
        """The next frame for OP. The OS replies once output exists; each bulk wait that ends without a frame calls
        AGAIN, which asks again, and DEADLINE bounds the whole wait."""
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError('No reply from the OS before the deadline.')
            try:
                return frame(bytes(self.device.read(IN_ENDPOINT, FRAME.size + REPLY_BYTES,
                                                    max(1, min(TRANSFER_MS, int(left * 1000))))), op)
            except self.usb.core.USBTimeoutError:
                if again:
                    again()

    def close(self):
        self.usb.util.dispose_resources(self.device)


def run(node, line, seconds, output=None, usb=None):
    """Run LINE on the OS at NODE and return (exit status, output bytes). OUTPUT, if given, is called with each piece as
    it arrives. Raises Refused when the OS refuses the line, TimeoutError when SECONDS pass first; the command is then
    ended by a channel reset."""
    data = line.encode() if isinstance(line, str) else bytes(line)
    if not 0 < len(data) <= LINE_MAX:
        raise ValueError('A command line has 1 to %d bytes.' % LINE_MAX)
    deadline = time.monotonic() + seconds
    channel = Channel(node, usb)
    finished = False
    try:
        channel.send(CONSOLE_OP, RUN, REPLY_BYTES, 0, len(data), data)
        received = bytearray()
        while True:
            state, total, offset, payload = channel.receive(
                CONSOLE_OP, deadline, lambda: channel.send(CONSOLE_OP, 0, REPLY_BYTES))
            if state == REFUSED:
                finished = True
                raise Refused(payload.decode(errors='replace'))
            if offset != len(received):
                raise ValueError('Output at offset %d follows %d bytes received.' % (offset, len(received)))
            received += payload
            if output and payload:
                output(payload)
            if state == DONE:
                finished = True
                return total, bytes(received)
            channel.send(CONSOLE_OP, 0, REPLY_BYTES)
    finally:
        try:
            if not finished:
                channel.reset()     # End the command; the next client would reset anyway.
        finally:
            channel.close()


def result_status(channel, deadline):
    """Poll SS_HOST_RESULT_OP until the OS reports its result ready (the application finished or failed) and return the
    record's status (RESULT_FINISHED or RESULT_FAILED); None when DEADLINE (time.monotonic) passes first."""
    while time.monotonic() < deadline:
        channel.send(RESULT_OP, 0, RESULT_HEADER.size, 0, 0)
        state, _, _, payload = channel.receive(RESULT_OP, deadline)
        if state == REFUSED:
            raise Refused(payload.decode(errors='replace'))
        if state == DONE:
            if len(payload) < RESULT_HEADER.size:
                raise ValueError('The result reply is shorter than the record header.')
            return RESULT_HEADER.unpack_from(payload)[5]
        time.sleep(POLL_S)
    return None


def read_memory(channel, address, size, deadline):
    """SIZE bytes at physical ADDRESS from a halted OS (SS_HOST_MEMORY_OP), one reply page at a time. Raises Refused when
    the OS refuses (not halted, or memory it does not map as Normal)."""
    data = bytearray()
    while len(data) < size:
        count = min(REPLY_BYTES, size - len(data))
        channel.send(MEMORY_OP, 0, count, 0, address + len(data))
        state, total, _, payload = channel.receive(MEMORY_OP, deadline)
        if state == REFUSED:
            raise Refused(payload.decode(errors='replace'))
        if not payload or len(payload) != total or len(payload) > count:
            raise ValueError('Memory reply of %d bytes for a %d-byte request.' % (len(payload), count))
        data += payload
    return bytes(data)


def await_halt(channel, address, deadline):
    """Wait until the OS has halted: it serves memory reads only then. ADDRESS is any word it maps (the result record)."""
    while True:
        try:
            read_memory(channel, address, 8, deadline)
            return
        except Refused as error:
            if 'halted' not in str(error) or time.monotonic() >= deadline:
                raise
        time.sleep(POLL_S)


def request(node, op, seconds, usb=None):
    """Send the header-only application request OP (below SS_HOST_OS_FIRST) and return its reply's state and payload."""
    if not 0 <= op < 0x80:
        raise ValueError('An application request is below 0x80.')
    channel = Channel(node, usb)
    try:
        channel.send(op)
        state, _, _, payload = channel.receive(op, time.monotonic() + seconds)
        return state, payload
    finally:
        channel.close()


def refused(node, op=0xff, seconds=2, usb=None):
    """Send a request the OS must refuse (op 0xff names no operation) and return its reason."""
    channel = Channel(node, usb)
    try:
        channel.send(op)
        state, _, _, payload = channel.receive(op, time.monotonic() + seconds)
        if state != REFUSED:
            raise ValueError('The OS answered op 0x%x with state %d, not a refusal.' % (op, state))
        return payload.decode(errors='replace')
    finally:
        channel.close()
