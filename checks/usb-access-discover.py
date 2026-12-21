#!/usr/bin/env python3
"""FEL discovery while a board re-enumerates.

The kernel removes a USB device's sysfs directory in steps. Between reading
idVendor and devnum, an attribute read can fail with ENODEV (device torn down)
or ENOENT (directory gone). discover() must report the board as absent so the
runner's wait loop keeps polling. Any other error must still propagate.
An OS image's USB0 device has the ROM's IDs with bcdDevice 0100; discover()
must not take it for FEL, and finds it only when asked for that revision or
for either device (the access actions, which the session rule serves for both).
The USB0 console client (tools/usb0_console.py) resets the channel on open,
drains stale IN data, follows the output frames to the exit status, and
reports a refusal. Its first failed transfer ends the channel with nothing sent after it.
"""
import argparse
import errno
import os
import importlib.util
import pathlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('discover_access', ROOT/'tools/usb-access.py')
access = importlib.util.module_from_spec(spec)
spec.loader.exec_module(access)

parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
parser.add_argument('--output', type=Path, required=True, help='new directory for the fixture sysfs tree')
scratch = parser.parse_args().output
scratch.mkdir(parents=True)
if True:
    sys_usb = scratch/'sys'
    device = sys_usb/'3-1'
    device.mkdir(parents=True)
    for name, value in (('idVendor', '1f3a'), ('idProduct', 'efe8'), ('bcdDevice', '02b3'), ('busnum', '3'), ('devnum', '119')):
        (device/name).write_text(value + '\n')
    access.SYS_USB = sys_usb
    access.DEV_USB = scratch/'dev'
    access.board_lock_path = lambda port: None

    assert access.discover('3-1') == access.DEV_USB/'003/119'

    original = pathlib.Path.read_text
    for code in (errno.ENODEV, errno.ENOENT, errno.EIO):
        def failing(self, *args, code=code, **kwargs):
            if self.name == 'devnum':
                raise OSError(code, 'injected')
            return original(self, *args, **kwargs)
        pathlib.Path.read_text = failing
        try:
            access.discover('3-1')
        except ValueError as error:
            assert code in (errno.ENODEV, errno.ENOENT), f'errno {code} was treated as absence'
            assert 'found 0' in str(error)
        except OSError as error:
            assert code == errno.EIO and error.errno == errno.EIO, error
        else:
            raise AssertionError(f'errno {code} produced a device')
        finally:
            pathlib.Path.read_text = original

    assert access.discover('3-1') == access.DEV_USB/'003/119'

    # The OS device on the same port: not FEL, found only by its own revision.
    (device/'bcdDevice').write_text('0100\n')
    try:
        access.discover('3-1')
    except ValueError as error:
        assert 'found 0' in str(error)
    else:
        raise AssertionError('the OS USB0 device was taken for FEL')
    assert access.discover('3-1', revision=access.OS_REVISION) == access.DEV_USB/'003/119'
    # One board in FEL and one running the OS: discovery without a port still finds the one FEL device.
    other = sys_usb/'3-3'
    other.mkdir()
    for name, value in (('idVendor', '1f3a'), ('idProduct', 'efe8'), ('bcdDevice', '02b3'), ('busnum', '3'), ('devnum', '7')):
        (other/name).write_text(value + '\n')
    access.selected_port = lambda port: port
    assert access.discover() == access.DEV_USB/'003/007'
    assert access.discover(revision=access.OS_REVISION) == access.DEV_USB/'003/119'
    # The access actions (enable-session, status, check-session, grant) take either device: the OS device on 3-1,
    # the FEL device on 3-3, and with both boards attached a port is required.
    assert access.discover('3-1', access.EITHER) == access.DEV_USB/'003/119'
    assert access.discover('3-3', access.EITHER) == access.DEV_USB/'003/007'
    try:
        access.discover(None, access.EITHER)
    except ValueError as error:
        assert 'FEL or OS USB0' in str(error) and 'found 2' in str(error), error
    else:
        raise AssertionError('two boards gave one access target')

    # The console client against a model of the OS channel (include/sunstone_host.h SS_HOST_CONSOLE_OP).
    import struct
    import types
    spec = importlib.util.spec_from_file_location('discover_console', ROOT/'tools/usb0_console.py')
    console = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(console)

    class Timeout(Exception):
        pass

    class Device:
        bcdDevice = 0x0100
        def __init__(self):
            self.inbound, self.events, self.pieces = [b'stale reply of an earlier client'], [], []
            self.slow = False
        configuration_error = None
        def get_active_configuration(self):
            if self.configuration_error:
                self.events.append('query')
                raise self.configuration_error
            return 1
        def set_configuration(self):
            self.events.append('configure')
        def ctrl_transfer(self, request_type, request, value, index, data, timeout):
            assert (request_type, request, value, index, data) == (0x40, console.RESET_REQUEST, 0, 0, None)
            self.events.append('reset')
            self.pieces = []      # The OS drops its replies; what the host controller holds stays in inbound.
        def reply(self, state, op, payload=b'', total=0, offset=0):
            self.pieces.append(console.FRAME.pack(console.FRAME_MAGIC, 1, state, len(payload), total, offset, 0, op, 5, 6,
                                                  bytes(16)) + payload)
        def write(self, endpoint, data, timeout):
            assert endpoint == console.OUT_ENDPOINT
            op, flags, count, offset, argument = console.REQUEST.unpack_from(data)
            line = data[console.REQUEST.size:]
            self.events.append((op, flags, count, offset, argument, line))
            if op != console.CONSOLE_OP:
                self.reply(console.REFUSED, op, b'unknown operation')
            elif flags == console.RUN and line == b'info':
                assert argument == len(line) and count == console.REPLY_BYTES
                self.reply(console.OUTPUT, op, b'first ')
            elif flags == console.RUN and line == b'slow':
                self.slow = True    # no output within the host's bulk wait
            elif flags == console.RUN:
                self.reply(console.REFUSED, op, b'no such command')
            elif self.slow:
                self.slow = False
                self.reply(console.DONE, op, b'late', total=0)
            else:
                self.reply(console.DONE, op, b'second', total=3, offset=6)
            return len(data)
        def read(self, endpoint, size, timeout):
            assert endpoint == console.IN_ENDPOINT and size == console.FRAME.size + console.REPLY_BYTES
            assert timeout <= console.TRANSFER_MS, timeout   # one bulk wait at most (SS_HOST_CONSOLE_WAIT_MS)
            if self.inbound:
                return self.inbound.pop(0)
            if self.pieces:
                return self.pieces.pop(0)
            raise Timeout()
    fake = Device()
    usb = types.SimpleNamespace(core=types.SimpleNamespace(
        find=lambda **match: fake if (match['bus'], match['address']) == (3, 119) else None,
        USBError=OSError, USBTimeoutError=Timeout), util=types.SimpleNamespace(dispose_resources=lambda device: None))
    node = access.DEV_USB/'003/119'
    pieces = []
    assert console.run(node, 'info', 2, output=pieces.append, usb=usb) == (3, b'first second')
    assert pieces == [b'first ', b'second'] and not fake.inbound, (pieces, fake.inbound)
    assert fake.events[0] == 'reset' and fake.events[1][:5] == (console.CONSOLE_OP, console.RUN, console.REPLY_BYTES, 0, 4)
    assert fake.events[2][:3] == (console.CONSOLE_OP, 0, console.REPLY_BYTES) and len(fake.events) == 3, fake.events
    # A command with no output for a bulk wait: the client asks again, which tells the OS its host is still there.
    fake.events = []
    assert console.run(node, 'slow', 3, usb=usb) == (0, b'late')
    assert [e[:3] for e in fake.events[1:]] == [(console.CONSOLE_OP, console.RUN, console.REPLY_BYTES),
                                                (console.CONSOLE_OP, 0, console.REPLY_BYTES)], fake.events
    # A renewal poll crossing DONE may leave a refusal queued for the next field.
    import time
    fake.events = []
    channel = console.Channel(node, usb)
    try:
        assert console.run_command(channel, b'slow', time.monotonic() + 3) == (0, b'late')
        fake.reply(console.REFUSED, console.CONSOLE_OP, b'no command is running')
        for _ in range(2):
            assert console.run_command(channel, b'info', time.monotonic() + 3) == (3, b'first second')
        assert fake.events.count('reset') == 2
    finally:
        channel.close()
    try:
        console.run(node, 'frobnicate', 2, usb=usb)
    except console.Refused as error:
        assert str(error) == 'no such command'
    else:
        raise AssertionError('a refusal was not reported')
    assert console.refused(node, usb=usb) == 'unknown operation'
    for line in ('', 'x' * (console.LINE_MAX + 1)):
        try:
            console.run(node, line, 2, usb=usb)
        except ValueError:
            pass
        else:
            raise AssertionError('a line outside 1..LINE_MAX bytes was sent')
    # A reply for another op or with a wrong size is a framing failure, not output.
    good = console.FRAME.pack(console.FRAME_MAGIC, 1, 0, 2, 0, 0, 0, console.CONSOLE_OP, 0, 0, bytes(16)) + b'ok'
    assert console.frame(good, console.CONSOLE_OP) == (0, 0, 0, b'ok')
    for bad in (good[:-1], good[:40], good.replace(struct.pack('<I', console.CONSOLE_OP), struct.pack('<I', 0x80), 1)):
        try:
            console.frame(bad, console.CONSOLE_OP)
        except ValueError:
            pass
        else:
            raise AssertionError('a malformed frame was accepted')
    # A command that outlives its bound: the client resets the channel to end it.
    fake.events = []
    write = Device.write
    Device.write = lambda self, endpoint, data, timeout: len(data)
    try:
        console.run(node, 'info', 0.05, usb=usb)
    except TimeoutError:
        assert fake.events == ['reset', 'reset'], fake.events
    else:
        raise AssertionError('a silent OS did not time out')
    finally:
        Device.write = write
    # A failed configuration query must never trigger a SET_CONFIGURATION on that device.
    for failure, expected in ((OSError(errno.EIO, 'I/O error'), console.Unresponsive),
                              (OSError(errno.ENODEV, 'No such device'), console.Gone),
                              (Timeout(), console.Unresponsive)):
        fake.configuration_error, fake.events = failure, []
        try:
            console.Channel(node, usb)
        except expected:
            assert fake.events == ['query'], fake.events
        else:
            raise AssertionError(f'{failure!r} allowed a configuration write')
    fake.configuration_error, fake.events = OSError(None, 'Configuration not set'), []
    console.Channel(node, usb).close()
    assert fake.events == ['query', 'configure', 'reset'], fake.events
    fake.configuration_error = None
    # USB safety (tools/usb_guard.py): the first failed transfer ends the channel and nothing is sent after it, not even
    # the closing channel reset. An OUT transfer that times out is a device that does not answer (Unresponsive); one
    # that finds the device gone (ENODEV) is Gone; a device node that changes under the channel is Gone before any
    # transfer reaches the new device.
    for failure, expected in ((Timeout(), console.Unresponsive), (OSError(errno.ENODEV, 'No such device'), console.Gone),
                              (OSError(errno.EPROTO, 'Protocol error'), console.Unresponsive),
                              ('short write', console.Unresponsive)):
        fake.events = []
        def failing(self, endpoint, data, timeout, failure=failure):
            self.events.append('write')
            if failure == 'short write':
                return len(data) - 1
            raise failure
        Device.write = failing
        try:
            console.run(node, 'info', 2, usb=usb)
        except expected as error:
            assert fake.events == ['reset', 'write'], (failure, fake.events)
            assert expected is not console.Unresponsive or console.UNRESPONSIVE in str(error), error
        else:
            raise AssertionError(f'{failure!r} did not end the channel')
        finally:
            Device.write = write
    node.parent.mkdir(parents=True, exist_ok=True)
    node.write_bytes(b'')
    # A node that exists before libusb lists its device (udev's event not yet processed) is asked for again, not Gone;
    # one that libusb never lists within FIND_S is Gone.
    late = types.SimpleNamespace(core=types.SimpleNamespace(find=None, USBError=OSError, USBTimeoutError=Timeout),
                                 util=usb.util)
    asked = []
    late.core.find = lambda **match: asked.append(1) or (fake if len(asked) > 2 else None)
    assert console.run(node, 'info', 2, usb=late) == (3, b'first second') and len(asked) == 3, asked
    late.core.find = lambda **match: None
    console.FIND_S, saved = 0.25, console.FIND_S
    try:
        console.run(node, 'info', 2, usb=late)
    except console.Gone:
        pass
    else:
        raise AssertionError('a device libusb never listed was opened')
    finally:
        console.FIND_S = saved
    fake.events = []
    def replaced(self, endpoint, data, timeout):
        self.events.append('write')
        fresh = node.with_name(node.name + '.new')
        fresh.write_bytes(b'')
        os.replace(fresh, node)     # a new inode at the same path: the board re-enumerated and the number was reused
        return len(data)
    Device.write = replaced
    try:
        console.run(node, 'info', 2, usb=usb)
    except console.Gone:
        assert fake.events == ['reset', 'write'], fake.events
    else:
        raise AssertionError('a replaced device node was not noticed')
    finally:
        Device.write = write
        node.unlink()
print('PASS usb-access-discover: ENODEV and ENOENT during re-enumeration read as absent; other errors propagate; '
      'the OS USB0 device is not FEL; the console client resets, drains, follows frames, asks again after each bulk '
      'wait and reports refusals')
