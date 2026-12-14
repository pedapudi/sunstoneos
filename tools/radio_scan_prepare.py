#!/usr/bin/env python3
"""The radio profile and firmware images for the radio owner, as the files of the OS's volume or as session uploads.

volume_files() gives the files an OS run carries under /sunstone/firmware on its volume (the bench volume the runner
builds, tools/board_images.py bench_volume): the fixed 1,872-byte scan profile (version 8) and the four firmware images it
names, of the firmware set the image's catalogue pins. apply() is the older form for a board session: it patches the
session prefix and returns the profile and firmware as uploads at 0x43000000 and from 0x43010000 (apps/os/card.py).

Every offset below is checked against the compiled C layout by checks/radio-scan-profile.py.
"""
import hashlib
import os
import struct
from pathlib import Path

PROFILE_ADDRESS = 0x43000000
PROFILE_BYTES = 1872
FIRMWARE_ADDRESS = 0x43010000
FIRMWARE_STRIDE = 0x10000
FIRMWARE_ROOT = Path.home() / '.cache/sunstoneos/sources/radio'
# The non-H U02 firmware sets (docs/radio-firmware.md): for each, its directory under FIRMWARE_ROOT and its four images
# with the sizes and hashes of a native catalogue (drivers/net/aic8800_firmware.c). An image is given the set whose Wi-Fi
# image hash its catalogue carries, so the runner can serve images built before and after a change of firmware. The
# first set is the one this tree's catalogue pins.
FIRMWARE_SETS = [
    # linux-firmware at 8d279b94, aic/aic8800d80: the Wi-Fi image built on 2025-12-12.
    ('linux-firmware/aic/aic8800d80',
     [('fw_adid_8800d80_u02.bin', 1708, 'a526cbd02fcdc495f049f3ad6b5933cb08cd984b16790c716a060d582fee1a56'),
      ('fw_patch_8800d80_u02.bin', 28468, 'be3d13e5cf1adb18a57dc829da34f6bf9450ace5c92b8d9baa39f55ba310318f'),
      ('fw_patch_table_8800d80_u02.bin', 23272, '6fb9284b3d1d6ba88e1495adce7c2da02c0cc8cd0df83a6ca23c2f8a5f0d8a45'),
      ('fmacfw_8800d80_u02.bin', 332536, 'ea91583a4b0004d8e8e7fb304b49a85df9468ddca42fb52841e37c7bb825de42')]),
    # Orange Pi's firmware repository at dc163b0e: the Wi-Fi image built on 2024-07-03.
    ('firmware/aic8800d80',
     [('fw_adid_8800d80_u02.bin', 1708, 'a526cbd02fcdc495f049f3ad6b5933cb08cd984b16790c716a060d582fee1a56'),
      ('fw_patch_8800d80_u02.bin', 24744, '4ad4eede4d347c45ed61b23508e7843dc884f0e411bf957f95410001d0cfc4d0'),
      ('fw_patch_table_8800d80_u02.bin', 23288, '5ff184105fdc4c4679e026418f4da293efec8df02a3a3ca22cee723c17df4a60'),
      ('fmacfw_8800d80_u02.bin', 341212, '55b5a20865aca7cd2edaae1733a36da45d2b0b29060bc243d8e9ec212e139f6c')]),
]
FIRMWARE_DIR = FIRMWARE_ROOT / FIRMWARE_SETS[0][0]
FIRMWARE = FIRMWARE_SETS[0][1]
SCAN_SUPERVISED_VERSION = 8
# How far the session runs (BOARD_RADIO_STAGE_* in apps/board/radio.h): 0 a full run (the scan), 1 enumeration, 2
# enumeration plus the chip-ID words, 3 through the firmware upload (stage 4 is removed), 5 association with the stored
# network and the four-way handshake (unqualified CE entropy, bring-up only),
# 6 association, then DHCP and one DNS lookup through the leased server (the same entropy), 7 the address stage for the
# data host, then one HTTP GET over TCP to it, 8 the address stage, then the network stays up for the OS services' sockets
# (an SSH server's) until the startup deadline. It is a submit-time option (board.py submit --radio-stage-limit N), frozen
# in the queue entry.
STAGE_LIMITS = (0, 1, 2, 3, 5, 6, 7, 8)
ASSOCIATE_STAGE = 5
ADDRESS_STAGE = 6
DATA_STAGE = 7
SERVE_STAGE = 8
ADDRESSING_STAGES = (ADDRESS_STAGE, DATA_STAGE, SERVE_STAGE)
ASSOCIATING_STAGES = (ASSOCIATE_STAGE, ADDRESS_STAGE, DATA_STAGE, SERVE_STAGE)
STAGE_LIMIT_OFFSET = 1861
ENTROPY_UNQUALIFIED_OFFSET = 1862   # network_reserved[1]: 1 on the association, address and data stages, else 0
# The identity the profile expects (raw words, decoded again by the firmware engine): the words the board's module
# returned at the identity stage (run 1793750775070389039-2a278fd8, port 3-1): chip word 0xfb078820, revision 7 (U03,
# which the vendor drives with the u02 firmware set, aic_bsp_8800d80.c:676-690), not an H part, subrevision word 0x821.
IDENTITY = {'chip_word': 0xfb078820, 'subrevision_word': 0x821}
# Offsets of struct board_radio_profile (apps/board/radio.h) and its members.
PROFILE = {'magic': 0, 'version': 8, 'bytes': 12, 'platform_authority': 16, 'platform_evidence': 88, 'platform': 184,
           'radio_identity': 496, 'transport': 512, 'bootstrap': 544, 'wifi': 568, 'firmware_address': 432,
           'firmware_bytes': 464, 'session_owner': 1224, 'runtime_lease_us': 1240, 'renew_margin_us': 1248,
           'binding_timeout_us': 1256, 'command_timeout_us': 1264, 'refill_timeout_us': 1272, 'association_timeout_us': 1296,
           'security_timeout_us': 1304, 'tx_timeout_us': 1280, 'queue_timeout_ticks': 1312, 'client_timeout_ticks': 1316,
           'network_dhcp': 1856, 'address_timeout_ticks': 1864, 'lease_cap_ticks': 1868}
PLATFORM = {'owner': 0, 'topology': 32, 'fabric': 56, 'fabric_hz': 68, 'expected': 80, 'desired': 104, 'card': 128}
# Offsets of struct a733_board_session (include/a733_board_application.h).
SESSION = {'topology': 184, 'sid_authority': 312, 'sid_evidence': 320, 'radio_profile_address': 352,
           'radio_profile_bytes': 360, 'radio_profile_digest': 368, 'workload': 400, 'latch_m_identity': 432,
           'latch_m_owner': 440, 'latch_m_known_mask': 448, 'latch_m_value': 452, 'pmic_owner': 456,
           'usb0_owner': 464, 'fabric': 488, 'fabric_hz': 500}
RAIL = {'dcdc1': 0, 'bldo5': 2, 'cldo1': 3}   # enum a733_radio_rail
PLATFORM_OWNER, SESSION_OWNER, PM_OWNER = 0x5241444f5053, 0x5241444f5353, 0x5241444f504d
# The board facts the profile's platform record repeats: the topology owner token and the three fabric clock words with
# their rates. Source: the reviewed control session (SHA-256 777113d6...bed7, the board runner's default template until
# sessions were removed), fields topology, fabric and fabric_hz of struct a733_board_session.
BOARD = {'topology': 101, 'fabric': (0x03000002, 0x83000000, 0x81000000), 'fabric_hz': (200000000, 600000000, 600000000)}
# The reviewed reference whose digest fills the profile's evidence and authority words (they only have to be nonzero).
REFERENCE = Path(__file__).resolve().parents[1] / 'docs/designs/radio-vendor-power-sequence.md'
VOLUME_DIRECTORY = '/sunstone/firmware'


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


# The 20 MHz channels of the FCC plan that 2.4 GHz channels 1 to 11 already follow: 5 GHz U-NII-1 (36 to 48), U-NII-2A
# (52 to 64) and U-NII-2C (100 to 144), where a device must detect radar before it transmits (DFS), and U-NII-3 (149
# to 165). Every channel is NO_IR (the vendor's CHAN_NO_IR, lmac_mac.h): the scan only listens, and the station
# transmits on a channel only after hearing an access point's beacon there. The DFS channels also carry CHAN_RADAR,
# as the vendor maps the regulatory database's IEEE80211_CHAN_RADAR (rwnx_msg_tx.c get_chan_flags). The 5 GHz power stays at
# the 10 dBm of the first plan, below every U-NII band's limit.
DFS_5GHZ = tuple(range(52, 65, 4)) + tuple(range(100, 145, 4))
CHANNELS_5GHZ = (36, 40, 44, 48) + DFS_5GHZ + (149, 153, 157, 161, 165)


def channels():
    """Passive-scan channels: 2.4 GHz channels 1 to 11 and every 5 GHz channel of CHANNELS_5GHZ. NO_IR on every one,
    and CHAN_RADAR (bit 2) on the DFS channels."""
    plan = [(2407 + 5 * n, 0, 1, 17) for n in range(1, 12)]
    plan += [(5000 + 5 * n, 1, 5 if n in DFS_5GHZ else 1, 10) for n in CHANNELS_5GHZ]
    return plan


def firmware_set(image=None):
    """The firmware set for an OS image's bytes: (directory, images). The catalogue keeps each hash as hexadecimal text, so
    the set is the one whose Wi-Fi image hash the image carries. Without an image it is this tree's set."""
    if image is None:
        return FIRMWARE_DIR, FIRMWARE
    carried = [(FIRMWARE_ROOT / directory, files) for directory, files in FIRMWARE_SETS if files[3][2].encode() in image]
    require(len(carried) == 1, 'The image carries the Wi-Fi firmware hash of %d known firmware sets; exactly one is required.' % len(carried))
    return carried[0]


def firmware_files(directory=None, image=None):
    """The four verified firmware images: [(address, name, data)], of the set that the OS image's bytes select."""
    selected, files = firmware_set(image)
    directory = Path(directory or selected)
    result = []
    for index, (name, size, digest) in enumerate(files):
        data = (directory / name).read_bytes()
        require(len(data) == size and hashlib.sha256(data).hexdigest() == digest, 'Firmware image differs from the pinned catalogue: ' + name)
        result.append((FIRMWARE_ADDRESS + FIRMWARE_STRIDE * index, name, data))
    return result


def check_stage_limit(limit):
    """The limit as an int; ValueError for a value the profile does not define."""
    if isinstance(limit, bool) or not isinstance(limit, int) or limit not in STAGE_LIMITS:
        raise ValueError('radio stage limit %r is not one of %s' % (limit, STAGE_LIMITS))
    return limit


def profile_bytes(board, evidence, firmware, stage_limit=0):
    """The 1,872-byte scan-only profile for the board facts BOARD (topology, fabric, fabric_hz). evidence is 32 bytes
    naming the reviewed reference; it fills the platform evidence and authority fields, which only have to be nonzero.
    firmware is [(address, name, data)]; an address of 0 names a file of the volume."""
    require(len(evidence) == 32 and any(evidence), 'Evidence digest required.')
    raw = bytearray(PROFILE_BYTES)
    struct.pack_into('<QII', raw, 0, 0x3152464f52545353, SCAN_SUPERVISED_VERSION, PROFILE_BYTES)
    struct.pack_into('<Q', raw, PROFILE['platform_authority'], int.from_bytes(evidence[:8], 'little') | 1)
    raw[PROFILE['platform_evidence']:PROFILE['platform_evidence'] + 32] = evidence
    p = PROFILE['platform']
    struct.pack_into('<Q', raw, p + PLATFORM['owner'], PLATFORM_OWNER)
    # Vendor topology: VBAT is DCDC1, PG is BLDO5, PM is CLDO1, module VDDIO is BLDO5.
    struct.pack_into('<QIIII', raw, p + PLATFORM['topology'], board['topology'], RAIL['dcdc1'], RAIL['bldo5'], RAIL['cldo1'], RAIL['bldo5'])
    struct.pack_into('<3I', raw, p + PLATFORM['fabric'], *board['fabric'])
    struct.pack_into('<3I', raw, p + PLATFORM['fabric_hz'], *board['fabric_hz'])
    # PG0..PG5 then PM0, PM1: inherited disabled with the reset pull (off) and drive (level 1); desired SDC1 function 2
    # with pull-up (drive level 1 on PG0, the clock, level 0 on the rest, as the vendor pin state: 20 and 10 mA), PM0
    # input and PM1 output.
    for i in range(8):
        struct.pack_into('<3B', raw, p + PLATFORM['expected'] + 3 * i, 15, 0, 1)
        function, pull, drive = (2, 1, 1 if i == 0 else 0) if i < 6 else (0, 0, 1) if i == 6 else (1, 0, 1)
        struct.pack_into('<3B', raw, p + PLATFORM['desired'] + 3 * i, function, pull, drive)
    struct.pack_into('<I4xQQ', raw, p + PLATFORM['card'], 0x00300000, 100000, 1000)  # supported OCR, then timeout and poll interval
    raw[STAGE_LIMIT_OFFSET] = check_stage_limit(stage_limit)
    struct.pack_into('<II4B', raw, PROFILE['radio_identity'], IDENTITY['chip_word'], IDENTITY['subrevision_word'],
                     (IDENTITY['chip_word'] >> 16) & 0x3f, IDENTITY['subrevision_word'] >> 4, 0, 1)
    # Transport: D80 bootstrap variant 1, pad policy KEEP (1), 1,000 ticks per millisecond, timeouts in microseconds.
    struct.pack_into('<IIQQQ', raw, PROFILE['transport'], 1, 1, 1000, 100000, 1000)
    struct.pack_into('<QIIBB', raw, PROFILE['bootstrap'], int.from_bytes(evidence[8:16], 'little') | 1, 0x40500058, 0x40, 1, 1)
    w = PROFILE['wifi']
    plan = channels()
    # The third field is unused: the driver bounds each management confirmation at the vendor's 6 s
    # (include/aic8800_wifi.h AIC8800_WIFI_CONFIRM_MS).
    struct.pack_into('<QQQII', raw, w, int.from_bytes(evidence[16:24], 'little') | 1,
                     int.from_bytes(evidence[24:32], 'little') | 1, 0, 1, len(plan))
    for i, (freq, band, flags, power) in enumerate(plan):
        struct.pack_into('<HBBbx', raw, w + 32 + 6 * i, freq, band, flags, power)
    # Station power save AIC8800_WIFI_POWER_OFF (0): ME_CONFIG ps_on 0 and dpsm 0, so the station stays awake. Power
    # save trades latency for power and is the application's choice (docs/radio-wifi.md); this board profile serves
    # real-time use. With ps_on 1, the vendor's default, the firmware itself puts the station in power save. The field
    # follows the 42 channel slots (include/aic8800_wifi.h AIC8800_WIFI_CHANNELS).
    raw[w + 32 + 6 * 42] = 0
    for i, (address, _, data) in enumerate(firmware):
        struct.pack_into('<Q', raw, PROFILE['firmware_address'] + 8 * i, address)
        struct.pack_into('<Q', raw, PROFILE['firmware_bytes'] + 8 * i, len(data))
    struct.pack_into('<Q', raw, PROFILE['session_owner'], SESSION_OWNER)
    struct.pack_into('<QQ', raw, PROFILE['runtime_lease_us'], 20000000, 5000000)
    struct.pack_into('<QQ', raw, PROFILE['binding_timeout_us'], 5000000, 1000000)
    if stage_limit in ASSOCIATING_STAGES:
        # The time budget against the 50 s startup deadline (firmware confirmed near 16.7 s of session time): scan 10 s,
        # authentication and association 8 s, the security stage 14 s; the stage stops at the session deadline whichever
        # is first. The entropy is UNQUALIFIED (bring-up only): byte 1 declares it.
        raw[ENTROPY_UNQUALIFIED_OFFSET] = 1
        # Each supplicant command (EAPOL transmit, key add, port open) waits up to 6 s for its confirmation: the
        # reference's RWNX_80211_CMD_TIMEOUT_MS for SDIO (aic8800_fdrv/rwnx_cmds.h), scaled by its queue size, which is
        # 1 with one command outstanding as here. The security stage (14 s) covers a handshake of up to 8 s and the
        # pairwise key add's full wait after it, so that wait ends at the security worker's own deadline. The runtime
        # lease renews 7 s before its end, more than one command's bound, so a lease never cuts a command's wait short.
        struct.pack_into('<Q', raw, PROFILE['command_timeout_us'], 6000000)
        struct.pack_into('<Q', raw, PROFILE['refill_timeout_us'], 8000000)     # authentication and association
        struct.pack_into('<Q', raw, PROFILE['association_timeout_us'], 10000000)   # bounds the scan
        struct.pack_into('<Q', raw, PROFILE['security_timeout_us'], 14000000)  # the security stage
        struct.pack_into('<QQ', raw, PROFILE['runtime_lease_us'], 20000000, 7000000)
        if stage_limit in ADDRESSING_STAGES:
            address_profile(raw)
        return bytes(raw)
    struct.pack_into('<Q', raw, PROFILE['association_timeout_us'], 20000000)   # bounds the scan
    return bytes(raw)


def address_profile(raw):
    """The address stage's bounds (ticks are milliseconds). They run from the network's start, which follows
    authorization, and each also stops at the 50 s startup deadline.

    DHCP acquisition, 12 s: the pinned FreeRTOS+TCP sends its first discover 250 ms after the start
    (dhcpINITIAL_TIMER_PERIOD) and waits 5 s for an offer (dhcpINITIAL_DHCP_TX_PERIOD), then sends a second discover
    and waits 10 s; a request waits 5 s for its ACK. 12 s holds two discovers, or one discover and the request with its
    full wait. The resolve, 16 s: it waits in the network service for the lease, then sends one A query and waits up to
    the rest of its bound (at least 4 s once the lease came within 12 s). The owner's stage bound adds 1 s for the
    offline fence (apps/board/radio.c). Each frame's transmission is bounded at 2 s and its time in the queue at 3 s.
    The lease cap is 10 minutes; the stage ends long before it. The data stage uses the same bounds; its exchange is
    bounded by the startup deadline in the image."""
    raw[PROFILE['network_dhcp']] = 1
    struct.pack_into('<II', raw, PROFILE['address_timeout_ticks'], 12000, 600000)
    struct.pack_into('<Q', raw, PROFILE['tx_timeout_us'], 2000000)
    struct.pack_into('<II', raw, PROFILE['queue_timeout_ticks'], 3000, 16000)


def apply(prefix, evidence, firmware_dir=None, stage_limit=0, image=None):
    """Patch a 592-byte board session prefix for a session that grants the radio owner. Returns (profile, uploads) where
    uploads are [(address, name, data)] for the profile and the four firmware images of the set that the OS image's bytes
    select. The radio adds bit 0 to the prefix's workload and keeps the USB host's part: 2 (no USB host) becomes 3, and 0
    (USB host with storage) becomes 1, as the session decode computes it from the device bits (apps/os/session.c)."""
    require(len(prefix) == 592, 'Board prefix size differs.')
    firmware = firmware_files(firmware_dir, image)
    board = {'topology': struct.unpack_from('<Q', prefix, SESSION['topology'])[0],
             'fabric': struct.unpack_from('<3I', prefix, SESSION['fabric']),
             'fabric_hz': struct.unpack_from('<3I', prefix, SESSION['fabric_hz'])}
    profile = profile_bytes(board, evidence, firmware, stage_limit)
    workload = struct.unpack_from('<I', prefix, SESSION['workload'])[0]
    require(workload in (0, 1, 2, 3), 'The radio joins the USB host workload 0 or the host-free workload 2, not %d.' % workload)
    struct.pack_into('<I', prefix, SESSION['workload'], workload | 1)
    struct.pack_into('<Q', prefix, SESSION['sid_authority'], int.from_bytes(evidence[:8], 'little') | 1)
    prefix[SESSION['sid_evidence']:SESSION['sid_evidence'] + 32] = evidence
    struct.pack_into('<QQ', prefix, SESSION['radio_profile_address'], PROFILE_ADDRESS, PROFILE_BYTES)
    prefix[SESSION['radio_profile_digest']:SESSION['radio_profile_digest'] + 32] = hashlib.sha256(profile).digest()
    # The PM latch record: nonzero identity and owner with an empty known mask, the normal OS ownership form.
    struct.pack_into('<QQII', prefix, SESSION['latch_m_identity'], int.from_bytes(evidence[:8], 'little') | 1, PM_OWNER, 0, 0)
    uploads = [(PROFILE_ADDRESS, 'radio-profile.bin', profile)]
    uploads += [(address, 'radio-' + name, data) for address, name, data in firmware]
    return profile, uploads


def volume_files(stage_limit=0, image=None, firmware_dir=None):
    """[(path, data)]: the radio profile and the four firmware images of the set that the OS image's bytes select, as
    files under VOLUME_DIRECTORY. The profile names each image by its size alone (address 0): the OS loads the image of
    the catalogue's name from the same directory."""
    firmware = firmware_files(firmware_dir, image)
    profile = profile_bytes(BOARD, hashlib.sha256(REFERENCE.read_bytes()).digest(),
                            [(0, name, data) for _, name, data in firmware], stage_limit)
    return [(VOLUME_DIRECTORY + '/radio-profile.bin', profile)] + \
        [(VOLUME_DIRECTORY + '/' + name, data) for _, name, data in firmware]
