"""The host stop of a resident image (SS_HOST_STOP_OP, include/sunstone_session.h; docs/designs/card-boot.md, "The host stop").

A resident image whose session grants usb-device enumerates USB0 as 1f3a:efe8, the boot ROM's IDs, because the host's
access rule grants the runner only those IDs on a board's port (tools/usb-access.py session_rule). bcdDevice 0x0100 and
the product string tell it from the ROM's FEL device (bcdDevice 0x02b3). One 16-byte request with op SS_HOST_STOP_OP and
every other field zero asks the image to stop; its 64-byte header frame answers state 1 (accepted) or 2 (refused). Once
the frame is delivered the OS writes the vendor FEL request to RTC GP2 and ends WDT0 renewal, so the gate's arming resets
the board within its interval and the card gate enters FEL on its request path.

Used by tools/board.py (--resident-hold) and tools/sunstone.py (stop). Opens nothing but the named port's OS device."""
import errno
import os
from pathlib import Path
import re
import struct

ROOT = Path(__file__).resolve().parents[1]
SYS_USB = Path('/sys/bus/usb/devices')
DEV_USB = Path('/dev/bus/usb')
VENDOR, PRODUCT = 0x1f3a, 0xefe8
OS_REVISION, OS_PRODUCT = '0100', 'sunstoneos native OS'   # apps/os/usb0.c, apps/board/usb0_service.h
ROM_REVISION = '02b3'
OUT_ENDPOINT, IN_ENDPOINT = 0x02, 0x81
REQUEST = struct.Struct('<BBHIQ')       # struct ss_host_request (include/sunstone_app.h)
FRAME = struct.Struct('<8I2Q16s')        # struct ss_host_frame (include/sunstone_session.h)
STATES = {1: 'accepted', 2: 'refused'}


def header_constant(name):
    text = (ROOT / 'include/sunstone_session.h').read_text()
    return int(re.search(r'^#define %s (?:UINT32_C\()?(0x[0-9a-fA-F]+)u?\)?' % name, text, re.M).group(1), 16)


STOP_OP, FRAME_MAGIC = header_constant('SS_HOST_STOP_OP'), header_constant('SS_FRAME_MAGIC')


def port_device(port, sys_usb=SYS_USB):
    """What the port holds now: ('os', node), ('fel', node), or (None, None). A device torn down mid-read is absent."""
    device = sys_usb / port
    try:
        ids = tuple(int((device / key).read_text().strip(), 16) for key in ('idVendor', 'idProduct'))
        if ids != (VENDOR, PRODUCT):
            return None, None
        revision = (device / 'bcdDevice').read_text().strip()
        node = DEV_USB / ('%03d' % int((device / 'busnum').read_text())) / ('%03d' % int((device / 'devnum').read_text()))
        if revision == ROM_REVISION:
            return 'fel', node
        product = (device / 'product').read_text().strip() if (device / 'product').exists() else ''
        if revision == OS_REVISION and product == OS_PRODUCT:
            return 'os', node
    except OSError as error:
        if error.errno in (errno.ENOENT, errno.ENODEV):
            return None, None
        raise
    return None, None


def accessible(node):
    return os.access(node, os.R_OK | os.W_OK)


def decode(raw):
    if len(raw) != FRAME.size:
        raise ValueError('The stop reply has %d bytes, not a %d-byte header frame.' % (len(raw), FRAME.size))
    magic, version, state, size, total, offset, storage, op, epoch, generation, _ = FRAME.unpack(raw)
    if magic != FRAME_MAGIC or version != 1 or op != STOP_OP or size or total or offset or state not in STATES:
        raise ValueError('The stop reply is not a stop header frame: %s' % raw.hex())
    return {'state': STATES[state], 'epoch': epoch, 'generation': generation, 'storage': storage, 'frame': raw.hex()}


def request_stop(node, timeout_ms=1000):
    """Send the stop to the OS device at NODE and return its decoded reply. Raises on a transport or framing failure."""
    import usb.core
    bus, address = int(node.parent.name), int(node.name)
    device = usb.core.find(idVendor=VENDOR, idProduct=PRODUCT, bus=bus, address=address)
    if device is None:
        raise RuntimeError('The OS USB device left before the stop request.')
    if '%04x' % device.bcdDevice != OS_REVISION:
        raise RuntimeError('The device is not the OS USB device (bcdDevice %04x); no stop was sent.' % device.bcdDevice)
    request = REQUEST.pack(STOP_OP, 0, 0, 0, 0)
    try:
        if device.write(OUT_ENDPOINT, request, timeout=timeout_ms) != len(request):
            raise RuntimeError('Incomplete stop request.')
        return decode(bytes(device.read(IN_ENDPOINT, FRAME.size, timeout=timeout_ms)))
    finally:
        import usb.util
        usb.util.dispose_resources(device)
