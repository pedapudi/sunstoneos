#!/usr/bin/env python3
"""FEL discovery while a board re-enumerates.

The kernel removes a USB device's sysfs directory in steps. Between reading
idVendor and devnum, an attribute read can fail with ENODEV (device torn down)
or ENOENT (directory gone). discover() must report the board as absent so the
runner's wait loop keeps polling. Any other error must still propagate.
A resident image's USB0 device has the ROM's IDs with bcdDevice 0100
(tools/host_stop.py); discover() must not take it for FEL, and
host_stop.port_device() must tell the two apart.
"""
import argparse
import errno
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
scratch.mkdir()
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

    spec = importlib.util.spec_from_file_location('discover_host_stop', ROOT/'tools/host_stop.py')
    stopper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(stopper)
    assert stopper.port_device('3-1', sys_usb)[0] == 'fel'
    (device/'bcdDevice').write_text('0100\n')
    (device/'product').write_text('sunstoneos native OS\n')
    try:
        access.discover('3-1')
    except ValueError as error:
        assert 'found 0' in str(error)
    else:
        raise AssertionError('the OS USB0 device was taken for FEL')
    assert stopper.port_device('3-1', sys_usb)[0] == 'os'
    (device/'product').write_text('another device\n')
    assert stopper.port_device('3-1', sys_usb) == (None, None)

    # The stop exchange: one 16-byte request with only the op set, one 64-byte header frame back.
    import struct
    import sys
    import types
    frame = lambda state, op=stopper.STOP_OP, size=0: stopper.FRAME.pack(stopper.FRAME_MAGIC, 1, state, size, 0, 0, 3, op, 17, 21, bytes(16))
    sent = []
    class Device:
        bcdDevice = 0x0100
        reply = frame(1)
        def write(self, endpoint, data, timeout):
            sent.append((endpoint, bytes(data)))
            return len(data)
        def read(self, endpoint, size, timeout):
            assert endpoint == stopper.IN_ENDPOINT and size == stopper.FRAME.size
            return self.reply
    fake = Device()
    usb = types.ModuleType('usb')
    usb.core = types.SimpleNamespace(find=lambda **match: fake if (match['bus'], match['address']) == (3, 119) else None)
    usb.util = types.SimpleNamespace(dispose_resources=lambda device: None)
    saved = {name: sys.modules.get(name) for name in ('usb', 'usb.core', 'usb.util')}
    sys.modules.update({'usb': usb, 'usb.core': usb.core, 'usb.util': usb.util})
    try:
        node = scratch/'dev'/'003'/'119'
        reply = stopper.request_stop(node)
        assert reply['state'] == 'accepted' and reply['epoch'] == 17 and reply['generation'] == 21, reply
        assert sent == [(stopper.OUT_ENDPOINT, struct.pack('<BBHIQ', 0x81, 0, 0, 0, 0))], sent
        fake.reply = frame(2)
        assert stopper.request_stop(node)['state'] == 'refused'
        for bad in (frame(1, op=0x80), frame(3), frame(1, size=4), frame(1)[:32]):
            fake.reply = bad
            try:
                stopper.request_stop(node)
            except ValueError:
                pass
            else:
                raise AssertionError('a malformed stop reply was accepted')
        fake.bcdDevice, sent[:] = 0x02b3, []
        try:
            stopper.request_stop(node)
        except RuntimeError:
            assert not sent
        else:
            raise AssertionError('a stop was sent to the FEL device')
    finally:
        for name, module in saved.items():
            if module is None:
                sys.modules.pop(name, None)
            else:
                sys.modules[name] = module
print('PASS usb-access-discover: ENODEV and ENOENT during re-enumeration read as absent; other errors propagate; '
      'the OS USB0 device is not FEL; the stop exchange is framed')
