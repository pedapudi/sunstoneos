"""One OS shell command over USB0 (SS_HOST_CONSOLE_OP, include/sunstone_host.h).

An OS image enumerates USB0 with the ROM's IDs 1f3a:efe8, because the host's access rule
grants only those IDs on a board's port (tools/usb-access.py session_rule). bcdDevice 0x0100 tells it from the ROM's FEL
device, 0x02b3 (usb-access.py discover()). The client opens the device, resets the channel with the vendor control
request, drains what an earlier client left on the IN endpoint, sends the command line and reads frames until the command
finishes.

Used by tools/sunstone.py (usb run) and tools/board.py (--usb0-run). The caller holds the port's board lock; nothing here
opens a device other than the node it is given.

USB safety (tools/usb_guard.py, after the owner's mimus project): the first transfer that fails, other than a bulk read
that simply found no frame yet, ends the channel; nothing is sent on that handle again, not even the closing channel
reset. A device that left the bus (ENODEV, a changed device node) raises Gone. One whose control or OUT transfer timed
out or failed with a protocol error (ETIMEDOUT, EPROTO, EPIPE, EIO) raises Unresponsive: it no longer answers its host,
and every further attempt is another failing transfer through the controller, so nothing retries it."""
from pathlib import Path
import errno
import os
import re
import struct
import time

ROOT = Path(__file__).resolve().parents[1]
VENDOR, PRODUCT = 0x1f3a, 0xefe8
OS_REVISION = '0100'    # apps/os/usb0_service.h USB0_BCD
OUT_ENDPOINT, IN_ENDPOINT = 0x02, 0x81
REQUEST = struct.Struct('<BBHIQ')       # struct ss_host_request (include/sunstone_app.h)
FRAME = struct.Struct('<8I2Q16s')        # struct ss_host_frame (include/sunstone_host.h)
REPLY_BYTES = 4096                       # the payload a reply may carry; the OS sends less when its page is smaller
DRAIN_MS = 50                            # one IN read that finds nothing ends the drain


def header_constant(name):
    text = (ROOT / 'include/sunstone_host.h').read_text()
    return int(re.search(r'^#define %s (?:UINT32_C\()?(0x[0-9a-fA-F]+|[0-9]+)u?\)?' % name, text, re.M).group(1), 0)


CONSOLE_OP, RUN = header_constant('SS_HOST_CONSOLE_OP'), header_constant('SS_HOST_CONSOLE_RUN')
RESULT_OP, MEMORY_OP = header_constant('SS_HOST_RESULT_OP'), header_constant('SS_HOST_MEMORY_OP')
# struct ss_result (include/sunstone_app.h): magic, version, bytes, epoch, generation, status, payload_bytes; the status
# values of apps/os/host.py.
RESULT_HEADER = struct.Struct('<7Q')
RESULT_FINISHED, RESULT_FAILED = 1, 2
POLL_S = 0.1
# libusb learns of a new device from udev's event, on its own thread, after the kernel has created the device node: a
# node found moments after enumeration may not be in libusb's list yet. While the node stays the same device, the client
# asks libusb again; FIND_S bounds that (udev's rules take milliseconds; a second covers a loaded host). A faster boot
# made the window visible: the OS device now enumerates about 1.2 s after the reset.
FIND_S = 1.0
LINE_MAX, REFUSED = header_constant('SS_HOST_CONSOLE_LINE_MAX'), header_constant('SS_HOST_REFUSED')
RESET_REQUEST, FRAME_MAGIC = header_constant('SS_HOST_RESET_REQUEST'), header_constant('SS_FRAME_MAGIC')
OUTPUT, DONE = 0, 1     # SS_HOST_CONSOLE_OUTPUT, SS_HOST_CONSOLE_DONE
# The bulk wait for a frame and the bound of each OUT transfer and control request. A console client that gets no frame
# in one wait asks again; the OS ends a running command whose host has not asked for a wait and a transfer.
TRANSFER_MS = header_constant('SS_HOST_CONSOLE_WAIT_MS')


class Refused(RuntimeError):
    """The OS answered with SS_HOST_REFUSED; the message is its reason."""


class Gone(RuntimeError):
    """The OS device left the bus or its node names another device; the channel is closed."""


class Unresponsive(RuntimeError):
    """A control or OUT transfer timed out or failed: the device does not answer its host. Final."""


UNRESPONSIVE = 'board unresponsive on the USB bus; needs a power cycle'
GONE_ERRNOS = (errno.ENODEV, errno.ENOENT, errno.ESHUTDOWN)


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
        self.node, self.dead = node, None
        self.identity = self.node_identity()
        end = time.monotonic() + FIND_S
        while True:
            self.device = usb.core.find(idVendor=VENDOR, idProduct=PRODUCT, bus=int(node.parent.name), address=int(node.name))
            if (self.device is not None or self.identity is None or self.node_identity() != self.identity
                    or time.monotonic() >= end):
                break
            time.sleep(POLL_S)
        if self.device is None:
            raise Gone('The OS USB device left before it was opened.')
        if '%04x' % self.device.bcdDevice != OS_REVISION:
            raise RuntimeError('The device is not the OS USB device (bcdDevice %04x).' % self.device.bcdDevice)

        def configured():
            try:
                self.device.get_active_configuration()
            except usb.core.USBError as error:
                # PyUSB _ResourceManager.get_active_configuration reports an unset configuration
                # after a successful query. A failed query must end the channel like any other transfer.
                if (error.errno is None and getattr(error, 'backend_error_code', None) is None and
                        error.strerror == 'Configuration not set'):
                    return False
                raise
            return True

        if not self.transfer(configured):
            self.transfer(self.device.set_configuration)
        self.reset()

    def node_identity(self):
        try:
            info = os.stat(self.node)
        except OSError:
            return None
        return (info.st_ino, info.st_rdev)

    def transfer(self, call, *args, read=False):
        """One transfer. A bulk read that found no frame in its wait returns None; any other failure ends the channel."""
        if self.dead:
            raise Gone('The channel already ended: ' + self.dead)
        if self.node_identity() != self.identity:
            self.dead = 'the device node changed'
            raise Gone('The OS USB device left the bus (its device node changed).')
        try:
            return call(*args)
        except self.usb.core.USBTimeoutError as error:
            if read:
                return None
            self.dead = str(error) or type(error).__name__
            raise Unresponsive(f'{UNRESPONSIVE} ({error})') from None
        except self.usb.core.USBError as error:
            self.dead = str(error) or type(error).__name__
            if getattr(error, 'errno', None) in GONE_ERRNOS or getattr(error, 'backend_error_code', None) == -4:
                raise Gone(f'The OS USB device left the bus ({error}).') from None
            raise Unresponsive(f'{UNRESPONSIVE} ({error})') from None

    def reset(self):
        """Reset the channel, then read away anything an earlier client's transfer left on the IN endpoint."""
        self.transfer(self.device.ctrl_transfer, 0x40, RESET_REQUEST, 0, 0, None, TRANSFER_MS)
        self.drained = 0
        self.late_poll = False
        for _ in range(64):
            data = self.transfer(self.device.read, IN_ENDPOINT, FRAME.size + REPLY_BYTES, DRAIN_MS, read=True)
            if data is None:
                return
            self.drained += len(data)
        raise RuntimeError('The IN endpoint kept sending after the channel reset.')

    def send(self, op, flags=0, count=0, offset=0, argument=0, payload=b''):
        data = REQUEST.pack(op, flags, count, offset, argument) + payload
        if self.transfer(self.device.write, OUT_ENDPOINT, data, TRANSFER_MS) != len(data):
            self.dead = 'Incomplete request.'
            raise Unresponsive(f'{UNRESPONSIVE} ({self.dead})')

    def receive(self, op, deadline, again=None):
        """The next frame for OP. The OS replies once output exists; each bulk wait that ends without a frame calls
        AGAIN, which asks again, and DEADLINE bounds the whole wait."""
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError('No reply from the OS before the deadline.')
            data = self.transfer(self.device.read, IN_ENDPOINT, FRAME.size + REPLY_BYTES,
                                 max(1, min(TRANSFER_MS, int(left * 1000))), read=True)
            if data is not None:
                return frame(bytes(data), op)
            if again:
                again()

    def close(self):
        """Release the handle; this sends nothing to the device."""
        self.usb.util.dispose_resources(self.device)


def run(node, line, seconds, output=None, usb=None):
    """Run LINE on the OS at NODE and return (exit status, output bytes). OUTPUT, if given, is called with each piece as
    it arrives. Raises Refused when the OS refuses the line, TimeoutError when SECONDS pass first; the command is then
    ended by a channel reset."""
    data = command_bytes(line)
    deadline = time.monotonic() + seconds
    channel = Channel(node, usb)
    try:
        return run_command(channel, data, deadline, output)
    finally:
        channel.close()


def command_bytes(line):
    data = line.encode() if isinstance(line, str) else bytes(line)
    if not 0 < len(data) <= LINE_MAX:
        raise ValueError('A command line has 1 to %d bytes.' % LINE_MAX)
    return data


def run_command(channel, data, deadline, output=None):
    """Collect a command's output for callers that need the full reply."""
    received = bytearray()

    def collect(payload):
        received.extend(payload)
        if output is not None:
            output(payload)

    status = stream_command(channel, data, deadline, collect)
    return status, bytes(received)


def stream_command(channel, data, deadline, output):
    """Deliver each validated page to output and return the command's exit status."""
    def poll_again():
        # If DONE crossed this poll, a refusal can follow it. Drain before the next command.
        channel.late_poll = True
        channel.send(CONSOLE_OP, 0, REPLY_BYTES)

    if channel.late_poll:
        channel.reset()
    finished = False
    try:
        channel.send(CONSOLE_OP, RUN, REPLY_BYTES, 0, len(data), data)
        received = 0
        while True:
            state, total, offset, payload = channel.receive(CONSOLE_OP, deadline, poll_again)
            if state == REFUSED:
                finished = True
                raise Refused(payload.decode(errors='replace'))
            if offset != received:
                raise ValueError('Output at offset %d follows %d bytes received.' % (offset, received))
            received += len(payload)
            if payload:
                output(payload)
            if state == DONE:
                finished = True
                return total
            channel.send(CONSOLE_OP, 0, REPLY_BYTES)
    finally:
        if not finished and not channel.dead:
            channel.reset()     # End the command. Never reset an ended channel.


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
    """SIZE bytes at physical ADDRESS from a quiescent halt (SS_HOST_MEMORY_OP), one reply page at a time.
    Raises Refused if the halt cannot serve memory or the OS does not map the range as Normal memory."""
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
    """Wait while the halt is in progress. ADDRESS is a mapped word, usually in the result record.
    Propagate a refusal once the OS has finished the halt without establishing retirement."""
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
