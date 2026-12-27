#!/usr/bin/env python3
"""Run returning A733 images and service the local per-board run queue."""
import argparse
import contextlib
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import types
import uuid

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import board_image_store as image_store
import board_images as images
import board_revisions as revisions
import gate_slots
import host_priority
import host_space
from host_evidence import evidence_directory
from radio_scan_prepare import ASSOCIATING_STAGES

ROOT, CACHE = images.ROOT, images.CACHE
PYTHON = CACHE / 'venv/bin/python3'
PORTS = ('3-1', '3-3')
# USB_CHECK_S bounds how often the queue reads the kernel log for the port's health and reset loops.
USB_CHECK_S = 20.0
# Pinned rail helper's linked __heap_end; probe.bin excludes its BSS/stacks.
# Derived from probe.elf SHA-256 ef63663020cf827f89811ef9cb60733a4965f70e518fe96ccd8821c59babfb5f.
# state.RAIL_HELPER_SHA256 binds this geometry to the reviewed binary.
RAIL_HELPER_DRAM = (0x41000000, 0x48300)
DRAM_UNRESOLVED = 'DRAM ownership remains unresolved.'
# One small file per port while a Wi-Fi credential may be in that board's DRAM: written before the upload, removed once the
# runner has read the region back as zero. It holds the port, the region's address and size and the evidence path, never a
# credential byte. A later run on the port zeroes the region first, and a credential run is refused if it cannot.
CREDENTIAL_RESIDUE = Path('~/.cache/sunstoneos/board-queue/credential-residue').expanduser()
OUTCOMES = ('returned', 'left-running', 'failure-return', 'watchdog-reset', 'no-return', 'refused-before-launch', 'upload-fault', 'host-error')
crumbs = images.load('board_crumbs', ROOT/'tools/a733-crumbs.py')
import board_state as state
import board_usb_power as usb_power
import usb_guard
require = images.require


def wifi_module():
    """tools/wifi-credential.py: the one definition of the stored credential, its fingerprint and the board record."""
    return images.load('wifi_credential', ROOT/'tools/wifi-credential.py')


def load_wifi(name, fingerprint=None):
    """The stored credential NAME, after its directory and file modes pass and, when given, its fingerprint matches.

    A refusal becomes a run's first failure, which is evidence, so its text carries the fingerprints and the reason but
    neither a value nor the name: the file's path, which holds the name, reads as 'for the --wifi name'."""
    wifi = wifi_module()
    try:
        entry = wifi.load(name)
    except wifi.CredentialError as error:
        reason = str(error)
        if isinstance(name, str) and wifi.NAME.fullmatch(name):
            reason = reason.replace(str(wifi.file_path(name)), 'for the --wifi name')
        raise ValueError('Wi-Fi credential refused: %s' % reason) from None
    now = wifi.fingerprint(entry['pmk'])
    require(fingerprint is None or now == fingerprint,
            'Wi-Fi credential changed since submit (fingerprint %s then, %s now); resubmit the run.' % (fingerprint, now))
    return entry


def check_wifi_stage(args):
    """A bench run that associates reads its network from the volume's /sunstone/wifi, which only --wifi fills; a card
    boot reads the card's own."""
    require(getattr(args, 'radio_stage_limit', 0) not in ASSOCIATING_STAGES or getattr(args, 'wifi', None) or
            getattr(args, 'boot_once_slot', None), 'This radio stage associates: give --wifi NAME.')


def save(path, value, durable=True):
    """Atomic replacement; keep the previous bytes until replacement succeeds. With durable, the file and its directory are synced
    to disk before this returns; without, the replacement is atomic against a crash of this process (the page cache keeps it) but a
    host crash may lose it. Only the journal's entries for reads and staging use that (Live.journal, FEL_READS)."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + '.' + uuid.uuid4().hex + '.tmp')
    with temporary.open('x') as stream:
        json.dump(value, stream, indent=2, sort_keys=True)
        stream.write('\n')
        stream.flush()
        if durable:
            os.fsync(stream.fileno())
    temporary.replace(path)
    if durable:
        fd = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


# libusb's codes as sunxi-fel prints them ("usb_bulk_recv() ERROR -7: Operation timed out"): a device that left the bus
# (-4 no device, -5 not found) is gone; one whose transfer timed out (-7), failed (-1 I/O, which EPROTO becomes; -9 pipe;
# -8 overflow) no longer answers its host. That is final: every further request is another failing transfer through the
# host controller (tools/usb_guard.py), so the runner sends nothing more to it, waits for nothing from it, and the queue
# pauses the port.
UNRESPONSIVE_CODES = re.compile(r'ERROR (-1|-7|-8|-9)\b|Operation timed out|Input/[Oo]utput [Ee]rror|Pipe error')


def unresponsive(text):
    return bool(UNRESPONSIVE_CODES.search(text or ''))


class TransportFailure(RuntimeError):
    pass


# The write-ahead entry of the run journal (Live.tx) is synced to disk before a FEL transaction only when recovery after a host
# crash must know that the transaction may have taken effect. tools/board.py's recovery (Queue.recover) reads no journal; the person
# or tool that inspects an interrupted run (tools/finish-fel-read.py, tools/read-returned-result.py) reads run.json to learn what
# the board may be doing and what it holds. What each class protects:
#   reads (version, read, readl, hexdump, dump, sid)  nothing: no effect on the board; their entries are evidence, saved without sync
#   SRAM staging writes (the whole range in FEL_SRAM)   nothing alone: SRAM holds only the helpers that an exe starts, and every exe syncs
#   DRAM writes (address at or above DRAM_BASE)         the DRAM ownership: the first write of an epoch syncs, so recovery knows the DRAM
#                                                       may hold the image; later writes of the epoch add nothing to know
#   register writes (writel and any unknown command)    rail, clock, watchdog and power state: always synced
#   execution (exe, reset64, spl)                       the launch and every code run: always synced, and they start a new DRAM epoch
FEL_READS = frozenset({'version', 'ver', 'hexdump', 'dump', 'read', 'readl', 'sid'})
FEL_COMMANDS = FEL_READS | {'write', 'writel', 'exe', 'reset64', 'spl', 'fill', 'clear'}
FEL_EXECUTES = frozenset({'exe', 'reset64', 'spl'})
DRAM_BASE = 0x40000000
# The SRAM that the runner stages into, each range from the constant or the document that fixes it. MMIO (the WDT, RTC and PMIC bus
# registers, from 0x02000000) lies below DRAM_BASE too, so an address below DRAM_BASE is not enough: a write is SRAM staging only when
# its whole range [address, address + size) lies inside one of these.
FEL_SRAM = (images.LAUNCHER_SRAM,      # the launcher's reservation 0x52000..0x52d80 (docs/board-runner.md)
            (0x71000, 0x71200),        # the ROM scratch that readl uses and the runner preserves (Live.sanity)
            (0x74000, 0xf4000))        # shared SRAM, CPU addresses 0x00074000-0x000f3fff (the manual; docs/npu-platform.md)


def fel_effects(arguments, size_of=lambda path: os.stat(path).st_size):
    """The write-ahead class of one FEL transaction (a sequence of commands, each followed by its operands, which are addresses, sizes
    and paths and never a command name): the set of {'execute', 'register', 'dram', 'sram'} that it may change; empty for reads. A
    command that is not known, a write whose address or size does not parse, and a write whose range is not wholly inside FEL_SRAM or
    wholly at or above DRAM_BASE (MMIO, or a range straddling a boundary) are register effects, so such a request is always journaled
    synchronously. size_of(path) is the size of the file a write sends."""
    effects, words, i = set(), list(arguments), 0
    if not words or words[0] not in FEL_COMMANDS:
        return {'register'}
    while i < len(words):
        command, j = words[i], i + 1
        while j < len(words) and words[j] not in FEL_COMMANDS:
            j += 1
        operands = words[i + 1:j]
        if command in FEL_EXECUTES:
            effects.add('execute')
        elif command == 'write':
            try:
                address = int(operands[0], 0)
                end = address + size_of(operands[1])
                if address >= DRAM_BASE:
                    effects.add('dram')
                elif any(low <= address and end <= high for low, high in FEL_SRAM):
                    effects.add('sram')
                else:
                    effects.add('register')              # MMIO or a range that straddles a boundary
            except (IndexError, ValueError, OSError):
                effects.add('register')
        elif command not in FEL_READS:
            effects.add('register')
        i = j
    return effects


class NoReturn(RuntimeError):
    pass


class DramFailure(RuntimeError):
    pass


class DdrAbort(BaseException):
    """Escape the legacy DDR fallback after a terminal transport failure."""


class DdrPowerAbort(BaseException):
    """Prevent a PL8 fault from entering the legacy DDR fallback."""


class Mismatch(ValueError):
    pass


class UnresolvedReturn(ValueError):
    pass


UploadFault = images.UploadFault
# One digest helper call lasts about this long: a fifth of sunxi-fel's 10 s USB transfer timeout (USB_TIMEOUT in
# fel_lib.c), which bounds the request that waits for the helper to finish, and well inside the 16 s WDT0 interval of
# mode 0xb1 that supervises it.
DIGEST_CALL_SECONDS = 2.0


def upload_fault(method, address, data, source, observed, offset=0):
    """The UploadFault for a range whose on-board bytes differ from DATA, with what the result records about it."""
    detail = {'site': 'upload-' + method, 'address': hex(address), 'bytes': len(data), 'source': str(source),
              'source_offset': offset, 'expected_sha256': hashlib.sha256(data).hexdigest()}
    if method == 'digest':
        detail['observed_sha256'] = observed.hex()
        text = 'Upload digest differs for %d bytes at %#x (%s from offset %d); execution refused.'
    else:
        detail['observed_bytes'] = len(observed)
        detail['first_difference'] = next((i for i, (a, b) in enumerate(zip(data, observed)) if a != b),
                                          min(len(data), len(observed)))
        text = 'Upload readback differs for %d bytes at %#x (%s from offset %d); execution refused.'
    return UploadFault(text % (len(data), address, Path(source).name, offset), detail)


def heading_anchors(text):
    """GitHub heading anchors of a Markdown text: ATX headings outside fences, duplicates numbered."""
    anchors, seen, fence = [], {}, None
    for line in text.splitlines():
        marker = re.match(r' {0,3}(`{3,}|~{3,})', line)
        if marker:
            if fence is None:
                fence = marker.group(1)[0]
            elif marker.group(1)[0] == fence:
                fence = None
            continue
        heading = None if fence else re.fullmatch(r' {0,3}#{1,6}[ \t]+(.*?)(?:[ \t]+#+)?[ \t]*', line)
        if not heading:
            continue
        label = re.sub(r'<[^>]+>', '', re.sub(r'\[([^\]]*)\]\([^)]*\)', r'\1', heading.group(1)))
        slug = re.sub(r'[^\w\- ]', '', label.lower()).replace(' ', '-')
        count = seen.get(slug, 0)
        seen[slug] = count + 1
        anchors.append(slug if count == 0 else f'{slug}-{count}')
    return anchors


def check_reference(args):
    """Validate the --reference of a submission; return the record kept in the entry and the result."""
    value = getattr(args, 'reference', None)
    require(bool(value), 'A submission requires --reference PATH#ANCHOR naming the docs heading that derives the vendor sequence and the diff against it; '
                         '--reference none needs --approved-by coordinator and --reference-reason.')
    if value == 'none':
        reason = (getattr(args, 'reference_reason', None) or '').strip()
        require(getattr(args, 'approved_by', None) == 'coordinator' and bool(reason),
                '--reference none requires --approved-by coordinator and a nonempty --reference-reason.')
        return {'none': True, 'approved_by': 'coordinator', 'reason': reason}
    path, separator, anchor = value.partition('#')
    anchor = anchor.lstrip('#')
    require(bool(separator and path and anchor), '--reference must read PATH#ANCHOR.')
    tree = (getattr(args, 'host_tree', None) or ROOT).resolve()
    target = (Path(path) if Path(path).is_absolute() else tree/path).resolve()
    require(target.is_relative_to(tree/'docs'), f'Reference {path} is not under docs/ in the host tree.')
    require(target.is_file(), f'Reference file {path} does not exist.')
    relative = target.relative_to(tree).as_posix()
    tracked = subprocess.run(['git', '-C', str(tree), 'ls-files', '--error-unmatch', '--', relative],
                             capture_output=True, text=True)
    require(tracked.returncode == 0, f'Reference file {relative} is not tracked in the host tree.')
    anchors = heading_anchors(target.read_text(errors='replace'))
    require(anchor in anchors, f'Reference anchor #{anchor} matches no heading in {relative}.')
    return {'path': relative, 'anchor': anchor, 'sha256': images.sha(target)}


def reference_text(record):
    """The one-line form kept in evidence records."""
    if not record:
        return None
    return f"none: {record['reason']}" if record.get('none') else f"{record['path']}#{record['anchor']}"


class Live:
    """The only FEL owner. Every request verifies the selected current instance."""
    def __init__(self, args, evidence, record, access=None, process=None, now=None, sleep=None, elapsed_now=None,
                 wall_now=None, instance_created=None, guard=None):
        self.args, self.evidence, self.record = args, evidence, record
        # USB safety (tools/usb_guard.py): the `run` command for the live queue passes it (run_image's guard); a model of
        # the runner in a check has no kernel log or controller behind it and runs without one.
        self.guard = guard
        self.access = access or images.load('board_access', ROOT/'tools/usb-access.py')
        self.process = process or subprocess.run
        self.now, self.sleep = now or time.monotonic, sleep or time.sleep
        self.elapsed_now = elapsed_now or (now if now is not None else lambda: time.clock_gettime(time.CLOCK_BOOTTIME))
        # The wall clock stamps what the host did; instance_created(node) is the kernel's creation time of the device
        # node of the adopted FEL instance (the same clock), or None when it cannot be read.
        self.wall_now = wall_now or time.time
        self.instance_created = instance_created or self.node_created
        self.node = self.identity = None
        self.failed = False
        self.quarantined = False
        self.sequence = 0
        self.ddr_arguments = []
        self.armed = False
        # S_WDG armed beside WDT0 for the rail helper (arm_s_wdg); every WDT0 disarm also disarms it while set.
        self.s_wdg_armed = False
        self.deadline = None
        self.journal_error = None
        self.fel = None               # gate_slots.BoardFel: held while this runner does FEL work, released while the board runs
        self.epoch = 0                # execution epochs: exe, reset64 and spl start one; a DRAM write syncs the journal once per epoch
        self.dram_synced_epoch = -1
        self.transfer_dir = evidence
        self.transfers = {}
        self.unsynced_readbacks = []  # evidence files whose sync is deferred to sync_evidence()
        self.recovery_deadline = None
        self.recovering = False
        self.credential = None  # bytearray: the Wi-Fi record, held in this process only and zeroed once delivered
        self.credential_region = None  # {'address', 'bytes'} once an upload began: the runner must zero it on every exit
        self.reset_since_dram = False  # a fresh FEL instance since the last DRAM bring-up: its DRAM must be brought up again to be written

    @staticmethod
    def watchdog_reset_seen(before):
        """An image disarms WDT0 on its only normal return, so a returned instance with WDT0 still enabled was reset by it.
        (The 40 recorded watchdog-reset results of 2026-11-02 read the mode as 1; the normal returns read 0.)"""
        return bool(before & 1)

    @staticmethod
    def node_created(node):
        """When the kernel created the device node of a USB instance (statx birth time, which devtmpfs sets when the node
        is made and which later permission and ACL changes by udev or logind do not move; the modification time does move),
        in the wall clock, or None. Metadata only: the node is not opened."""
        import ctypes
        buffer = ctypes.create_string_buffer(256)
        try:
            libc = ctypes.CDLL(None, use_errno=True)
            if libc.statx(-100, os.fsencode(str(node)), 0, 0x800, buffer) != 0:      # AT_FDCWD, STATX_BTIME
                return None
            if not struct.unpack_from('<I', buffer, 0)[0] & 0x800:
                return None
            seconds, nanoseconds = struct.unpack_from('<qI', buffer, 0x50)             # stx_btime
        except (OSError, AttributeError, TypeError, ValueError):
            return None
        return seconds+nanoseconds/1e9

    def mark_unresponsive(self, detail):
        """The device did not answer a transfer: record it once; the queue pauses the port (usb_guard.UNRESPONSIVE)."""
        self.record.setdefault('usb_unresponsive', detail)
        self.journal()

    @contextlib.contextmanager
    def churn(self, what, count):
        """An intended re-enumeration of this board (tools/usb_guard.py): waits only after an error on its controller,
        then records the event with the count the kernel log shows, and marks it an error when the board stopped answering
        or the step raised, so that the next event on the controller pauses. Nested steps (a reclaim inside a card boot)
        belong to the outer one."""
        if getattr(self, 'churning', False) or self.guard is None:
            yield
            return
        self.churning = True
        try:
            # A launch or a card boot lasts until the image stops, which has no bound: it does not hold the board against
            # a later process's event (usb_guard.wait_needed, exclusive).
            with self.guard.a733_reenumeration(self.args.port, what, count, exclusive=what not in ('launch', 'boot-once'),
                                               log=lambda line: print(line, file=sys.stderr, flush=True)) as event:
                self.record.setdefault('usb_events', []).append(event)
                try:
                    yield
                finally:
                    if self.record.get('usb_unresponsive'):
                        event.setdefault('unclean', 'unanswered transfer')
        finally:
            self.churning = False
            self.journal()

    def journal(self, durable=True):
        try:
            save(self.evidence/'run.json', self.record, durable)
        except OSError as error:
            self.journal_error = error

    def sync_evidence(self):
        """Sync what was saved without sync: the journal (one durable write covers every earlier entry) and the readback files."""
        self.journal()
        for path in self.unsynced_readbacks:
            try:
                with Path(path).open('rb') as stream:
                    os.fsync(stream.fileno())
            except OSError as error:
                self.journal_error = self.journal_error or error
        self.unsynced_readbacks = []

    def usb0_error(self, console, error):
        """A vanished OS may return in FEL. A silent device ends the run immediately."""
        # The same try blocks also cover host file I/O. Only the channel can classify a transfer error.
        if isinstance(error, console.Gone):
            self.record['usb0_gone_epoch'] = self.epoch
        elif isinstance(error, console.Unresponsive):
            self.failed = True
            self.record['no_return'] = True
            detail = f'USB0 on port {self.args.port} stopped answering: {error}'
            self.mark_unresponsive(detail)
            raise NoReturn(detail) from None

    def os_node(self):
        """The accessible OS USB0 device (bcdDevice 0x0100) on this port, or None."""
        if self.record.get('usb0_gone_epoch') == self.epoch:
            return None  # sysfs can still show the failed instance. Only wait for a fresh FEL device.
        try:
            node = self.access.discover(self.args.port, revision=self.access.OS_REVISION)
        except (OSError, ValueError):
            return None
        return node if os.access(node, os.R_OK | os.W_OK) else None

    def reclaim_os(self, node, phase):
        """Return a serving OS on this port to FEL with `reboot usb` over USB0 (docs/designs/card-boot.md, rule 3): every
        card slot is autonomous, so a host power loss boots the card's OS, and no OS run has an end of its own.
        The caller holds the port's board lock. The wait for FEL is the OS stop's own bound plus the reset fallback the
        boot-once deadline uses (STOP_BOUND_S, the gate's 0xb1 interval, BOOT_ONCE_MARGIN_S): a stop that hangs ends in
        WDT0's reset, and the stop cleared GP2's running value, so the gate takes its warm path to FEL. Recorded under
        reclaimed; raises NoReturn when FEL does not come."""
        console = images.load('board_usb0_console', ROOT/'tools/usb0_console.py')
        entry = {'phase': phase, 'node': str(node)}
        self.record.setdefault('reclaimed', []).append(entry)
        started = self.now()
        bound = STOP_BOUND_S + crumbs.interval(BOOT_ONCE_GATE_COLD_MODE) + BOOT_ONCE_MARGIN_S
        with self.churn('reboot usb', 1):
            try:
                entry['status'], output = console.run(node, 'reboot usb', STOP_REPLY_S + STOP_SHARED_S)
                entry['output'] = output.decode(errors='replace')
            except Exception as error:
                entry['error'] = f'{type(error).__name__}: {error}'[:300]
                self.usb0_error(console, error)
            self.journal()
            return self.await_fel(entry, started, bound)

    def await_fel(self, entry, started, bound):
        while self.now() < started + bound:
            try:
                fel = self.access.discover(self.args.port)
                if os.access(fel, os.R_OK | os.W_OK):
                    entry['fel_s'] = round(self.now()-started, 3)
                    self.journal()
                    return fel
            except (OSError, ValueError):
                pass
            self.sleep(.05)
        entry['fel_s'] = None
        self.record['no_return'] = True
        self.journal()
        raise NoReturn(f'The OS on port {self.args.port} did not return to FEL within {bound:g} seconds of `reboot usb`.')

    def observe_boot(self, node):
        """Read the OS already serving on the locked port before returning it to FEL. Never launch a replacement."""
        console = images.load('board_usb0_console', ROOT/'tools/usb0_console.py')
        replies = self.record['boot_console'] = {}
        deadline = self.now() + self.args.run_seconds
        for command in BOOT_OBSERVATIONS:
            left = deadline - self.now()
            if left <= 0:
                replies[command] = {'error': 'observation deadline passed'}
                break
            try:
                status, output = console.run(node, command, left)
            except Exception as error:
                replies[command] = {'error': str(error)[:300]}
                self.journal()
                self.usb0_error(console, error)
                if isinstance(error, console.Gone):
                    return self.await_fel(replies[command], self.now(), STOP_BOUND_S + BOOT_ONCE_MARGIN_S)
                raise NoReturn(f'Cannot observe the running OS: {error}') from error
            replies[command] = {'status': status, 'output': output.decode(errors='replace')}
        self.journal()
        if self.journal_error:
            raise NoReturn('Cannot save the boot observations before reboot.') from self.journal_error
        return self.reclaim_os(node, 'contact')

    def reachable(self):
        """This port's FEL device; a serving OS in its place is reclaimed first (reclaim_os)."""
        try:
            return self.access.discover(self.args.port)
        except ValueError:
            node = self.os_node()
            if node is None:
                raise
        with self.access.board_lock(node) as node:
            if getattr(self.args, 'observe_boot', False):
                return self.observe_boot(node)
            return self.reclaim_os(node, 'contact')

    @contextlib.contextmanager
    def locked(self):
        # A dead controller or a port whose last enumeration failed takes no board work (tools/usb_guard.py health).
        refusal = self.guard and self.guard.port_refusal(self.args.port)
        if refusal:
            self.record['usb_health'] = refusal
            raise ValueError(refusal)
        # Explicit discovery prevents this process from opening another board.
        node = self.reachable()
        with self.access.board_lock(node) as node:
            self.adopt(node)
            try:
                yield self
            except TransportFailure as error:
                if self.record.get('usb_unresponsive'):
                    # Final: no recovery wait, no request to this instance or to whatever enumerates next. An armed
                    # watchdog may still reset the board; the queue pauses the port for a power cycle.
                    self.quarantine(str(error))
                    raise
                if self.armed and not self.recovering:
                    # Never communicate with the failed instance. Keep its lock
                    # through the bounded watchdog window and observe metadata.
                    try:
                        self.recovering = True
                        self.wait(max(0, self.recovery_deadline-self.now()))
                        self.disarm()
                        self.usb_source_off('transport-recovery')
                        self.record['transport_recovered'] = True
                    except usb_power.PowerFault as cleanup_error:
                        self.record['cleanup_failure'] = str(cleanup_error)
                        self.journal()
                    except (NoReturn, TransportFailure):
                        self.quarantine(str(error))
                        raise
                else:
                    self.quarantine(str(error))
                raise
            except NoReturn as error:
                self.quarantine(str(error))
                raise
            except UnresolvedReturn as error:
                self.quarantine(str(error))
                raise
            finally:
                self.settle_dram_ownership()

    def settle_dram_ownership(self):
        if not ((self.record.get('npu_dirty') or self.record.get('dram_dirty')) and not self.record.get('dram_restored')):
            return
        if self.record.get('rom_returned') and self.record.get('dram_lost') and not self.armed and not self.failed:
            # A watchdog reset loses DRAM and returns a fresh ROM instance whose
            # disarm was read back; no saved DRAM can be restored or trusted.
            self.record['dram_released_by_reset'] = True
            self.journal()
        else:
            self.quarantine(DRAM_UNRESOLVED)

    def adopt(self, node):
        self.access.require_session(node)
        self.access.require_rom(node)
        require(self.access.target(node).name == self.args.port, 'Physical target changed.')
        self.node, self.identity = node, self.access.identity(node)
        self.epoch += 1               # a fresh FEL instance: its DRAM is a new ownership epoch
        self.record.setdefault('instances', []).append({'node': str(node), 'identity': self.identity})
        self.journal()

    def quarantine(self, reason):
        if not self.quarantined and self.node is not None:
            self.access.quarantine_instance(self.node, reason, self.identity)
            self.quarantined = True
            self.record['quarantined'] = True
            self.journal()

    def tx(self, *arguments, timeout=30, pass_fds=(), recovery_launch=False):
        require(not self.failed, 'A failed FEL transaction forbids further requests.')
        if self.journal_error and not self.recovering:
            raise self.journal_error
        arguments = list(map(str, arguments))
        require(not recovery_launch or (self.armed and arguments == ['exe', '0x52000'] and
                self.record.get('card_recovery_flag', {}).get('armed')),
                'Only the armed SRAM recovery gate permits a launch disconnect.')
        entry = {'arguments': arguments, 'start': self.now()}
        self.record.setdefault('transactions', []).append(entry)
        # The write-ahead entry is synced only before a transaction whose effect recovery must know (fel_effects); a read or an SRAM staging
        # write is saved without sync, and the next synced entry (or sync_evidence at the end) carries it to disk.
        effects = fel_effects(arguments)
        if 'dram' in effects and self.dram_synced_epoch == self.epoch:
            effects.discard('dram')                  # the DRAM ownership of this epoch is already on disk
        durable = bool(effects - {'sram'})
        if 'dram' in effects:
            self.dram_synced_epoch = self.epoch
        if 'execute' in effects:
            self.epoch += 1
        self.journal(durable)  # A file failure here precedes device communication.
        try:
            if self.access.identity(self.node) != self.identity or self.access.target(self.node).name != self.args.port:
                raise TransportFailure('USB identity changed before FEL request.')
            self.access.require_rom(self.node)
            entry['command_started'] = True
            result = self.process([str(self.args.fel), '-d', f'{int(self.node.parent.name)}:{int(self.node.name)}',
                                   *arguments], capture_output=True, text=True, timeout=timeout, pass_fds=pass_fds)
        except subprocess.TimeoutExpired as error:
            self.failed = True
            if recovery_launch and entry.get('command_started'):
                entry.update(provisional_disconnect=True, timeout=True, seconds=self.now()-entry['start'])
                self.journal()
                return ''
            self.mark_unresponsive(f'FEL request {arguments[0]} did not finish in {timeout} s')
            raise TransportFailure(str(error)) from error
        except (OSError, TransportFailure) as error:
            self.failed = True
            raise TransportFailure(str(error)) from error
        # Record a failed transfer before any parsing or filesystem operation.
        if result.returncode:
            self.failed = True
            entry.update(exit_code=result.returncode, stderr=result.stderr, stdout=result.stdout)
            if recovery_launch:
                entry.update(provisional_disconnect=True, seconds=self.now()-entry['start'])
                self.journal()
                return ''
            if unresponsive(result.stderr):
                self.mark_unresponsive(f'FEL request {arguments[0]}: {result.stderr.strip()[:200]}')
            raise TransportFailure('FEL transaction failed: ' + result.stderr.strip())
        entry.update(exit_code=0, stdout=result.stdout, stderr=result.stderr, seconds=self.now()-entry['start'])
        try:
            self.journal(False)
        except OSError as error:
            # Hardware has already completed the request. Let the caller
            # classify/disarm it before reporting this host filesystem error.
            self.journal_error = error
        return result.stdout

    def read(self, address, size, path):
        if getattr(self, 'usb0', None) is not None:
            # A halted OS serves its memory over USB0 (bench).
            console = images.load('board_usb0_console', ROOT/'tools/usb0_console.py')
            data = console.read_memory(self.usb0, address, size, time.monotonic() + max(30, size/1000000+10))
            Path(path).write_bytes(data)
            self.unsynced_readbacks.append(path)
            return data
        self.tx('read', hex(address), size, path, timeout=max(30, size/100000+10))
        data = Path(path).read_bytes()
        require(len(data) == size, 'Incomplete FEL readback.')
        self.unsynced_readbacks.append(path)
        return data

    def upload(self, address, source, *, expected_sha256=None, readback=True):
        """Write SOURCE at ADDRESS. With readback, read the range back in the same transaction and compare; without it,
        return the bytes written so that the digest helper verifies them (verify_digests)."""
        data = Path(source).read_bytes()
        self.remember_transfer(Path(source), address, data)
        require(expected_sha256 is None or hashlib.sha256(data).hexdigest() == expected_sha256,
                'Saved DRAM changed before sealed restoration upload.')
        self.sequence += 1
        # A sealed source prevents a concurrent build changing upload bytes.
        base = images.load('board_sealed', ROOT/'tools/check-a733-smp.py')
        if not readback:
            with base.sealed_source(data) as (sealed, fd):
                self.tx('write', hex(address), sealed, timeout=max(30, len(data)/100000+10), pass_fds=(fd,))
            return data
        path = self.transfer_dir/f'readback-{self.sequence}.bin'
        with base.sealed_source(data) as (sealed, fd):
            self.tx('write', hex(address), sealed, 'read', hex(address), len(data), path,
                    timeout=max(30, len(data)*2/100000+10), pass_fds=(fd,))
        returned = path.read_bytes()
        if returned != data:
            raise upload_fault('readback', address, data, source, observed=returned)
        self.remember_transfer(path, address, data)
        self.unsynced_readbacks.append(path)
        return data

    def verify_digests(self, pending):
        """Verify uploads written without readback by the on-board SHA-256 helper; PENDING is [(address, data, source)].

        The helper runs in the launcher's SRAM reservation under WDT0, one call per batch of ranges. A call lasts about
        DIGEST_CALL_SECONDS: the first batch assumes the readback rate (memory_layout fel_bytes_per_second) and later
        batches use the rate the previous call measured. A board without the SHA-256 instructions, or a first call no faster
        than reading the bytes back, verifies the remaining ranges by reading them back instead. A digest that differs
        raises UploadFault."""
        record = self.record.setdefault('upload_verify', {'mode': 'digest', 'batches': []})
        helper = images.build_upload_digest(self.evidence/'upload-digest')
        record['helper_sha256'] = images.sha(helper)
        self.upload(images.LAUNCHER_SRAM[0], helper)
        rate = images.memory_layout.record()['fel_bytes_per_second']
        work = [(address, data, source, 0) for address, data, source in pending]
        while work:
            budget = max(4096, int(rate * DIGEST_CALL_SECONDS) // 4096 * 4096)
            batch, used = [], 0
            while work and len(batch) < images.DIGEST_MAX_RANGES:
                address, data, source, offset = work[0]
                remaining = len(data) - offset
                # A split keeps every range address a multiple of 4, which the helper's loads need.
                count = remaining if remaining <= budget - used else (budget - used) // 64 * 64
                if not count:
                    break
                work.pop(0)
                batch.append((address + offset, data[offset:offset + count], source, offset))
                used += count
                if count < remaining:
                    work.insert(0, (address, data, source, offset + count))
            request = images.digest_request([(a, len(d)) for a, d, _, _ in batch])
            self.sequence += 1
            request_path = images.write(self.evidence/f'digest-request-{self.sequence}.bin', request)
            reply_path = self.evidence/f'digest-reply-{self.sequence}.bin'
            parameters = images.LAUNCHER_SRAM[0] + images.DIGEST_PARAMS
            self.arm(0xb1, clear=False)
            started = self.now()
            self.tx('write', hex(parameters), request_path, 'exe', hex(images.LAUNCHER_SRAM[0]),
                    'read', hex(parameters), len(request), reply_path, timeout=30)
            seconds = self.now() - started
            self.disarm()
            status, isar5, digests = images.digest_reply(request, reply_path.read_bytes())
            record.update(isar5=isar5)
            record['batches'].append({'ranges': len(batch), 'bytes': used, 'seconds': round(seconds, 6),
                                      'status': hex(status)})
            self.journal()
            if status != images.DIGEST_DONE:
                require(status == 0xe0000002, 'Digest helper refused its request: %s.' % images.DIGEST_STATUS.get(status, hex(status)))
                record['fallback'] = images.DIGEST_STATUS[status]
                return self.read_back(batch + [(a + o, d[o:], s, o) for a, d, s, o in work])
            for (address, data, source, offset), observed in zip(batch, digests):
                if hashlib.sha256(data).digest() != observed:
                    raise upload_fault('digest', address, data, source, observed=observed, offset=offset)
            rate = used / max(seconds, 1e-3)
            if len(record['batches']) == 1 and rate <= images.memory_layout.record()['fel_bytes_per_second'] and work:
                record['fallback'] = 'the first call hashed %.0f bytes/s, no faster than reading back' % rate
                return self.read_back([(a + o, d[o:], s, o) for a, d, s, o in work])
        self.usb_source_off('upload-digest')

    def read_back(self, ranges):
        """Read written ranges back and compare: the digest path's fallback."""
        for address, data, source, offset in ranges:
            self.sequence += 1
            path = self.transfer_dir/f'readback-{self.sequence}.bin'
            returned = self.read(address, len(data), path)
            if returned != data:
                raise upload_fault('readback', address, data, source, observed=returned, offset=offset)
            self.remember_transfer(path, address, data)
        self.usb_source_off('upload-digest')

    def upload_credential(self, address, data):
        """Write the credential record and verify it by readback without any file: the source and the readback are
        anonymous memory files, so no byte of the record reaches the evidence directory, the queue or the disk."""
        base = images.load('board_sealed', ROOT/'tools/check-a733-smp.py')
        readback = os.memfd_create('wifi-readback', os.MFD_CLOEXEC)
        try:
            with base.sealed_source(bytes(data)) as (sealed, fd):
                self.sequence += 1
                self.tx('write', hex(address), sealed, 'read', hex(address), len(data), f'/proc/self/fd/{readback}',
                        timeout=max(30, len(data)*2/100000+10), pass_fds=(fd, readback))
            returned = os.pread(readback, len(data)+1, 0)
        finally:
            os.close(readback)
        if returned != bytes(data):
            # No byte, digest or difference offset of the record leaves this process.
            raise UploadFault('Wi-Fi credential readback differs; execution refused.',
                              {'site': 'upload-readback', 'address': hex(address), 'bytes': len(data), 'source': 'wifi-credential'})

    def residue_marker(self):
        return (getattr(self.args, 'credential_residue', None) or CREDENTIAL_RESIDUE)/f'{self.args.port}.json'

    def mark_residue(self, region):
        save(self.residue_marker(), {'port': self.args.port, 'address': region['address'], 'bytes': region['bytes'],
                                     'reason': 'the run\'s volume held the Wi-Fi credential file',
                                     'evidence': str(self.evidence), 'time': time.time()})

    def region_is_zero(self, region):
        """Read the region into an anonymous memory file (no path, no log) and report whether every byte is zero."""
        readback = os.memfd_create('credential-zero-check', os.MFD_CLOEXEC)
        try:
            self.sequence += 1
            self.tx('read', hex(region['address']), region['bytes'], f'/proc/self/fd/{readback}', pass_fds=(readback,))
            data = os.pread(readback, region['bytes']+1, 0)
        finally:
            os.close(readback)
        require(len(data) == region['bytes'], 'Credential region readback is the wrong size.')
        return not any(data)

    def zero_credential(self, region, label='dram-zero'):
        """Make the credential region zero and prove it by a readback: 'wiped-by-os' when it already reads zero,
        'zeroed-by-runner' after the write. A fresh FEL instance (a watchdog return) has its DRAM brought up again first.
        Removes the marker. Raises when it cannot: the marker then stays."""
        require(not self.failed, 'A failed FEL transaction forbids further requests.')
        require(not self.record.get('no_return'), 'The board did not return to FEL.')
        if self.reset_since_dram:
            self.dram(label)
        if self.region_is_zero(region):
            state = 'wiped-by-os'
        else:
            self.upload_credential(region['address'], bytes(region['bytes']))  # the write and its readback, which must be zero
            require(self.region_is_zero(region), 'The credential region did not read zero after the zero write.')
            state = 'zeroed-by-runner'
        self.residue_marker().unlink(missing_ok=True)
        return state

    def finish_credential(self, result):
        """On every exit of a run that began a credential upload: zero the region and read it back, and record the
        region, the size and whether it read zero. If that cannot run, the entry records that the credential may remain and
        the marker keeps the port's next credential run from starting until a zero write succeeds. Never raises an
        ordinary error."""
        region = self.credential_region
        if region is None or self.record.get('credential_wipe'):
            return
        info = {'address': hex(region['address']), 'bytes': region['bytes']}
        try:
            info.update(state=self.zero_credential(region), readback_zero=True)
        except BaseException as error:
            info.update(state='may-remain', readback_zero=False, reason=f'{type(error).__name__}: {error}'[:300],
                        residue_marker=str(self.residue_marker()))
            result['credential_may_remain'] = True
            self.record['credential_may_remain'] = True
            if not isinstance(error, Exception):
                result['credential_wipe'] = info
                raise
        result['credential_wipe'] = info
        self.record['credential_wipe'] = info
        self.journal()

    def clear_stale_residue(self, required):
        """At the start of a run: zero a region an earlier run left marked. A credential run (required) is refused when that
        fails; another run records it and goes on."""
        path = self.residue_marker()
        if not path.exists():
            return
        try:
            marked = json.loads(path.read_text())
            state = self.zero_credential({'address': int(marked['address']), 'bytes': int(marked['bytes'])}, 'dram-zero-start')
            self.record['credential_residue_cleared'] = {'address': hex(marked['address']), 'bytes': marked['bytes'], 'state': state}
        except Exception as error:
            self.record['credential_residue_remains'] = f'{type(error).__name__}: {error}'[:300]
            if required:
                raise ValueError('A Wi-Fi credential may remain in this board\'s DRAM from an earlier run and a zero write failed (%s); '
                                 'credential runs are refused until a zero write succeeds.' % error) from None

    def deliver_credential(self, plan):
        """Write the Wi-Fi card file (tools/wifi-credential.py card_file) from memory into the cluster the bench volume
        reserves for /sunstone/wifi/network (plan['credential']), after the volume's upload and before launch."""
        region = plan.get('credential')
        if self.credential is None:
            require(region is None, 'The plan reserves a Wi-Fi file but the runner holds no credential.')
            return
        require(region and region['bytes'] == len(self.credential), 'The volume reserves no Wi-Fi file of the card size.')
        # The marker is durable before the first byte leaves this process: a crash, a hang or a board that never returns
        # then leaves a record that the region may hold the credential.
        self.credential_region = {'address': region['address'], 'bytes': region['bytes']}
        self.mark_residue(self.credential_region)
        self.upload_credential(region['address'], self.credential)
        self.credential[:] = bytes(len(self.credential))
        self.credential = None
        self.record['wifi_delivered'] = True

    def sanity(self):
        require('soc=00001903(A733)' in self.tx('version'), 'Target is not A733.')
        # readl uses SRAM scratch at 0x71000; preserve it before any ROM check.
        before = self.read(0x71000, 0x200, self.evidence/f'rom-scratch-{self.sequence}.bin')
        words = [int(x, 16) for x in self.tx(*[x for a in (0x20, 0x24, 0x28, 0x3c, 0x40)
                                             for x in ('readl', hex(a))]).split()]
        require(words == [0xeb00008f, 0xe3a00911, 0xe3a0193d, 0xe3a0605c, 0xea00004d], 'Forced-FEL ROM entry differs.')
        self.upload(0x71000, images.write(self.evidence/f'rom-scratch-restore-{self.sequence}.bin', before))
        self.mark_power_epoch()

    def mark_power_epoch(self):
        """Record the reset words of this instance, clear a first-stage gate record and set the cold-boot marker.

        A card first stage boots the card only while the marker reads zero, which means the RTC supply was lost
        (docs/designs/card-fel-recovery.md). A board that powers up in FEL never runs the gate, so the runner sets
        the marker at every contact; without it the first watchdog return would boot the card."""
        try:
            values, contact = crumbs.parse_contact(self.tx(*crumbs.contact_arguments()))
        except ValueError as error:
            raise ValueError('Reset word readback differs.') from error
        # The RTC words and WDT0 status, read before this contact writes anything: after a run that never returned they
        # are the only record of where it stopped.
        entry = {'sequence': self.sequence, 'words': values, 'contact': contact, 'gate': crumbs.gate_record(values['flag'])}
        commands = []
        # ROM can reach FEL before the gate consumes a request. Clear it
        # before the next reset can unexpectedly boot the card.
        boots = values['flag'] in (crumbs.BOOT_ONCE, crumbs.RUNNING, crumbs.RETRAIN, crumbs.TRIAL_A, crumbs.TRIAL_B)
        if entry['gate'] or boots:
            commands += ['writel', hex(crumbs.RESET_WORDS['flag']), '0x0']
        if values['marker'] & 0xffff != crumbs.MARKER_SET:
            commands += ['writel', hex(crumbs.MARKER), hex(crumbs.MARKER_KEYED)]
        if commands:
            after = [int(x, 16) for x in self.tx(*commands, 'readl', hex(crumbs.RESET_WORDS['flag']),
                                                 'readl', hex(crumbs.MARKER)).split()]
            entry.update(flag_after=after[0], marker_after=after[1])
            require(after[0] == 0 or not (entry['gate'] or boots),
                    'The first-stage gate record or card boot request did not clear.')
            require(after[1] & 0xffff == crumbs.MARKER_SET, 'The cold-boot marker did not read back after its keyed write.')
        if getattr(self.args, 'marker_clear_test', False) and not self.record.get('power_epoch'):
            self.marker_clear_test()
        self.record.setdefault('power_epoch', []).append(entry)
        self.journal()

    def marker_clear_test(self):
        """Test once, at first contact, whether software can clear the cold-boot marker, then set it again.

        The manual says only a keyed write sets bits 15:0 to 0x16aa; it does not say whether a keyed write of zero
        clears them. If it can, the runner can let a single reset take the cold path. WDT0 must read disarmed, so no
        reset can occur between the clear and the restore, and a run that fails to restore stops before launch.
        The next first contact sets the marker in any case."""
        mode = int(self.tx('readl', hex(crumbs.WDT_MODE)), 16)
        require(not mode & 1, 'The marker clear test needs WDT0 disarmed.')
        values = [int(x, 16) for x in self.tx('writel', hex(crumbs.MARKER), hex(crumbs.MARKER_CLEAR), 'readl', hex(crumbs.MARKER),
                                             'writel', hex(crumbs.MARKER), hex(crumbs.MARKER_KEYED), 'readl', hex(crumbs.MARKER)).split()]
        require(len(values) == 2, 'Marker clear test readback differs.')
        self.record['marker_clear_test'] = {'wdt_mode': mode, 'after_clear': values[0], 'after_restore': values[1],
                                            'clearable': values[0] & 0xffff == 0}
        self.journal()
        require(values[1] & 0xffff == crumbs.MARKER_SET, 'The cold-boot marker did not read back after the clear test restored it.')

    def usb_source_off(self, phase, enforce=True):
        usb_power.observe(self, phase)
        if enforce:
            usb_power.enforce(self)

    def arm(self, mode, clear=True):
        self.recovery_deadline = self.now()+crumbs.interval(mode)+10
        args = crumbs.arm_arguments(mode)
        if not clear:
            args = args[len(crumbs.WORDS)*3:]
        self.armed = True
        self.tx(*args)
        values = [int(x,16)&0xffff for x in self.tx('readl', hex(crumbs.WDT_MODE), 'readl', hex(crumbs.WDT_CONFIG),
                                                  'readl', hex(crumbs.WDT_OUTPUT)).split()]
        require(values == [mode, 1, 2], 'WDT0 arm readback differs.')

    def arm_s_wdg(self):
        """Arm S_WDG, the CPUS-domain watchdog, beside WDT0: WDT0's 16 s mode, whole-system reset, the RTC clock."""
        self.s_wdg_armed = True     # before the first write, so a failure part way through is disarmed too
        self.tx('writel', hex(S_WDG_MODE), hex(crumbs.KEY), 'writel', hex(S_WDG_OUTPUT), hex(crumbs.KEY|2),
                'writel', hex(S_WDG_CONFIG), hex(crumbs.KEY|1), 'writel', hex(S_WDG_MODE), hex(crumbs.KEY|0xb1),
                'writel', hex(S_WDG_RESTART), '0x14af')
        values = [int(x,16)&0xffff for x in self.tx('readl', hex(S_WDG_MODE), 'readl', hex(S_WDG_CONFIG),
                                                  'readl', hex(S_WDG_OUTPUT)).split()]
        require(values == [0xb1, 1, 2], 'S_WDG arm readback differs.')

    def disarm_s_wdg(self):
        """Disarm S_WDG after a return that was not a reset (the helper's RMR); the ROM disarms it only on its reset path."""
        raw = self.tx('writel', hex(S_WDG_MODE), hex(crumbs.KEY), 'readl', hex(S_WDG_MODE))
        try:
            mode = int(raw, 16)
        except ValueError as error:
            self.failed = True
            raise TransportFailure('Invalid S_WDG disarm readback; state unknown.') from error
        if mode & 1:
            self.failed = True
            raise TransportFailure('S_WDG disarm readback stayed enabled; state unknown.')
        self.s_wdg_armed = False

    def disarm(self):
        # The failure paths that disarm WDT0 come here, so an S_WDG the runner armed is disarmed with it; left armed, it
        # would reset the board about 18 s later, in the middle of the next run.
        if self.s_wdg_armed:
            self.disarm_s_wdg()
        raw = self.tx('writel', hex(crumbs.WDT_MODE), hex(crumbs.KEY), 'readl', hex(crumbs.WDT_MODE))
        try:
            value = int(raw,16)
        except ValueError as error:
            self.failed = True
            raise TransportFailure('Invalid WDT0 disarm readback; state unknown.') from error
        self.confirm_disarmed(value)

    def confirm_disarmed(self, value):
        self.armed = bool(value&1)
        if self.armed:
            self.failed = True
            raise TransportFailure('WDT0 disarm readback stayed enabled; state unknown.')

    def returned(self):
        raw = self.tx(*crumbs.return_arguments())
        try:
            before,after,words,reset_words = crumbs.parse_return(raw)
        except ValueError as error:
            # A host decoder failure must not leave a possibly armed image or
            # quarantine a healthy returned instance. Verify disarm separately.
            self.disarm()
            self.observe_return_power('invalid-return-report')
            raise RuntimeError('Invalid watchdog return report: '+str(error)) from error
        self.confirm_disarmed(after)
        gate = crumbs.gate_record(reset_words['flag'])
        self.record['watchdog_return'] = {'before': before, 'after': after, 'words': words, 'reset_words': reset_words,
                                          'gate': gate, 'mode_at_reset': crumbs.effective_mode(before, gate)}
        self.journal()
        if gate or reset_words['flag'] == crumbs.FEL_REQUEST:
            # The first-stage gate disarmed WDT0 on its warm path; its record carries the mode it read. Without a gate the
            # OS stop's FEL request stays in GP2; the next OS launch requires GP2 clear (tools/board_images.py launcher).
            cleared = self.tx('writel', hex(crumbs.RESET_WORDS['flag']), '0x0', 'readl', hex(crumbs.RESET_WORDS['flag']))
            require(int(cleared, 16) == 0, 'The first-stage gate record or FEL request did not clear.')
        self.observe_return_power('native-return')
        return crumbs.effective_mode(before, gate),after,words

    def observe_return_power(self, phase):
        # Preserve the copied WDT/breadcrumb origin before a cleanup failure.
        # The caller classifies these bytes before any DRAM result read.
        try:
            self.usb_source_off(phase, enforce=False)
        except (usb_power.PowerFault, TransportFailure) as error:
            self.record['usb_vbus_cleanup_failure'] = str(error)
            self.record['cleanup_failure'] = str(error)
            if isinstance(error, TransportFailure):
                self.quarantine(str(error))
            self.journal()

    def wait(self, seconds, old=None):
        old = self.identity if old is None else old
        deadline = self.now() + seconds
        self.deadline = deadline
        enumerated_at = None
        while True:
            try:
                # Only the ROM's FEL device (bcdDevice 0x02b3): an OS image's USB0 device keeps the ROM's IDs and is
                # not a return.
                node = self.access.discover(self.args.port)
                current = self.access.identity(node)
                if current != old:
                    enumerated_at = self.now() if enumerated_at is None else enumerated_at
                if current != old and os.access(node, os.R_OK | os.W_OK):
                    # Do not send a request before udev grants the new node.
                    self.adopt(node)
                    self.failed = False
                    self.deadline = None
                    self.reset_since_dram = True
                    return
            except (FileNotFoundError, PermissionError, ValueError):
                pass
            # A new instance has enumerated, so the board did return: only udev's permission grant is late, which a loaded
            # host delays. Give it a further 30 s instead of reporting no return.
            if self.now() >= deadline and not (enumerated_at is not None and self.now() < enumerated_at+30):
                # A serving OS at the deadline (every OS run serves until stopped, and a card boots again after a
                # hang) is reclaimed once; this process already holds the port's board lock.
                node = None if self.record.get('reclaimed') else self.os_node()
                if node is None:
                    break
                fel = self.reclaim_os(node, 'deadline')
                self.adopt(fel)
                self.failed = False
                self.deadline = None
                self.reset_since_dram = True
                return
            self.sleep(.05)
        self.record['no_return'] = True
        raise NoReturn(f'No accessible new FEL instance within {seconds:g} seconds.')

    def reset(self):
        old = self.identity
        self.arm(0x41, clear=False)
        self.wait(14, old)
        self.disarm()
        self.usb_source_off('fresh-fel')
        self.sanity()
        self.record['fresh_fel'] = True

    def boot_once(self, run_seconds, measure=None, usb0_run=()):
        """Boot the card once under test control: write the boot-once value to GP2, reset through WDT0 and launch nothing.

        The first-stage gate on the card replaces the value with its cold record and boots boot0, DRAM training, the stage-2
        monitor and the slot's resident image. The OS serves until the runner's limit (run_seconds), then the wait
        reclaims it with `reboot usb` (reclaim_os), and the reset takes the gate's warm path to FEL.
        The epoch starts with the software reset (WDT_SRST_REG) from a disarmed WDT0. No FEL session exists while the board
        is away; the wait is the worked deadline of boot_once_deadline(). The words at the next contact are read in one
        transaction before the gate record is cleared, and are recorded as boot_once.

        With `measure`, the card's stopping stage 2 never enters the image and the pass is its stop (BOOT_ONCE_MEASURES);
        the wait has no session term. For 'os' the epoch starts with the runner's 0x41 expiry instead.

        With `usb0_run` (--usb0-run), the runner runs those commands over USB0 while the image runs (usb0_commands()); the
        boot deadline and reset checks are independent of the command results."""
        flag, marker = crumbs.RESET_WORDS['flag'], crumbs.MARKER
        stop = BOOT_ONCE_MEASURES[measure] if measure else None
        terms = boot_once_deadline(0 if measure else run_seconds, measure)
        record = self.record['boot_once'] = {'gp2_written': crumbs.BOOT_ONCE, 'deadline': terms, 'passed': False,
                                             'measure': measure}
        values = [int(x, 16) for x in self.tx('writel', hex(flag), hex(crumbs.BOOT_ONCE), 'readl', hex(flag), 'readl', hex(marker),
                                              'readl', hex(crumbs.RTC + 0x100)).split()]
        require(len(values) == 3, 'Boot-once readback differs.')
        record.update(gp2_readback=values[0], marker_before=values[1], tag_before=values[2])
        if values[0] != crumbs.BOOT_ONCE:
            self.tx('writel', hex(flag), '0x0')
            self.journal()
            raise ValueError('The boot-once value read back 0x%08x from GP2; refused before any reset.' % values[0])
        require(values[1] & 0xffff == crumbs.MARKER_SET, 'The cold-boot marker is not set; refused before any reset.')
        self.journal()
        old = self.identity
        armed_at = self.now()
        if not stop or stop['start'] == 'srst':
            # As srst(): from a disarmed WDT0 (A733 manual 8.3.6.3); the board may leave USB before the request reports.
            mode = int(self.tx('readl', hex(crumbs.WDT_MODE)), 16) & 0xffff
            require(not mode & 1, 'The software reset starts from a disarmed WDT0; it read mode 0x%x.' % mode)
            try:
                self.tx('writel', hex(WDT_SRST), hex(WDT_SRST_RESET), timeout=SRST_REQUEST_S)
                record['start'] = 'srst completed'
            except TransportFailure as error:
                record['start'] = 'srst transport failure: %s' % str(error)[:200]
        else:
            self.arm(0x41)
        self.recovery_deadline = armed_at+terms['total_s']
        record['reset_armed'] = True
        self.journal()
        if self.fel:
            self.fel.release()          # the card boots: no FEL work until the board is back, as while an uploaded image runs
        if usb0_run:
            self.usb0_commands(record, armed_at+terms['total_s'], usb0_run)
            run = record['usb0_run']
            failure = usb0_failure(run)
            run['passed'] = failure is None
            if failure:
                run['failure'] = failure
            if run['ended'] == LEFT_RUNNING:
                # As after a power-up: the OS renews WDT0, a hang boots the card again, and the port's next run reclaims it.
                record['passed'] = True
                self.journal()
                return
        self.wait(max(0, armed_at+terms['total_s']-self.now()), old)
        if self.fel:
            self.fel.acquire()
        record['seconds_to_return'] = round(self.now()-armed_at, 3)
        self.returned()
        back = self.record['watchdog_return']
        words, reset = back['words'], back['reset_words']
        if reset['flag'] == crumbs.BOOT_ONCE:
            self.tx('writel', hex(flag), '0x0')  # the gate never consumed it; the next contact must not boot the card
        decoded = crumbs.decode(words, words['tag'])
        record.update(wdt_mode_before=back['before'], wdt_mode_after=back['after'], reset_words=reset, gate=back['gate'],
                      breadcrumbs=words, decoded=decoded, last=words['last'], stop_value=words['last'] & 0xffff)
        # Every boot ends with the REBOOT_USB stop: a `reboot usb` over USB0 (--usb0-run), or the wait's reclaim at the
        # runner's limit (wait(), reclaim_os). The OS has no stop of its own at its application's end.
        expected = card_stop_words()
        if measure:
            expected.update(tag=crumbs.STAGE2_TAG, gp2=stop['gp2'], last=stop['last'])
        observed = {'gp2': reset['flag'], 'marker': reset['marker'], 'last': words['last'], 'fault': words['fault']}
        if measure:
            observed['tag'] = words['tag']
        record['expected'], record['observed'] = expected, observed
        # The card gate records the time of every reset that finds the OS running (a hang or an expiry) in TAG
        # (include/a733_card_fel_gate.h). A TAG whose times differ from those before the boot means the board reset and
        # booted the card again during this run; the words at the end are then the last boot's, and the run does not pass.
        loop_before, loop_after = crumbs.card_loop(record['tag_before']), crumbs.card_loop(words['tag'])
        record['card_loop_resets'] = bool(loop_after and loop_after != loop_before)
        record['passed'] = bool(observed == expected and (measure or decoded['this_run']) and not decoded.get('board_failure')
                               and not record['card_loop_resets'])
        self.journal()

    def usb0_commands(self, record, deadline, commands):
        """--usb0-run: once the OS USB0 device (bcdDevice 0x0100) appears on this port with access, run each command on a
        newly opened channel (tools/usb0_console.py), then a request the OS must refuse, then the first command again to show
        the OS kept serving. Records each step under boot_once.usb0_run. A transport or protocol failure ends the steps. A FEL
        device on the port ends the search. An unexpected exit status fails the test and the sequence continues.

        The stop commands (apps/os/ssh-info.c) change what follows them. After `reboot` exits 0 the card boots again, so
        the steps go on with the OS device of the next boot, a new device node (rebooted_s). After `reboot usb` the board
        resets to FEL and the steps end there. After `halt` the OS keeps USB0 and the steps go on with the same device.
        The step @stall sends usb0-hold's stall request (apps/usb0-hold/main.c), so the image hangs; the steps go on with
        the OS device of the boot after WDT0's reset (recovered_s), or end when FEL enumerates first.
        With the step @leave, last, the run ends once the others have finished, and the board keeps serving."""
        console = images.load('board_usb0_console', ROOT/'tools/usb0_console.py')
        result = record['usb0_run'] = {'commands': list(commands), 'steps': []}
        started = self.now()

        def os_device(previous=None):
            """The accessible OS USB0 device on the port other than PREVIOUS; None, with result['ended'], if FEL comes
            first or the deadline passes."""
            while self.now() < deadline:
                for revision, kind in ((self.access.OS_REVISION, 'os'), (self.access.ROM_REVISION, 'fel')):
                    try:
                        found = self.access.discover(self.args.port, revision=revision)
                    except (OSError, ValueError):
                        continue
                    if kind == 'fel':
                        result['ended'] = 'FEL enumerated before the OS device'
                        return None
                    if found != previous and os.access(found, os.R_OK | os.W_OK):
                        return found
                self.sleep(.05)
            result['ended'] = 'no accessible OS USB0 device before the deadline'
            return None

        node = os_device()
        if node is None:
            self.journal()
            return
        result['os_device_s'] = round(self.now()-started, 3)
        lines = [('run', *images.usb0_command(line)) for line in commands if line != LEAVE_STEP]
        for kind, line, expected in lines + [('refused', None, None)] + lines[:1]:
            step = {'kind': kind, 'command': line, 'at_s': round(self.now()-started, 3)}
            if kind == 'run':
                step['expected_status'] = expected
            result['steps'].append(step)
            try:
                # The boot's deadline bounds every step; the OS bounds each command itself (apps/os/console.c).
                seconds = deadline-self.now()
                if seconds <= 0:
                    raise TimeoutError('the boot deadline passed')
                if kind == 'refused':
                    step['reason'] = console.refused(node, seconds=seconds)
                elif line == STALL_STEP:
                    state, _ = console.request(node, USB0_HOLD_STALL, min(seconds, STOP_REPLY_S))
                    # ss_host_reply.state (include/sunstone_app.h) is pending, ready or failed.
                    step['state'] = state
                    if state != 1:
                        raise ValueError(f'USB0 stall returned state {state}, expected ready (1).')
                    step['status'] = 0
                elif line == WIFI_STEP:     # the --wifi network, as `sunstone.py usb setup` sends it; only the step's name is recorded
                    entry = load_wifi(self.args.wifi, getattr(self.args, 'wifi_fingerprint', None))
                    step['status'], _ = console.run(node, shlex.join(
                        ['setup', 'wifi', 'bench', entry['ssid'], entry['pmk'].hex()]), seconds)
                else:
                    step['status'], output = console.run(node, line, seconds)
                    step['output'] = output.decode(errors='replace')
            except Exception as error:      # Recorded: the OS may have left, or failed.
                step['error'] = f'{type(error).__name__}: {error}'[:300]
                result['ended'] = 'step failed'
                result['passed'] = False
                self.usb0_error(console, error)
                self.journal()
                return
            step['seconds'] = round(self.now()-started-step['at_s'], 3)
            self.journal()
            if kind == 'run' and step['status'] == 0 and line == STALL_STEP:
                # The image stops reporting: WDT0 resets the board, and the gate's cold path boots the card again when
                # the OS was serving until stopped (GP2's running value), or enters FEL.
                node = os_device(node)
                if node is None:
                    self.journal()
                    return
                result.setdefault('recovered_s', []).append(round(self.now()-started, 3))
                self.journal()
                continue
            if kind == 'run' and step['status'] == 0 and line.split()[:1] == ['reboot']:
                if line.split() == ['reboot', 'usb']:
                    result['ended'] = 'reboot usb'
                    self.journal()
                    return
                node = os_device(node)
                if node is None:
                    self.journal()
                    return
                result.setdefault('rebooted_s', []).append(round(self.now()-started, 3))
                self.journal()
        result['ended'] = LEFT_RUNNING if LEAVE_STEP in commands else 'complete'
        self.journal()

    def watch_expiry(self, armed_at, variant):
        """Leave WDT0 armed after a re-arm without a disarm and wait for its reset (docs/board-runner.md, "WDT0 re-arm expiry test").

        The board has shown expiry only after an arming from mode 0; this measures whether a re-arm over an enabled WDT0
        resets the board, and when. WDT0 is read without a disarm. If no new instance appears by the interval plus 10 s,
        the board is still in FEL on the current instance, so the runner disarms WDT0 there and records that no reset came."""
        mode = int(self.tx('readl', hex(crumbs.WDT_MODE)), 16) & 0xffff
        interval = crumbs.interval(mode)
        record = self.record['rearm_expiry'] = {'variant': variant, 'mode': mode, 'interval_s': interval,
                                                'deadline_s': interval+10, 'reset': None}
        self.recovery_deadline = armed_at+interval+10
        self.journal()
        try:
            self.wait(max(0, armed_at+interval+10-self.now()))
        except NoReturn:
            self.record.pop('no_return', None)
            self.disarm()
            record.update(reset=False, seconds_waited=round(self.now()-armed_at, 3))
            self.journal()
            return False
        record.update(reset=True, seconds_after_arm=round(self.now()-armed_at, 3))
        self.journal()
        return True

    def rearm_runner(self):
        """Arm WDT0 at 0x41 from mode 0, then write mode 0xb1 and restart it with no disarm between, and time the reset."""
        mode = int(self.tx('readl', hex(crumbs.WDT_MODE)), 16) & 0xffff
        require(not mode & 1, 'The re-arm test starts from a disarmed WDT0; it read mode 0x%x.' % mode)
        self.arm(0x41)
        values = [int(x, 16) & 0xffff for x in self.tx('writel', hex(crumbs.WDT_MODE), hex(crumbs.KEY|0xb1),
                                                        'writel', hex(crumbs.WDT_RESTART), '0x14af',
                                                        'readl', hex(crumbs.WDT_MODE), 'readl', hex(crumbs.WDT_CONFIG),
                                                        'readl', hex(crumbs.WDT_OUTPUT)).split()]
        armed_at = self.now()
        self.record['rearm_writes'] = {'mode_before': mode, 'readback': values}
        self.journal()
        require(values == [0xb1, 1, 2], 'The re-arm readback differs: %s.' % values)
        return self.watch_expiry(armed_at, 'runner')

    def srst(self):
        """--rearm-expiry srst: reset the board through WDT0's software reset register, FEL only (docs/designs/card-boot.md, stage 0).

        A733 manual 8.3.6.3: WDT_SRST_REG at 0x02050008 takes the key 0x16aa in bits 31:16, and bit 0 resets the system; the
        watchdog functions should be disabled when it is used. The runner reads WDT0 disarmed, writes the key with bit 0 and waits
        for a new FEL instance, which a reset reaches through the card gate's warm path. The board may leave USB before the FEL
        request reports, so a request that fails at the transport still counts as sent. If no new instance appears within
        SRST_WAIT_S and the request completed, the board is still in FEL on the same instance: the register did not reset it."""
        mode = int(self.tx('readl', hex(crumbs.WDT_MODE)), 16) & 0xffff
        require(not mode & 1, 'The software reset test starts from a disarmed WDT0; it read mode 0x%x.' % mode)
        record = self.record['rearm_expiry'] = {'variant': 'srst', 'mode': mode, 'interval_s': 0, 'deadline_s': SRST_WAIT_S,
                                                'reset': None}
        self.recovery_deadline = self.now()+SRST_WAIT_S
        sent_at = self.now()
        try:
            self.tx('writel', hex(WDT_SRST), hex(WDT_SRST_RESET), timeout=SRST_REQUEST_S)
            record['request'] = 'completed'
        except TransportFailure as error:
            record['request'] = 'transport failure: %s' % str(error)[:200]
        self.journal()
        try:
            self.wait(max(0, sent_at+SRST_WAIT_S-self.now()))
        except NoReturn:
            if record['request'] != 'completed':
                raise  # the request failed and the board did not return: its state is unknown
            self.record.pop('no_return', None)
            words = [int(x, 16) for x in self.tx('readl', hex(WDT_SRST), 'readl', hex(crumbs.WDT_MODE)).split()]
            record.update(reset=False, seconds_waited=round(self.now()-sent_at, 3), srst_after=words[0], mode_after=words[1] & 0xffff)
            self.journal()
            return False
        record.update(reset=True, seconds_after_arm=round(self.now()-sent_at, 3))
        self.journal()
        return True

    def rearm_stage2(self):
        """Replay the WDT0 history of the 2026-11-14 boot-once card boot without boot0 and time the reset.

        The runner's 0x41 expiry resets the board through the card gate's warm path (reset()). On the new instance the
        replay (boot/a733/rearm-stage2.S) runs the gate's cold-path arming, 0xb1 from mode 0; REARM_STAGE2_GAP_S later, in
        place of boot0 and the stage-2 load, it runs stage 2's arm(), which disarms that arming and arms 0x41. Both run with
        the FEL execute command and return to FEL, so a 0x41 that never expires leaves the board in FEL on the same
        instance, where watch_expiry() disarms it."""
        # The separation holds only while boot0 leaves WDT0's clock source alone and the gate can reach FEL: refuse, before
        # any WDT0 write, a first contact with the crystal selected (LOSC_CTRL bit 0) or a nonzero ROM redirect word.
        contact = self.record['power_epoch'][0]['contact']
        redirects = [contact[name] for name in ('redirect_flag', 'redirect_entry', 'alternate_flag')]
        require(not contact['losc_ctrl'] & 1 and not any(redirects),
                'The stage-2 re-arm test requires the RTC on its RC source and clear ROM redirect words at first contact; '
                'it read LOSC_CTRL 0x%x and redirect words %s.' % (contact['losc_ctrl'], [hex(x) for x in redirects]))
        mode = int(self.tx('readl', hex(crumbs.WDT_MODE)), 16) & 0xffff
        require(not mode & 1, 'The re-arm test starts from a disarmed WDT0; it read mode 0x%x.' % mode)
        self.reset()
        record = self.record['rearm_writes'] = {'mode_before': mode, 'power_epoch': len(self.record.get('power_epoch', []))}
        replay = images.build_rearm_stage2(self.evidence/'rearm-stage2')
        record['replay_sha256'] = images.sha(replay)
        self.upload(images.REARM_GATE, replay)
        self.upload(images.REARM_RESULT, images.write(self.evidence/'rearm-result-blank.bin', bytes(images.REARM_RESULT_BYTES)))
        self.armed = True
        gate_at = self.now()
        self.recovery_deadline = gate_at+crumbs.interval(0xb1)+10
        self.journal()
        self.tx('exe', hex(images.REARM_GATE))
        self.sleep(max(0, gate_at+REARM_STAGE2_GAP_S-self.now()))
        self.tx('exe', hex(images.REARM_STAGE2))
        armed_at = self.now()
        record.update(images.rearm_results(self.read(images.REARM_RESULT, images.REARM_RESULT_BYTES,
                                                     self.evidence/'rearm-result.bin')))
        record['gap_s'] = round(armed_at-gate_at, 3)
        self.journal()
        return self.watch_expiry(armed_at, 'stage2')

    def finish_pending(self):
        """A host error cannot release an armed run before its reset deadline."""
        if self.armed and not self.failed:
            self.recovering = True
            self.wait(max(0, self.recovery_deadline-self.now()))
            self.disarm()
            self.usb_source_off('pending-return')

    def dram(self, label='dram'):
        owner = self
        class Access:
            def __getattr__(self, name):
                return getattr(owner.access, name)
            @contextlib.contextmanager
            def board_lock(self):
                yield owner.node
        class Base:
            def __getattr__(self, name):
                return getattr(images.load('board_ddr_base', ROOT/'tools/check-a733-smp.py'), name)
            @staticmethod
            def stop_after_failure(record, save_record, quarantine, error, **kwargs):
                record['failure'] = str(error)
                save_record()
            @staticmethod
            def hold_ownership():
                pass
        class Guard:
            @staticmethod
            def check_health():
                pass
            @staticmethod
            @contextlib.contextmanager
            def reenumeration(*args):
                yield {'count': 1}
        self.ddr_access, self.ddr_base, self.ddr_guard = Access(), Base(), Guard()
        sid = [int(x,16) for x in self.tx(*[v for n in range(4) for v in ('readl', hex(0x03006200+4*n))]).split()]
        require(len(sid) == 4, 'SID readback differs.')
        self.record['sid'] = sid
        training = images.load('board_training', ROOT/'tools/training-record.py')
        selected = None
        rejected = []
        # The directory contains only coordinator-installed per-SID records.
        for path in sorted(self.args.training_dir.glob('*.bin')):
            try:
                parsed = training.parse(path.read_bytes())
            except (ValueError,struct.error,OSError) as error:
                rejected.append({'path':str(path),'reason':str(error)})
                continue
            if parsed['chip_id'] == sid:
                selected = path
                break
        self.record['dram_record_rejections'] = rejected
        self.ddr_arguments = ['--fel', str(self.args.fel), '--build', str(self.args.ddr_restore if selected else self.args.ddr_build),
                              '--evidence', str(self.evidence/label)]
        if selected:
            self.ddr_arguments += ['--record', str(selected), '--fallback-build', str(self.args.ddr_build)]
        self.record['dram_training_record'] = str(selected) if selected else None
        self.journal()
        try:
            # run-ddr keeps its checked restore/fallback sequence. Injection
            # replaces only ownership, transactions and terminal failure policy.
            with (self.evidence/(label+'.log')).open('w') as log, contextlib.redirect_stdout(log), contextlib.redirect_stderr(log):
                try:
                    runpy.run_path(str(ROOT/'tools/run-ddr.py'), init_globals={'BOARD_RUNNER': self})
                except SystemExit as status:
                    if status.code not in (0, 3, None):
                        raise DramFailure(str(status)) from status
            outcome = json.loads((self.evidence/label/'run.json').read_text())
            require(outcome.get('complete'), 'DRAM bring-up did not complete.')
            # Restore fallback may have changed the instance inside run-ddr.
            self.adopt(self.access.discover(self.args.port))
            self.usb_source_off('ddr-complete')
            self.reset_since_dram = False
        except (TransportFailure, NoReturn, usb_power.PowerFault):
            raise
        except DdrPowerAbort as error:
            raise usb_power.PowerFault(str(error)) from error
        except DdrAbort as error:
            raise TransportFailure(str(error)) from error
        except (ValueError, RuntimeError) as error:
            if self.failed:
                raise TransportFailure(str(error)) from error
            raise DramFailure(str(error)) from error

    def ddr_transaction(self, node, identity, record, save_record, commands, timeout):
        # run-ddr may have awaited a WDT reset through metadata only.
        if node != self.node or identity != self.identity:
            require(self.access.identity(node) == identity, 'DDR returned identity changed.')
            self.adopt(node)
            self.failed = False
            try:
                self.usb_source_off('ddr-new-instance')
            except usb_power.PowerFault as error:
                raise DdrPowerAbort(str(error)) from error
        record['device_access_attempted'] = True
        record['launch_attempted'] |= 'exe' in commands
        # The full-training and cache-off helpers predate host WDT support.
        # Supervise every native helper while retaining the restore sequence.
        helper = 'exe' in commands and int(str(commands[list(commands).index('exe')+1]),0) in (0x71000, 0x85000)
        restore_armed = self.armed
        if helper and not restore_armed:
            self.arm(0xb1, clear=False)
        # The DDR script arms/disarms WDT with combined transactions.
        disarmed = False
        for i, op in enumerate(commands):
            if op == 'writel' and int(str(commands[i+1]),0) == crumbs.WDT_MODE:
                if int(str(commands[i+2]),0)&1:
                    self.armed = True
                    self.recovery_deadline = self.now()+crumbs.interval(int(str(commands[i+2]),0))+10
                else:
                    disarmed = True
        try:
            result = self.tx(*commands, timeout=timeout)
            if disarmed:
                try:
                    value = int(result.split()[-1],16)
                except (ValueError,IndexError) as error:
                    self.disarm()
                    raise RuntimeError('Invalid DDR watchdog disarm report.') from error
                self.confirm_disarmed(value)
            if helper and not restore_armed:
                self.disarm()
            if 'exe' in commands:
                try:
                    self.usb_source_off('ddr-helper-return')
                except usb_power.PowerFault as error:
                    raise DdrPowerAbort(str(error)) from error
        except TransportFailure as error:
            record['transport_failed'] = True
            save_record()
            # A failed request to the old instance terminates that instance.
            # Do not let run-ddr's legacy fallback retry it.
            raise DdrAbort(str(error)) from error
        save_record()
        return result

    # One PMIC byte through S_TWI0 from the host takes about seven FEL requests; a phase, nine SCL periods, is under 1 ms
    # at the slowest 10 kHz divisor the read admits, so the bound covers the host's own scheduling, not the bus.
    PMIC_READ_SECONDS = 2.0

    def twi_phase(self, writes, done, until):
        """Write each (offset, value) of S_TWI0 in WRITES, then read CNTR and STAT until DONE(cntr, stat) or UNTIL (the
        host's monotonic clock). Returns (cntr, stat, done)."""
        twi = state.TWI0
        reads = ['readl', hex(twi + 0x0c), 'readl', hex(twi + 0x10)]
        words = [x for offset, value in writes for x in ('writel', hex(twi + offset), hex(value))]
        while True:
            cntr, stat = (int(v, 16) for v in self.tx(*words, *reads).split())
            if done(cntr, stat) or time.monotonic() >= until:
                return cntr, stat, done(cntr, stat)
            words = []

    def pmic_byte(self, register, trace):
        """One PMIC register byte read through S_TWI0 from the host, in the PMIC driver's byte-mode sequence (apps/os/boot.c
        pmic_byte): START, address 0x36 to write, the register, a repeated START, 0x36 to read, the byte without ACK. Each
        phase writes DATA (when it sends a byte) and CNTR, then reads CNTR until INT_FLAG and requires the phase's status.
        STOP ends the transaction whatever happened, and SRST follows only when the bus does not return to idle. None for
        any other status (a NACK among them) or a phase not done in PMIC_READ_SECONDS; TRACE records it."""
        until, value, failed = time.monotonic() + self.PMIC_READ_SECONDS, None, None
        phases = ((None, 0x68, 0x08), (0x6c, 0x48, 0x18), (register, 0x48, 0x28), (None, 0x68, 0x10),
                  (0x6d, 0x48, 0x40), (None, 0x48, 0x58))
        for index, (data, control, status) in enumerate(phases):
            writes = ([(0x08, data)] if data is not None else []) + [(0x0c, control)]
            cntr, stat, flagged = self.twi_phase(writes, lambda c, t: c & 8, until)
            if not (flagged and cntr & 0xf4 == 0x40 and stat & 0xff == status):
                failed = {'register': register, 'phase': index, 'cntr': cntr, 'stat': stat}
                break
        else:
            value = int(self.tx('readl', hex(state.TWI0 + 0x08)).split()[0], 16) & 0xff
        cntr, stat, idle = self.twi_phase([(0x0c, 0x58)], lambda c, t: not c & 0x10 and t & 0xff == 0xf8,
                                          time.monotonic() + self.PMIC_READ_SECONDS)
        if not idle:
            cntr, stat, idle = self.twi_phase([(0x18, 1)], lambda c, t: c & 0xff == 0x40 and t & 0xff == 0xf8,
                                              time.monotonic() + self.PMIC_READ_SECONDS)
            trace.append({'register': register, 'srst': True, 'idle': idle, 'cntr': cntr, 'stat': stat})
        if failed:
            trace.append(failed)
        return value if idle else None

    def rails_at_target(self):
        """The rails before an OS launch, read inside this FEL instance (docs/board-runner.md, "The rails before a launch").
        True only when DCDC3 and DCDC5 read 800 mV through S_TWI0, with the CPU domains at their boot words, the speed bin
        and the DCXO as the pinned helper admits them: the one entry on which the helper writes nothing, so it and its
        return's re-enumeration need not run. Every other finding, a NACK or a timeout returns False and the helper runs as
        before; the read never refuses a run. The record keeps the words, the bytes read and the path taken."""
        record = self.record['rails_read'] = {'path': 'helper'}
        addresses = state.RAILS_READ_WORDS
        values = [int(v, 16) for v in self.tx(*[x for a in addresses for x in ('readl', hex(a))]).split()]
        require(len(values) == len(addresses), 'Rails read word count differs.')
        words = dict(zip(addresses, values))
        record['words'] = {hex(a): v for a, v in words.items()}
        findings, pmic, trace = state.rails_bus_findings(words), None, []
        if not findings:
            pmic = {}
            for name, register in state.PMIC_RAIL_REGISTERS:
                pmic[name] = self.pmic_byte(register, trace)
                if pmic[name] is None:
                    pmic = None
                    break
            findings = state.rails_value_findings(pmic)
        record.update(pmic=pmic, findings=findings, path='helper' if findings else 'read-only')
        if trace:
            record['twi'] = trace
        if pmic:
            record.update(dcdc3_uv=state.pmic_dcdc_mv(pmic['dcdc3']) * 1000 if state.pmic_dcdc_mv(pmic['dcdc3']) else None,
                          dcdc5_uv=state.pmic_dcdc_mv(pmic['dcdc5']) * 1000 if state.pmic_dcdc_mv(pmic['dcdc5']) else None)
        if not findings:
            self.record['rails'] = {'complete': True, 'path': 'read-only', 'already_normalized': True, 'written': [],
                                    'entry_dcdc3_uv': 800000, 'entry_dcdc5_uv': 800000, 'dcdc3_uv': 800000,
                                    'dcdc5_uv': 800000, 'boot_clock_domains': 3}
        self.journal()
        return not findings

    def rails(self, phase='rails'):
        # The pinned helper before an OS launch: it reads both CPU rails at FEL and lowers each one that is off 800 mV,
        # from any voltage between 800 mV and the bin's top point (board bundle 33), and writes nothing to a rail already
        # at 800 mV. It runs before the launch, after the run's own DRAM setup, because an OS run ends in a system reset
        # that loses DRAM, so no helper can run after it: whatever a run leaves, the next OS run's helper restores.
        helper, expected, reservation = self.args.rail_helper, state.RAIL_HELPER_SHA256, RAIL_HELPER_DRAM
        evidence = self.evidence/phase
        evidence.mkdir(parents=True, exist_ok=True)
        data = helper.read_bytes()
        require(hashlib.sha256(data).hexdigest() == expected, 'Rail helper binary differs from the pinned one.')
        oscillator = int(self.tx('readl','0x07090160'),16)
        require((oscillator>>14)&3==2 and oscillator&0x10000002==0x10000002,
                'Rail helper requires the enabled raw 26 MHz oscillator.')
        require(len(data) <= reservation[1], 'Rail helper exceeds its linked reservation.')
        regions = [reservation, (0x42000000, 16384)]
        # The helper writes into the load region the image is about to use, so its bytes are restored.
        backups = images.backup_dram(self, regions, phase)
        self.record.update(dram_dirty=True, dram_restored=False)
        self.record.setdefault('rail_dram_backups', {})[phase] = backups
        self.journal()
        self.upload(0x41000000, images.write(evidence/'rail-helper.bin',data))
        self.upload(0x42000000, images.write(evidence/'rail-blank.bin', bytes(16384)))
        # This exact legacy helper returns via RMR but does not disarm WDT0.
        # Both watchdogs count interval b, 512k cycles of the RTC 32 kHz clock: 16 s on a crystal, 18.2 s on the RC
        # oscillator the boards run on. WDT0 on DCXO/750 (configuration 0x101) never expired on port 3-1
        # (1797224171580466432-3f9a39a9, and this helper's hang in 1797224585906014487-d3b029d4, which needed a replug),
        # and WDT0 cannot reset the board in an epoch its own expiry started, which a helper may run in; S_WDG resets it
        # there (apps/os/watchdog.c). Complete return/disarm strictly before 14 s; never infer live DDR after that.
        # BOOTTIME includes host suspend, unlike monotonic().
        armed_at, armed_wall = self.elapsed_now(), self.wall_now()
        self.arm(0xb1)
        self.arm_s_wdg()
        self.tx('reset64', '0x41000000')
        self.wait(26)
        self.disarm_s_wdg()
        before, after, words = self.returned()
        elapsed = self.elapsed_now()-armed_at
        # The host's elapsed time includes its own scheduling: under load a normal run measured 16.8 s against a usual 2 s,
        # and a refusal on it quarantined a healthy instance. The countdown ran on the board, so the decision rests on
        # what the board and the kernel report:
        #  * the helper returned the board to FEL, which enumerated a new instance whose device node the kernel created at
        #    that moment (instance_created); its distance from the host's stamp before the arm bounds the board's time from
        #    arming to return, from above (the countdown starts inside the arm transaction, after the stamp);
        #  * the WDT0 mode read on that instance still held the armed value and the disarm that followed read back clear;
        #  * the host talked to that same instance until the disarm, and a watchdog expiry in between would have removed
        #    its node, so the transactions would have failed (tx verifies the node's identity before every request).
        # A return later than the cutoff by the kernel's clock, or one the kernel cannot date, falls back to the host's
        # elapsed time.
        created = self.instance_created(self.node)
        enumerated = created-armed_wall if created is not None else None
        usable = enumerated is not None and 0 <= enumerated < 3600
        basis, deciding = ('kernel', enumerated) if usable else ('host', elapsed)
        self.record['rail_return'] = {'seconds':elapsed,'enumerated_seconds':enumerated,'decided_by':basis,
            'watchdog_configuration':1,'s_wdg':True,
            'source_hz':32768,'mode_before_disarm':before,'mode_after_disarm':after,'cutoff_seconds':14}
        run = {'return': self.record['rail_return'], 'evidence': str(evidence)}
        self.record.setdefault('rail_runs', {})[phase] = run
        if not (before&0xffff==0xb1 and not after&1 and 0<=deciding<14):
            self.record.update(dram_lost=True,setup_watchdog_reset=True)
            raise ValueError('Rail helper possible watchdog reset; no DRAM result read; rails were not normalized.')
        usb_power.enforce(self)
        data = self.read(0x42000000, 16384, evidence/'rail-result.bin')
        values = struct.unpack_from('<16Q', data)
        require(values[3] <= 16384-257, 'Invalid rail helper log length.')
        log = data[256:256+values[3]].decode(errors='replace')
        (evidence/'rail.log').write_text(log)
        # The helper performs all boot-clock, speed-bin and PMIC readbacks.
        self.record['rails'] = dict(images.rail_result(values, log), path='helper')
        run['image_sha256'] = expected
        run['rails'] = self.record['rails']
        images.restore_dram(self, backups, regions)
        self.record.update(dram_restored=True, dram_dirty=False)
        run['dram_restored'] = True
        self.journal()

    def live_state(self):
        words = state.WORDS
        values = [int(v,16) for v in self.tx(*[x for a in words for x in ('readl', hex(a))]).split()]
        require(len(values) == len(words), 'Live state word count differs.')
        return {'identity': self.identity, 'port': self.args.port, 'words': {hex(a):v for a,v in zip(words,values)}}

    def npu_on_state(self):
        # Match power_domains level()/coherent(): gated PPU reads only, no
        # engine access and no request that could power an OFF domain ON.
        proof = {'source': 'fresh read-only FEL under the port lock', 'status': 'refused',
                 'raw': [], 'words': {}}
        self.record['npu_on_admission'] = proof
        def read_words(addresses):
            raw = self.tx(*[item for address in addresses for item in ('readl', hex(address))])
            proof['raw'].append({'addresses': [hex(a) for a in addresses], 'stdout': raw})
            self.journal()
            values = [int(value, 16) for value in raw.split()]
            require(len(values) == len(addresses), 'Incomplete NPU entry state readback.')
            for address, value in zip(addresses, values):
                require(0 <= value <= 0xffffffff, 'Invalid NPU entry state readback.')
                proof['words'][hex(address)] = value
            self.journal()
        read_words([0x070101ac])
        require(proof['words']['0x70101ac'] & 1, 'PCK clock gate is closed; PPU access refused.')
        read_words([0x020025c0, 0x020025e0])
        require(all(proof['words'][hex(address)] & mask == mask
                    for address, mask in images.NPU_ENTRY_GATES.items()),
                'NPU fabric gate is closed; PPU access refused.')
        read_words(images.NPU_PCK4)
        images.validate_npu_on(proof['words'])
        proof['status'] = 'ON'
        self.journal()
        return proof['words']

    def stage_transfers(self, info):
        """Only disposable launch bytes use RAM. Keep recovery files and raw captures in the run directory."""
        args = self.args
        if (not getattr(args, 'image_store', None) or getattr(args, 'keep_transfers', False) or args.storage_write or
                images.preserving(args) or info.get('card_fel_recovery')):
            return
        try:
            if all(free >= floor for free, floor in zip(host_space.volume('/dev/shm'), host_space.TMP_MINIMUM)):
                # If copying a failure back fails too, record where the private scratch remains.
                self.scratch = tempfile.TemporaryDirectory(prefix='sunstone-uploads-', dir='/dev/shm', delete=False)
                self.transfer_dir = Path(self.scratch.name)
                (self.transfer_dir/'bundle').mkdir()
        except OSError:
            if self.transfer_dir != self.evidence:
                self.scratch.cleanup()
            self.transfer_dir = self.evidence  # Detailed mode on hosts without usable tmpfs.

    def remember_transfer(self, path, address, data):
        if self.transfer_dir != self.evidence and path.is_relative_to(self.transfer_dir):
            name = str(path.relative_to(self.transfer_dir))
            require(image_store.TRANSFER.fullmatch(name), 'Unrecognized staged transfer.')
            self.transfers[name] = {'address': address, 'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}

    def finish_transfers(self):
        if self.transfer_dir == self.evidence:
            return
        if not self.journal_error and image_store.transfer_success(self.record):
            save(self.evidence/'transfers.json', self.transfers)
        else:
            # A failed upload can leave a partial readback which never passed the comparison.
            shutil.copytree(self.transfer_dir, self.evidence, dirs_exist_ok=True)
            failure = self.record.get('first_failure') or {}
            if isinstance(failure.get('source'), str):
                failure['source'] = failure['source'].replace(str(self.transfer_dir) + '/', str(self.evidence) + '/')
        self.scratch.cleanup()
        self.transfer_dir = self.evidence

    def prepare(self, info):
        if 'usb_vbus_probe_profile' in info.get('symbols', {}):
            usb_power.admit_diagnostic(self)
        live = {} if info.get('native_probe') or self.args.kind=='probe' else self.live_state()
        if live.get('words'):
            self.record['live_words'] = dict(live['words'])
        if images.npu_on_required(info):
            live['words'].update(self.npu_on_state())
        plan = images.prepare(self.args, info, live, self.evidence/'bundle',
                              staging=self.transfer_dir/'bundle')
        plan['failure_return'] = bool(info.get('failure_return'))
        return plan

    def launch(self, plan):
        preserve = images.preserving(self.args)
        if not preserve and plan.get('format') == 'generic':
            # The pre-launch rail helper restored its own bytes; nothing else is saved or restored.
            self.record.update(dram_unsaved=True, dram_restored=False)
        if plan.get('format') == 'generic':
            # No DRAM preservation: an OS bench run ends with a system reset (images.policy refuses --preserve-dram).
            images.validate_uploads(plan)
        verification = images.upload_verification(plan, getattr(self.args, 'verify', 'readback'))
        self.record['upload_verify'] = {'mode': verification['mode'], 'reason': verification['reason'],
                                        'digest_bytes': sum(Path(s).stat().st_size for _, s in verification['digest']),
                                        'batches': []}
        if verification['mode'] == 'digest':
            # DRAM uploads are written once and verified on the board; the launcher SRAM is written after the helper ran.
            later, pending = [], []
            for address, source in plan['uploads']:
                if (address, source) in verification['digest']:
                    pending.append((address, self.upload(address, source, readback=False), source))
                elif images.LAUNCHER_SRAM[0] <= address < images.LAUNCHER_SRAM[1]:
                    later.append((address, source))
                else:
                    self.upload(address, source)
            self.verify_digests(pending)
            for address, source in later:
                self.upload(address, source)
        else:
            for address, source in plan['uploads']:
                self.upload(address, source)
        self.deliver_credential(plan)
        self.record['launch_attempted'] = True
        self.journal()
        self.arm(plan['watchdog']['mode'])
        if plan.get('format') == 'card-fel-recovery':
            images.load('arm_card_fel_recovery', ROOT/'tools/card_recovery.py').arm(self, plan)
        recovery = images.load('card_fel_recovery_launch', ROOT/'tools/card_recovery.py') \
            if plan.get('format') == 'card-fel-recovery' else None
        launched = self.now()
        # The first OS renewal also arms S_WDG for 16 s. If WDT0 stalls after a previous
        # expiry the backup alone may return us to FEL. A new instance ends the wait early.
        mode = 0xb1 if plan.get('format') == 'generic' else plan['watchdog']['mode']
        self.recovery_deadline = launched + run_limit(plan) + crumbs.interval(mode) + 10
        if recovery:
            require(plan['launch'] == ['exe', '0x52000'] and plan['launch_seconds'] == recovery.EXE_SECONDS,
                    'Card recovery requires its direct SRAM entry and bounded execute transaction.')
            # The gate re-enters the ROM; the disconnect can lose this request's status.
            self.tx(*plan['launch'], recovery_launch=True, timeout=plan['launch_seconds'])
        else:
            self.tx(*plan['launch'])
        if self.fel:
            self.fel.release()          # the board runs the application: no host-timed work until it returns
        if plan.get('format') == 'generic':
            return self.bench(plan, launched)
        self.wait(run_limit(plan) + crumbs.interval(mode) + 10)
        if self.fel:
            self.fel.acquire()
        if recovery:
            recovery.receipt(self, launched)
            if getattr(self.args, 'rearm_expiry', None) == 'gate':
                # The proof re-armed WDT0 to 0xb1 over the runner's 0x41 and re-entered FEL; wait for that arming's reset.
                return rearm_outcome(self, self.watch_expiry(launched, 'gate'))
        before, after, words = self.returned()
        elf = self.args.image if self.args.image.suffix == '.elf' else None
        decoded = crumbs.decode(words, plan['epoch'], elf)
        self.record['breadcrumbs'] = decoded
        save(self.evidence/'breadcrumbs.json', decoded)
        require(not after & 1, 'WDT0 did not disarm after return.')
        self.record['rom_returned'] = True
        # The recovery gate leaves WDT0 re-armed; the runner disarmed it in returned().
        gate_armed = bool(recovery) and recovery.gate_return(
            plan, before, self.record['card_recovery_return']['seconds_after_exe'])
        resident = plan.get('lifetime') == 'resident'
        stopped = resident and resident_stop_reset(self.record['watchdog_return']['reset_words'])
        if (self.watchdog_reset_seen(before) or stopped) and not gate_armed:
            self.record['dram_lost'] = True
            # A resident run ends with the OS's REBOOT_USB stop, the wait's reclaim at the runner's limit (wait(),
            # reclaim_os), and EL3's reset, WDT0 disarmed (D2). RTC SRAM is authoritative after reset; no DRAM result
            # survives.
            self.record['expected_reset'] = bool(
                stopped and decoded.get('this_run') and
                decoded.get('last', {}).get('stage') == crumbs.EL3_STOP and
                decoded['last']['value'] == resident_stop_value(OS_STOP_REBOOT_USB) and decoded['last'].get('core') == 0 and
                not decoded.get('fault') and not words['fault'] and not decoded.get('board_failure') and
                not self.record.get('cleanup_failure'))
            return 'watchdog-reset'
        if plan.get('lifetime') == 'resident':
            raise UnresolvedReturn('Resident qualification returned without its expected watchdog reset.')
        if plan.get('format') == 'card-fel-recovery':
            if not (gate_armed and decoded['this_run'] and recovery.accepted(plan, self.record)):
                raise UnresolvedReturn('Card recovery lacks the matching retained SRAM gate receipt.')
            self.record['normal_return'] = True
            usb_power.enforce(self)
            return 'returned'
        # An image that links the failure return may return after its first
        # failure; the record is then in the breadcrumbs and in its result.
        # Any other return that carries a failure record stays unresolved.
        if not (decoded['this_run'] and decoded.get('last',{}).get('stage') == crumbs.RETURN_ROM and
                decoded['last']['value'] == 0 and not decoded.get('fault') and
                (not decoded.get('board_failure') or plan.get('failure_return'))):
            raise UnresolvedReturn('Return lacks the matching RETURN_ROM breadcrumb.')
        self.record['failure_return'] = bool(decoded.get('board_failure'))
        self.record['normal_return'] = True
        usb_power.enforce(self)
        return 'returned'

    def bench(self, plan, launched):
        """An OS bench run (docs/board-runner.md). The OS runs until it is stopped. The runner waits for the OS device
        (bcdDevice 0x0100), polls the result (SS_HOST_RESULT_OP) until the OS reports it ready (the application finished),
        sends `halt` and waits for the halt (the OS reads memory only once halted, SS_HOST_MEMORY_OP), reads the result
        and the OS's records over USB0 (images.capture), then sends `reboot usb` (reclaim_os): the EL3 stop resets the
        system with GP2 asking for FEL. The run has no length of its own: a run whose result is not ready when the runner's
        limit (--run-seconds, from launch) passes is reclaimed the same way. A board that never serves USB0, or an OS that
        hangs or fails, stops renewing the host-armed WDT0, whose reset finds GP2 without the running value, so the board
        comes back in FEL; the wait for it is the limit plus the backup interval and the re-enumeration margin. Either way the
        crumbs are read at FEL (returned()). 'returned' when the result was read and the board stopped with `reboot usb`;
        'watchdog-reset' otherwise."""
        console = images.load('board_usb0_console', ROOT/'tools/usb0_console.py')
        run_end = launched + run_limit(plan)
        bench = self.record['bench'] = {}
        captured, node = None, None
        while node is None and self.now() < run_end:
            node = self.os_node()
            if node is None:
                try:
                    if self.access.identity(self.access.discover(self.args.port)) != self.identity:
                        break           # a new FEL instance: the board reset before it served USB0
                except (OSError, ValueError):
                    pass
                self.sleep(.05)
        if node is not None:
            bench['os_s'] = round(self.now()-launched, 3)
            channel = None
            try:
                channel = console.Channel(node)
                status = console.result_status(channel, time.monotonic() + max(0, run_end - self.now()))
                bench['result_s'] = round(self.now()-launched, 3)
                if status is not None:
                    bench['result_status'] = status
                    self.record['failure_return'] = status == console.RESULT_FAILED
                    # The OS does not stop at its application's end: the runner halts it, and the halt steps the stop
                    # classes up to the CPU clock (STOP_BOUND_S at most). The command runs on its own channel.
                    channel.close()
                    channel = None
                    bench['halt_status'], _ = console.run(node, 'halt', STOP_REPLY_S + STOP_SHARED_S)
                    require(bench['halt_status'] == 0, 'The OS refused the halt.')
                    channel = console.Channel(node)
                    console.await_halt(channel, plan['geometry']['output_address'], time.monotonic() + STOP_BOUND_S)
                    bench['halted_s'] = round(self.now()-launched, 3)
                    self.usb0 = channel
                    self.record['usb0_serving'] = True
                    try:
                        captured = images.capture(self, plan, self.args)
                    finally:
                        self.usb0 = None
                        self.record['usb0_serving'] = False
            except Exception as error:   # Recorded; the reset below decides how the run ended.
                bench['error'] = f'{type(error).__name__}: {error}'[:300]
                self.usb0_error(console, error)
            finally:
                if channel is not None:
                    try:
                        channel.close()
                    except Exception:
                        pass
            self.journal()
            node = self.os_node()
        if node is not None:
            fel = self.reclaim_os(node, 'stop' if captured is not None else 'limit')
            self.adopt(fel)
            self.failed = False
            self.deadline = None
            self.reset_since_dram = True
        else:
            self.wait(max(1, self.recovery_deadline - self.now()))
        if self.fel:
            self.fel.acquire()
        before, after, words = self.returned()
        decoded = crumbs.decode(words, plan['epoch'], self.args.image if self.args.image.suffix == '.elf' else None)
        self.record['breadcrumbs'] = decoded
        save(self.evidence/'breadcrumbs.json', decoded)
        require(not after & 1, 'WDT0 did not disarm after return.')
        self.record['dram_lost'] = True
        last = decoded.get('last', {})
        stopped = (decoded.get('this_run') and last.get('stage') == crumbs.EL3_STOP and last.get('core') == 0 and
                   resident_stop_reset(self.record['watchdog_return']['reset_words']))
        reclaimed = any(entry['phase'] == 'stop' for entry in self.record.get('reclaimed', ()))
        if captured is not None and reclaimed and stopped and last['value'] == resident_stop_value(OS_STOP_REBOOT_USB):
            self.bench_captured = captured
            self.record['normal_return'] = True
            usb_power.enforce(self)
            return 'returned'
        # A run reclaimed at the runner's limit ends with the same `reboot usb` stop: the board came back as asked, so the
        # reset is expected, though the run has no result.
        limited = any(entry['phase'] == 'limit' for entry in self.record.get('reclaimed', ()))
        self.record['expected_reset'] = bool(stopped and limited and last['value'] == resident_stop_value(OS_STOP_REBOOT_USB) and
                                             not decoded.get('fault') and not words['fault'] and
                                             not self.record.get('cleanup_failure'))
        return 'watchdog-reset'

    def capture(self, plan):
        if getattr(self, 'bench_captured', None) is not None:
            return self.bench_captured      # read over USB0 before the stop (bench)
        try:
            return images.capture(self, plan, self.args)
        except BaseException as error:
            if plan.get('format') == 'card-fel-recovery':
                self.quarantine('Card first-stage recovery proof unverified: '+str(error))
            if plan.get('format') == 'generic':
                if images.preserving(self.args):
                    if not self.record.get('dram_restored'):
                        self.quarantine('Native retirement or DRAM restoration unverified: '+str(error))
                elif not self.record.get('native_retirement_validated'):
                    # A development run promised no DRAM; only unproven retirement matters.
                    self.quarantine('Native retirement unverified: '+str(error))
            if isinstance(error, ValueError):
                raise Mismatch(str(error)) from error
            raise


# A resident OS ends with its stop (power-plan D2): on `reboot usb` the OS runs its quiesce classes, parks cores 1-7 and calls EL3, which writes LAST
# as stage 0x0111 with status 6 (OS_STOP_STATUS) in bits 15:12 and the detail below them, the FEL request to GP2, disarms WDT0 and resets the system through WDT_SRST_REG
# (apps/os/boot.patch, resident_reset). The detail is the target (apps/os/cpu-return.h: 3 REBOOT_USB, 4 DEADLINE) with no
# overrun (0x8), faulted-owner (0x10) or unparked-core (0x20) flag on a clean stop. The card gate (D3) keeps LAST and stores
# its request record with the WDT0 mode it read, 0 after EL3's disarm.
OS_STOP_STATUS, OS_STOP_REBOOT_USB = 6, 3


def resident_stop_value(target):
    """LAST's low half after a clean resident stop to TARGET."""
    return OS_STOP_STATUS << 12 | target


def card_stop_words():
    return {'gp2': BOOT_ONCE_RETURN_RECORD, 'marker': crumbs.MARKER_KEYED,
            'last': crumbs.EL3_STOP << 16 | resident_stop_value(OS_STOP_REBOOT_USB), 'fault': 0}


def observed_boot_failure(result, slot):
    """First contact preserves the stop words before GP2 is cleared. A live FEL alone cannot prove a card boot."""
    replies = result.get('boot_console', {})
    for command in BOOT_OBSERVATIONS:
        if replies.get(command, {}).get('status') != 0:
            return f'No successful reply to {command} from a running OS.'
    timeline = replies['info diag/boot-timeline']['output']
    fields = dict(word.split('=', 1) for word in timeline.split() if '=' in word)
    if any(fields.get(key) != str(slot[key]) for key in ('slot', 'generation')):
        return 'The running slot or generation differs from the manifest.'
    if fields.get('app_finished') != 'false' or not all(
            re.fullmatch(r'[1-9][0-9]*', fields.get(key, '')) for key in ('os_ready_ticks', 'app_main_ticks')):
        return 'The timeline does not show a running application.'
    if not re.search(r'^app/.* sample_ticks=[1-9][0-9]*\b', replies['info app']['output'], re.MULTILINE):
        return 'No application sample was available.'
    if result['reclaimed'][0].get('status') != 0:
        return 'The OS did not acknowledge reboot usb.'
    epoch = result['power_epoch'][0]
    words, contact = epoch['words'], epoch['contact']
    actual = dict(gp2=words['flag'], marker=words['marker'], last=contact['rtc_104'], fault=contact['rtc_110'])
    if actual != card_stop_words() or crumbs.card_loop(contact['rtc_100']):
        return 'The first contact has a different stop record or a boot loop.'


def resident_stop_reset(reset_words):
    """True when the reset words show the OS's resident stop ending: the card gate's request record, or the request itself
    when no gate ran."""
    gate = crumbs.gate_record(reset_words.get('flag', 0))
    return bool(gate and gate['requested']) or reset_words.get('flag') == crumbs.FEL_REQUEST


# The card boot under test control (--boot-once-slot). The epoch starts with the software reset, as in the stage-2 runs.
# The boot ends with the resident stop above: GP2 holds the gate's request record (WARM, REQUESTED, mode 0) and LAST the
# REBOOT_USB stop after a `reboot usb` over USB0 (--usb0-run, or the wait's reclaim at the runner's limit).
BOOT_ONCE_GATE_COLD_MODE = 0xb1  # the gate arms WDT0 with this mode on its cold path; it covers boot0, DRAM training (about 5.1 s) and the package load
BOOT_OBSERVATIONS = ('info diag/boot-timeline', 'info app', 'df')
BOOT_ONCE_RETURN_RECORD = crumbs.GATE_STAGE << 16 | crumbs.GATE_FLAGS['warm'] | crumbs.GATE_FLAGS['requested']
# The stop's own bound, for the wait: six quiesce classes (WORK to PMIC) at the shared bound
# OS_FAILURE_RETURN_US, 3 s, a chosen value (apps/os/cpu-return.h); the console reply's drain, 2 x SS_HOST_CONSOLE_WAIT_MS
# (include/sunstone_host.h); and the park of cores 1-7 at the shared bound. An image whose owners declare longer bounds
# (an application window, storage writes) can take longer; its run then ends unresolved at the deadline, not misjudged.
STOP_CLASSES, STOP_SHARED_S, STOP_REPLY_S = 6, 3, 2
STOP_BOUND_S = STOP_CLASSES * STOP_SHARED_S + STOP_REPLY_S + STOP_SHARED_S
# --boot-once-measure STAGE: the card's stopping stage 2 ends the boot in STAGE (tools/boot_chain.py measurable()). For each
# STAGE: how the runner starts the epoch, the gate record and LAST word that pass, and the deadline's stop term.
#   os: the 2026-11-14 diagnostic build parks after its 0x41 arming (LAST step 0x0f); the warm record of a 0x41 expiry.
#   stage2: the stopping build (boot/a733/stage2/loader.c, A733_STAGE2_STOP_ARMED) marks step 0x0e and resets the system
#   through WDT_SRST_REG, so the gate's warm record reads WDT0 mode 0. The runner starts the epoch the same way: both
#   card boots that did not return started from a WDT0 expiry (docs/designs/card-boot.md, stage 2). If neither that
#   reset nor the gate's 0xb1 comes, the build returns through ROM 0x20 STOP_WAIT_S (26 s) after its last WDT0 restart.
#   stage2-expiry: the expiry build (A733_STAGE2_STOP_EXPIRY) marks step 0x0e and stops restarting WDT0, so the pass is the
#   gate's warm record of its 0xb1 expiry with LAST still 0x0c030e00 (failure mode F5 of docs/designs/card-boot.md). With no
#   expiry 26 s after the last restart it marks 0x0c030e03 and resets through WDT_SRST_REG (warm record mode 0); if that
#   fails as well, the stopping build's re-arm and second 26 s wait follow (fallback_wait_s).
BOOT_ONCE_MEASURES = {
    'os': {'start': 'wdt0', 'gp2': 0x0c024041, 'last': 0x0c030f00, 'stop_s': crumbs.interval(0x41)},
    'stage2': {'start': 'srst', 'gp2': 0x0c024000, 'last': 0x0c030e00, 'stop_s': 26},
    'stage2-expiry': {'start': 'srst', 'gp2': 0x0c0240b1, 'last': 0x0c030e00, 'stop_s': 26, 'fallback_s': 26},
}
BOOT_ONCE_SLOT_LOAD_S = 30      # the stage-2 loader's bound for the whole slot load (docs/boot-slots.md)
BOOT_ONCE_MARGIN_S = 10         # the FEL re-enumeration margin every runner wait uses
# --run-seconds' default: how long the runner lets an OS run take before it sends `reboot usb`. An OS run has no length
# of its own, so this is the runner's judgement, not a measured bound. It covers the longest run any application in the tree
# bounds for itself, storage-write's worst case of about 124 s (its write units at the measured SD flush time, with card
# identification and initialization), with OS setup and margin; the longest arm-to-return time measured over 301 returned
# runs on 2026-11-02 is 41.59 s. A longer default
# only delays the reclaim of a run that stalls while its OS stays healthy; an OS that hangs is reset by WDT0 regardless. A
# run of a length its caller chooses (an interactive login, tools/sunstone.py) passes its own.
RUN_SECONDS = 180
# The fixed source checkouts of the queue's store (tools/board_revisions.py): the daemon's, and the one a submission's
# admission uses; each port's runner has 'run-PORT'.
DAEMON_SOURCE, SUBMIT_SOURCE = 'daemon', 'submit'
# --usb0-run's hang step and the request it sends (apps/usb0-hold/main.c USB0_HOLD_STALL).
STALL_STEP, USB0_HOLD_STALL = '@stall', 0x10
WIFI_STEP = '@wifi'
# --usb0-run's last step that ends the run with the card's OS serving, for a board in use.
LEAVE_STEP, LEFT_RUNNING = '@leave', 'left running'


REARM_WINDOW_S = 5  # a reset counts as the 16 s interval when it appears within this many seconds after it
# --rearm-expiry srst: WDT0's software reset register (A733 manual 8.3.6.3) and the key with bit 0, which resets the system.
WDT_SRST, WDT_SRST_RESET = 0x02050008, 0x16aa0001
# S_WDG (WDT_CPUS), the CPUS-domain watchdog: WDT0's register layout at 0x07021000 (A733 manual 8.3.5).
S_WDG_RESTART, S_WDG_CONFIG, S_WDG_MODE, S_WDG_OUTPUT = 0x0702100c, 0x07021010, 0x07021014, 0x07021018
# The FEL request's own bound: the board may leave USB while the request is in flight, and the wait for a new instance starts after it.
SRST_REQUEST_S = 3
# The wait for the reset's new instance: the request bound, the gate's warm path and enumeration (about 2 s measured after a WDT0
# reset), with margin for the host. A reset that comes within it matches; none means the register did not reset the board.
SRST_WAIT_S = 10
# --rearm-expiry stage2: the seconds between the gate's cold-path arming and stage 2's arm(), in place of boot0's DRAM training
# (about 5.1 s measured) and the package load, kept short so the gate's 0xb1 cannot expire first.
REARM_STAGE2_GAP_S = 3


def rearm_outcome(owner, reset):
    """Classify a re-arm expiry test. A reset in [interval, interval+5] s matches the prediction; an earlier reset means the
    re-arm was not applied (the 4 s arming fired); no reset means the re-armed WDT0 never expired."""
    record = owner.record['rearm_expiry']
    if not reset:
        record['matched'] = False
        owner.record['rearm_failure'] = 'No reset within %d s of the re-arm; WDT0 read 0x%x and was disarmed on the same instance.' % (
            record['deadline_s'], record['mode'])
        owner.journal()
        return 'failure-return'
    before, after, words = owner.returned()
    owner.record['dram_lost'] = True
    seconds = record['seconds_after_arm']
    record.update(mode_at_return=before, matched=record['interval_s'] <= seconds <= record['interval_s']+REARM_WINDOW_S)
    if not record['matched']:
        owner.record['rearm_failure'] = 'The reset came %.3f s after the re-arm, outside %d..%d s.' % (
            seconds, record['interval_s'], record['interval_s']+REARM_WINDOW_S)
    owner.journal()
    return 'watchdog-reset'


def srst_outcome(owner, reset):
    """Classify the software reset test: a new instance within SRST_WAIT_S matches; none, with the board still in FEL on the same
    instance, is a failure-return that leaves the port usable."""
    record = owner.record['rearm_expiry']
    if not reset:
        record['matched'] = False
        owner.record['rearm_failure'] = 'No reset within %d s of the software reset request; WDT_SRST read 0x%x.' % (
            SRST_WAIT_S, record['srst_after'])
        owner.journal()
        return 'failure-return'
    before, after, words = owner.returned()
    owner.record['dram_lost'] = True
    record.update(mode_at_return=before, matched=True)
    owner.journal()
    return 'watchdog-reset'


def rearm_stage2_outcome(owner, reset):
    """rearm_outcome() for the stage-2 replay, which counts only when the replayed arm() armed: a refusal before or after its
    disarm is the result instead, whatever reset follows."""
    outcome = rearm_outcome(owner, reset)
    stage2 = owner.record['rearm_writes']['stage2']
    if stage2['status'] != 1:
        owner.record['rearm_expiry']['matched'] = False
        owner.record['rearm_failure'] = "Stage 2's arming replay ended with status 0x%x: %s." % (stage2['status'], stage2['status_text'])
        owner.journal()
    return outcome


def boot_once_deadline(run_seconds, measure=None):
    """The worked deadline of a boot-once run, in seconds from the arming of WDT0, as named terms.

    start_s: the software reset request's bound; the reset enters the gate's cold path.
    gate_watchdog_s: the gate's 16 s WDT0 bounds boot0, DRAM training and the package load up to the stage-2 monitor.
    slot_load_s: the monitor restarts WDT0 while it loads the slot; the loader's whole-load bound.
    run_s: the runner's limit for the run (--run-seconds); the OS run has no length of its own. When it passes, the
    wait sends `reboot usb` (reclaim_os).
    stop_s: the OS's stop (STOP_BOUND_S), ending in EL3's software reset.
    reset_fallback_s: if that reset does not come, EL3 arms WDT0 at 0xb1 100 ms later; 16 s nominal, the board measured
    16.97 to 18.17 s, which the margin covers.
    margin_s: FEL re-enumeration after the final reset.
    A run that stops in stage 2 (`measure` 'stage2' or 'stage2-expiry') has, in place of the run and final terms,
    the stop's wait from its last restart (stop_wait_s), and for 'stage2-expiry' the second wait after a failed
    software reset (fallback_wait_s). The 'os' measure starts with the runner's 0x41 expiry (arm_expiry_s)."""
    if measure in ('stage2', 'stage2-expiry'):
        stop = BOOT_ONCE_MEASURES[measure]
        terms = {'start_s': SRST_REQUEST_S, 'gate_watchdog_s': crumbs.interval(BOOT_ONCE_GATE_COLD_MODE),
                 'slot_load_s': BOOT_ONCE_SLOT_LOAD_S, 'stop_wait_s': stop['stop_s'],
                 **({'fallback_wait_s': stop['fallback_s']} if 'fallback_s' in stop else {}), 'margin_s': BOOT_ONCE_MARGIN_S}
        terms['total_s'] = sum(terms.values())
        return terms
    if measure == 'os':
        terms = {'arm_expiry_s': crumbs.interval(0x41), 'gate_watchdog_s': crumbs.interval(BOOT_ONCE_GATE_COLD_MODE),
                 'slot_load_s': BOOT_ONCE_SLOT_LOAD_S, 'run_s': run_seconds,
                 'final_watchdog_s': BOOT_ONCE_MEASURES['os']['stop_s'],
                 'margin_s': BOOT_ONCE_MARGIN_S}
        terms['total_s'] = sum(terms.values())
        return terms
    terms = {'start_s': SRST_REQUEST_S, 'gate_watchdog_s': crumbs.interval(BOOT_ONCE_GATE_COLD_MODE),
             'slot_load_s': BOOT_ONCE_SLOT_LOAD_S, 'run_s': run_seconds, 'stop_s': STOP_BOUND_S,
             'reset_fallback_s': crumbs.interval(BOOT_ONCE_GATE_COLD_MODE), 'margin_s': BOOT_ONCE_MARGIN_S}
    terms['total_s'] = sum(terms.values())
    return terms


def port_idle(port):
    """Inspect only the host lock; never open a USB device."""
    with Path(f'/tmp/sunstoneos-a733-{port}.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return True
        except BlockingIOError:
            return False


def process_identity(pid):
    try:
        fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split()
        return {'pid':pid,'start_ticks':fields[19],'state':fields[0],
                'pgrp':int(fields[2]),'session':int(fields[3])}
    except (FileNotFoundError, ProcessLookupError):
        # A process that exits between the open and the read of its stat file
        # gives ESRCH. session_members scans every host process, so the daemon
        # met this race when unrelated processes exited (2026-12-10).
        return None


def process_alive(identity):
    current = process_identity(identity['pid'])
    return bool(current and current['start_ticks']==identity['start_ticks'] and current['state']!='Z')


def session_members(session):
    return [current for path in Path('/proc').iterdir() if path.name.isdigit()
            if (current:=process_identity(int(path.name))) and current['session']==session and current['state']!='Z']


@contextlib.contextmanager
def defer_shutdown():
    """Finish recording a new child before SIGTERM or Ctrl-C enters shutdown."""
    pending = []
    previous = {sig:signal.getsignal(sig) for sig in (signal.SIGTERM,signal.SIGINT)}
    for sig in previous:signal.signal(sig,lambda signum,frame:pending.append(signum))
    try:yield
    finally:
        for sig,handler in previous.items():signal.signal(sig,handler)
        if pending:signal.raise_signal(pending[0])


def retire_process_group(identity, timeout=3):
    """Stop one isolated runner session using pidfds, which cannot signal reused PIDs.

    Freeze the verified leader and its session helpers before termination so
    handlers cannot fork unrecorded children. Helpers must retain this session.
    """
    require(identity and identity.get('session')==identity['pid']==identity.get('pgrp'),
            'Runner has no recorded isolated process session; host retirement is unresolved.')
    require(identity['pid']!=os.getpid(), 'Refusing to stop the coordinator itself.')
    handles = {}
    def attach(current):
        pid = current['pid']
        fd = os.pidfd_open(pid)
        if not process_alive(current):
            os.close(fd)
            raise ValueError('Runner identity changed; refusing to signal a reused PID.')
        handles[pid] = (fd,current)
        return fd
    def send(fd, sig):
        try:signal.pidfd_send_signal(fd,sig)
        except ProcessLookupError:pass
    def members():
        return session_members(identity['pid'])
    try:
        current = process_identity(identity['pid'])
        require(current and current['start_ticks']==identity['start_ticks'] and process_alive(identity),
                'Runner identity is stale or stopped; refusing to signal its process group.')
        leader = attach(current)
        send(leader,signal.SIGSTOP)
        deadline = time.monotonic()+timeout
        while True:
            current = process_identity(identity['pid'])
            require(current and current['start_ticks']==identity['start_ticks'], 'Runner disappeared while freezing.')
            if current['state'] in ('T','t'):break
            require(time.monotonic()<deadline,'Runner could not be frozen; host retirement is unresolved.')
            time.sleep(.01)
        # Use pidfds for helpers too; a numeric process-group signal has a
        # PID-reuse race if another controller kills the leader concurrently.
        while True:
            found = members()
            for current in found:
                if current['pid'] not in handles:
                    send(attach(current),signal.SIGSTOP)
            if all(current['state'] in ('T','t') for current in found):break
            require(time.monotonic()<deadline,'Helpers could not be frozen; host retirement is unresolved.')
            time.sleep(.01)
        # Do not run termination handlers: they could issue device cleanup
        # commands or fork helpers after the verified group was frozen.
        for fd,_ in handles.values():send(fd,signal.SIGKILL)
        deadline = time.monotonic()+timeout
        while any(process_alive(current) for _,current in handles.values()) and time.monotonic()<deadline:
            time.sleep(.02)
        require(not members(),'Owned host processes remain; host retirement is unresolved.')
    finally:
        # A refusal must not strand a verified runner in SIGSTOP.
        for fd,_ in handles.values():
            send(fd,signal.SIGCONT)
            os.close(fd)


def run_reference(args):
    """The reference a queued run carries; the submission already validated it."""
    value = getattr(args, 'reference', None)
    if not value:
        return None
    if value == 'none':
        return {'none': True, 'approved_by': getattr(args, 'approved_by', None),
                'reason': getattr(args, 'reference_reason', None)}
    path, _, anchor = value.partition('#')
    return {'path': path, 'anchor': anchor}


def source_revisions(host_tree, image=None):
    """The revision of the source the image was built from, the host tree's and the daemon's, as separate fields.

    An image carries its own revision and a flag for uncommitted changes to tracked files, recorded at its build (cmake/sunstone-source-
    revision.cmake; board_images.embedded_source_revision). git_revision is that revision with git_revision_source 'image' and
    git_revision_dirty from the image. The HEAD of the host tree (--host-tree: the geometry, the run description and the return validation come
    from it) is read at run time, so it is not the image's revision when a worker committed after building: it is host_tree_git_revision,
    and git_revision_host_tree_mismatch is true when it differs from the image's (None without a host tree or an embedded revision).
    An image with no embedded revision (an older build) takes git_revision from the host tree, else from the board-queue checkout,
    as git_revision_source 'host-tree' or 'daemon-checkout'. daemon_git_revision is HEAD of the board-queue checkout whose code ran
    the queue; the revision of the stage-1 decoder record was this one, not the image's."""
    def head(tree):
        revision = subprocess.run(['git', '-C', str(tree), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
        status = subprocess.run(['git', '-C', str(tree), 'status', '--porcelain', '--untracked-files=no'], capture_output=True, text=True)
        return revision, bool(status.stdout.strip())
    daemon, daemon_dirty = head(ROOT)
    host, host_dirty = head(Path(host_tree).resolve()) if host_tree else (None, None)
    embedded = images.embedded_source_revision(image) if image else None
    if embedded and embedded['known']:
        revision, dirty, source = embedded['revision'], embedded['dirty'], 'image'
        mismatch = None if host is None else host != revision
    elif host_tree:
        revision, dirty, source, mismatch = host, host_dirty, 'host-tree', None
    else:
        revision, dirty, source, mismatch = daemon, daemon_dirty, 'daemon-checkout', None
    return {'git_revision': revision, 'git_revision_source': source, 'git_revision_dirty': dirty,
            'host_tree_git_revision': host, 'git_revision_host_tree_mismatch': mismatch, 'daemon_git_revision': daemon}


def run_image(args, backend=Live, guard=None):
    """Run ARGS' image on its board through BACKEND. GUARD (tools/usb_guard.py) applies USB safety to the run; the `run`
    command passes it for the live queue's boards."""
    started = time.monotonic()
    pressure_start = host_priority.pressure()
    evidence = args.evidence or CACHE/'board-queue/runs'/f'{time.time_ns()}-{args.port}-{uuid.uuid4().hex[:8]}'
    evidence = evidence_directory(evidence)
    result = {'schema': 'sunstone-board-result-v1', 'port': args.port, 'image': str(args.image),
              'kind': args.kind, 'lifetime': getattr(args, 'lifetime', 'returning'),
              'outcome': 'host-error', 'first_failure': None, 'durations': {},
              'evidence_path': str(evidence.resolve()), 'result_path': str((evidence/'result.json').resolve()),
              'quarantined': False, 'launch_attempted': False, 'time': time.time(), 'host_pressure': {'start': pressure_start},
              **source_revisions(getattr(args, 'host_tree', None), getattr(args, 'image', None))}
    result['dram_mode'] = 'preserved' if images.preserving(args) else 'development'
    result['reference'] = run_reference(args)
    owner = None
    stage = 'preflight'
    def timed(name, action):
        nonlocal stage
        stage = name
        begin = time.monotonic()
        try:
            value = action()
            if owner is not None and owner.journal_error is not None:
                raise owner.journal_error
            return value
        finally:
            result['durations'][name] = round(time.monotonic()-begin,6)
    credential = None
    try:
        if getattr(args, 'wifi', None):
            # Read the user's file here, in this process, before any other work: a missing file, a bad mode or a changed
            # fingerprint refuses the run before the device is touched. The result is evidence and carries the fingerprint
            # only (tools/wifi-credential.py fingerprint: a hash of the PMK, not of the name).
            result['wifi'] = {'fingerprint': getattr(args, 'wifi_fingerprint', None)}
            entry = load_wifi(args.wifi, result['wifi']['fingerprint'])
            result['wifi']['fingerprint'] = wifi_module().fingerprint(entry['pmk'])
            credential = bytearray(wifi_module().card_file(entry))
            del entry
        data = args.image.read_bytes()
        result['image_sha256'] = hashlib.sha256(data).hexdigest()
        frozen = evidence/('image.elf' if data[:4] == b'\x7fELF' else 'image.bin')
        if getattr(args, 'image_store', None):
            # A queued run holds the bytes it read as a link to the queue's stored image: no second copy is written.
            image_store.place(frozen, data, args.image_store)
        else:
            frozen.write_bytes(data)
        descriptor_path = args.descriptor or Path(str(args.image)+'.board.json')
        descriptor = json.loads(descriptor_path.read_text()) if descriptor_path.exists() else None
        if descriptor:
            save(evidence/'image.board.json', descriptor)
        args.image = frozen
        helper_only = args.kind == 'rail-helper'
        boot_slot = None
        if helper_only:
            require(result['image_sha256'] == state.RAIL_HELPER_SHA256,
                    'Rail helper binary differs from the pinned one.')
            args.rail_helper = frozen
            info = None
        else:
            info = images.inspect(frozen, args.kind, descriptor,args.host_tree, enters=images.enters_image(args),
                                  pinned=bool(getattr(args, 'session_revision', None)))
            images.policy(info, args)
            if getattr(args, 'boot_once_slot', None):
                boot_slot = images.boot_once_slot(args)
                result['boot_once_slot'] = boot_slot
            if info['generic']:
                require(Path(args.rail_helper).is_file() and images.sha(args.rail_helper) == state.RAIL_HELPER_SHA256,
                        'Approved rail helper is absent or changed; refused before device access.')
            if credential is not None:
                require(info.get('generic') and 'os_wifi_card_load' in images.symbols(frozen),
                        'The image reads no Wi-Fi card file (it does not link os_wifi_card_load); refused before device access.')
            application_inputs(args, info, evidence, getattr(args, 'image_store', None))
            images.load('storage_bounds', ROOT/'tools/storage_bounds.py').verify_delivered(args)
            if info.get('card_fel_recovery'):
                fel = evidence/'sunxi-fel'
                result['recovery_fel'] = images.load('freeze_card_fel_tool', ROOT/'tools/card_recovery.py').freeze_fel(args.fel, fel)
                args.fel = fel
        owner = backend(args, evidence, result)
        if guard is not None and type(owner) is Live:   # the real device layer, not a model of it
            owner.guard = guard
        owner.credential = credential
        # Gates hold their next step while this runner is in its FEL work (gate_slots.BoardFel), which starts once it owns the port:
        # waiting for another run's port lock moves no USB transfer of this runner.
        owner.fel = gate_slots.BoardFel(CACHE)
        with owner.locked():
            owner.fel.acquire()
            try:
                timed('identity', owner.sanity)
                timed('usb-source-off', lambda: owner.usb_source_off('admission'))
                if boot_slot is not None:
                    # The card boots instead of an upload: nothing is launched, no DRAM is brought up, the board is away.
                    result['dram_mode'] = 'sram-only'
                    if getattr(args, 'observe_boot', False):
                        failure = observed_boot_failure(result, boot_slot)
                        if failure:
                            result['first_failure'] = {'site': 'observe-boot', 'detail': failure}
                        if result.get('reclaimed'):
                            result.update(outcome='watchdog-reset', expected_reset=not failure, rom_returned=True, dram_lost=True)
                        else:
                            result['outcome'] = 'refused-before-launch'
                        return finish_result(result, evidence, started, 'observe-boot', owner)
                    # The slot's OS has no run bound of its own: it serves until it stops, and the wait reclaims it at
                    # the runner's limit (boot_once, reclaim_os).
                    timed('boot-once', lambda: churned(owner, 'boot-once', 2, lambda: owner.boot_once(
                        args.run_seconds, getattr(args, 'boot_once_measure', None), getattr(args, 'usb0_run', None) or ())))
                    boot = result['boot_once'] = owner.record['boot_once']
                    console = boot.get('usb0_run', {})
                    if 'failure' in console:
                        result['first_failure'] = {'site': 'usb0-run', 'detail': console['failure']}
                    if console.get('ended') == LEFT_RUNNING:
                        result.update(outcome='left-running', dram_lost=True)
                        return finish_result(result, evidence, started, stage, owner)
                    result.update(outcome='watchdog-reset', dram_lost=True, rom_returned=True, expected_reset=boot['passed'])
                    if not boot['passed'] and not result['first_failure']:
                        result['first_failure'] = {'site': 'boot-once', 'detail': 'The card boot did not end as expected: expected %s, observed %s.' % (
                            {k: '0x%08x' % v for k, v in boot['expected'].items()}, {k: '0x%08x' % v for k, v in boot['observed'].items()})}
                    return finish_result(result, evidence, started, stage, owner)
                if getattr(args, 'rearm_expiry', None) == 'runner':
                    # FEL register writes only: nothing is uploaded or launched.
                    result['dram_mode'] = 'sram-only'
                    outcome = timed('rearm-expiry', lambda: rearm_outcome(owner, churned(owner, 'rearm-expiry', 1, owner.rearm_runner)))
                    return rearm_result(result, owner, outcome, evidence, started, stage)
                if getattr(args, 'rearm_expiry', None) == 'srst':
                    # One FEL register write: nothing is uploaded or launched.
                    result['dram_mode'] = 'sram-only'
                    outcome = timed('rearm-expiry', lambda: srst_outcome(owner, churned(owner, 'srst', 1, owner.srst)))
                    return rearm_result(result, owner, outcome, evidence, started, stage)
                if getattr(args, 'rearm_expiry', None) == 'stage2':
                    # The arming replay runs in the launcher SRAM only: no DRAM, nothing launched.
                    result['dram_mode'] = 'sram-only'
                    outcome = timed('rearm-expiry', lambda: rearm_stage2_outcome(owner, churned(owner, 'rearm-stage2', 1, owner.rearm_stage2)))
                    return rearm_result(result, owner, outcome, evidence, started, stage)
                timed('reset', lambda: churned(owner, 'reset', 1, owner.reset))
                # The rail helper is not inspected (info is None): it needs DRAM like any upload.
                if info and info.get('card_fel_recovery'):
                    result['dram_mode'] = 'sram-only'
                else:
                    timed('dram', owner.dram)
                    timed('credential-residue', lambda: owner.clear_stale_residue(credential is not None))
                if helper_only or info['generic'] or args.kind == 'npu':
                    timed('rails', lambda: rails_step(owner, helper_only))
                if helper_only:
                    result['outcome'] = 'returned'
                    result['return_report'] = result['rails']
                    return finish_result(result, evidence, started, stage, owner)
                owner.stage_transfers(info)
                plan = timed('prepare', lambda: owner.prepare(info))
                outcome = timed('launch', lambda: churned(owner, 'launch', 1, lambda: owner.launch(plan)))
                if getattr(args, 'rearm_expiry', None) == 'gate':
                    return rearm_result(result, owner, outcome, evidence, started, stage)
                result['outcome'] = outcome
                if outcome == 'returned':
                    captured = timed('capture', lambda: owner.capture(plan))
                    payload = captured.pop('payload')
                    (evidence/'output.bin').write_bytes(payload)
                    result['return_report'] = captured['report']
                    result['output_sha256'] = hashlib.sha256(payload).hexdigest()
                    if owner.record.get('failure_return'):
                        # A normal return that carries a failure record is a
                        # failed result. Retirement, DRAM and rails are already
                        # restored, so the port stays usable and unpaused.
                        origin = result['breadcrumbs']['board_failure']
                        result['first_failure'] = dict(origin, native_site=origin['site'],
                            site=f"{origin['group']}:{origin['site']}:{origin['caller']}",
                            detail=result['breadcrumbs'].get('summary', 'Failure return'),
                            record=captured['report'].get('failure'))
                        result['outcome'] = 'failure-return'
                        if owner.journal_error is not None:
                            raise owner.journal_error
                        return finish_result(result, evidence, started, stage, owner)
                    if not captured['valid']:
                        # A valid application payload can accompany a failed capture.
                        # Report the first blocking decoder error. Optional publication
                        # diagnostics do not affect validity, and probes may give only status.
                        detail = next((message for field, message in captured['report'].items()
                                       if field.endswith('_error') and field != 'published_error'
                                       and isinstance(message, str) and message.strip()),
                                      'The returned data failed capture validation.')
                        result['first_failure'] = {'site': 'capture', 'detail': detail}
                        result['outcome'] = 'failure-return'
                        return finish_result(result, evidence, started, stage, owner)
                    if getattr(args, 'decoder', None):
                        decoder = load_decoder(args)
                        try:
                            decoded = decoder.decode(payload)
                        except (ValueError, struct.error) as error:
                            raise ValueError('Invalid decoded result: '+str(error)) from error
                        # The decoded result is the evidence; the reviewer compares it with the hypothesis. An answer
                        # that JSON cannot hold must not cost the run its result.json: record why and keep the rest
                        # (output.bin holds the payload for a later decode).
                        parts = {'decoded': decoded}
                        if hasattr(decoder, 'failures'):
                            parts['decoder_failures'] = decoder.failures(decoded)
                        for name, value in parts.items():
                            try:
                                json.dumps(value, sort_keys=True)
                            except (TypeError, ValueError) as error:
                                result.setdefault('decode_error', {})[name] = '%s: %s' % (type(error).__name__, error)
                            else:
                                result[name] = value
                elif not result.get('expected_reset'):
                    decoded = result.get('breadcrumbs',{})
                    fault = decoded.get('fault',{})
                    last = decoded.get('last',{})
                    origin = decoded.get('board_failure')
                    result['first_failure'] = dict(origin, native_site=origin['site'],
                        site=f"{origin['group']}:{origin['site']}:{origin['caller']}",
                        detail=decoded.get('summary','Watchdog reset')) if origin else {
                            'site': fault.get('elr') or last.get('name','before-entry'),
                            'detail': decoded.get('summary','Watchdog reset')}
                if owner.journal_error is not None:
                    raise owner.journal_error
            except BaseException as error:
                # Wait out any armed helper/image if a host exception interrupted
                # the launch path. Never send another request to a failed instance.
                if owner.armed and not owner.failed and not isinstance(error, NoReturn):
                    try:
                        owner.finish_pending()
                    except usb_power.PowerFault as cleanup_error:
                        result['cleanup_failure'] = str(cleanup_error)
                        owner.journal()
                raise
            finally:
                # Every exit of a run that began a credential upload ends with the region zero and read back as zero,
                # or with the entry recording that the credential may remain (and the marker keeping the port's next
                # credential run from starting).
                owner.finish_credential(result)
    except NoReturn as error:
        result['outcome'] = 'no-return'
        result['first_failure'] = {'site': stage, 'detail': str(error)}
    except usb_power.PowerFault as error:
        result['outcome'] = 'host-error' if result.get('launch_attempted') else 'refused-before-launch'
        result['first_failure'] = result.get('usb_vbus_fault', {'site': stage, 'detail': str(error)})
    except UploadFault as error:
        # Before launch an upload that differs on the board is a transport fault: no image ran, and an unchanged
        # resubmission may pass. After launch (a restoration write) it stays a host error.
        result['outcome'] = 'host-error' if result.get('launch_attempted') else 'upload-fault'
        result['first_failure'] = dict(error.detail, stage=stage, detail=str(error))
    except (ValueError, DramFailure) as error:
        result['outcome'] = 'host-error' if result.get('launch_attempted') else 'refused-before-launch'
        result['first_failure'] = {'site': stage, 'detail': str(error)}
    except BaseException as error:
        result['outcome'] = 'host-error'
        result['first_failure'] = {'site': stage, 'detail': f'{type(error).__name__}: {error}'}
        (evidence/'host-error.txt').write_text(traceback.format_exc())
    finally:
        if credential is not None:
            credential[:] = bytes(len(credential))
    if owner is not None and 'boot_once' in owner.record:
        result.setdefault('boot_once', owner.record['boot_once'])  # the words written and read before a refusal or a no-return
    return finish_result(result, evidence, started, stage, owner)


def rails_step(owner, helper_only):
    """The rails before an OS launch: the read inside the FEL instance (Live.rails_at_target) and, unless it found both
    rails at 800 mV with the CPU domains at their boot words, the pinned helper, whose return re-enumerates the board.
    The rail-helper command always runs the helper."""
    if helper_only or not owner.rails_at_target():
        churned(owner, 'rail helper', 1, owner.rails)


def churned(owner, what, count, action):
    """ACTION as one intended re-enumeration event of COUNT (Live.churn; tools/usb_guard.py). One re-enumeration is one
    disconnect and connect: the reset to FEL, a rail helper's return, an image's return (one more when the image's OS
    enumerates USB0, which the kernel log corrects the count for), a card boot (its OS, then FEL: two). The DRAM helper
    returns within its FEL instance and is no event."""
    if getattr(owner, 'guard', None) is None:     # no USB safety guard: a model of the runner in a check
        return action()
    with owner.churn(what, count):
        return action()


def rearm_result(result, owner, outcome, evidence, started, stage):
    test = result['rearm_expiry'] = owner.record['rearm_expiry']
    result.update(outcome=outcome, rom_returned=True, dram_lost=bool(owner.record.get('dram_lost')),
                  expected_reset=bool(test.get('reset') and test.get('matched')))
    if owner.record.get('rearm_writes'):
        result['rearm_writes'] = owner.record['rearm_writes']
    if owner.record.get('rearm_failure'):
        result['first_failure'] = {'site': 'rearm-expiry', 'detail': owner.record['rearm_failure']}
    return finish_result(result, evidence, started, stage, owner)


def finish_result(result, evidence, started, stage, owner=None):
    if owner is not None:
        owner.finish_credential(result)  # before the summary is saved; a no-op once done or when nothing was uploaded
    result['stage'] = stage
    result['durations']['total'] = round(time.monotonic()-started,6)
    # The kernel's I/O, CPU and memory stall figures at both ends of the run: a slow host stage is then attributed from data
    # (the stall time of the run is the difference of the two totals, in microseconds).
    result.setdefault('host_pressure', {})['end'] = host_priority.pressure()
    # Raw transaction evidence has its own record; result.json stays compact.
    summary = {k:v for k,v in result.items() if k != 'transactions'}
    if owner is not None:
        owner.sync_evidence()     # the journal entries and readback files saved without sync during the run
        if owner.fel:
            owner.fel.release()
        try:
            owner.finish_transfers()
        except OSError as error:
            # Never replace the outcome of the device operation with an archival error.
            summary['transfer_error'] = {'detail': str(error), 'scratch': str(owner.transfer_dir)}
    save(evidence/'result.json', summary)
    print(f"{summary['port']} {summary['kind']} {summary.get('image_sha256','unreadable')[:12]} {summary['outcome']} {evidence/'result.json'}", flush=True)
    return summary


def usb0_failure(run):
    """Keep the first failure even when later commands succeed or the board returns to FEL."""
    for index, step in enumerate(run['steps'], 1):
        if 'error' in step:
            return f'USB0 step {index} failed. See the step error in boot_once.usb0_run.'
        if step['kind'] == 'run' and step['status'] != step['expected_status']:
            return f"USB0 step {index} returned {step['status']}, expected {step['expected_status']}."
    if run['ended'] == 'reboot usb':
        if len(run['steps']) < len(run['commands']):
            return 'The board rebooted to FEL before all requested steps ran.'
    elif run['ended'] not in ('complete', LEFT_RUNNING):
        return run['ended']
    return None


def result_passed(result, decoded=True):
    """A normal return or the exact admitted resident test ending."""
    boot = result.get('boot_once') or {}
    if 'usb0_run' in boot and boot['usb0_run'].get('passed') is not True:
        return False
    if decoded and (result.get('decoder_failures') or result.get('decode_error')):
        return False
    if result.get('outcome') == 'returned':
        return True
    if result.get('first_failure') or result.get('quarantined'):
        return False
    if result.get('outcome') == 'left-running':
        return boot.get('passed') is True and 'usb0_run' in boot
    return (result.get('outcome') == 'watchdog-reset' and result.get('expected_reset') is True and
            result.get('dram_lost') is True and result.get('rom_returned') is True)


def result_summary(result, limit=1500):
    """The lines a waiting `submit --wait` prints: outcome, stage, first failure and the decoded application summary."""
    def short(value):
        text = json.dumps(value, sort_keys=True)
        return text if len(text) <= limit else text[:limit] + f'... ({len(text)} bytes of JSON in the result)'
    lines = [f"outcome: {result.get('outcome')}", f"stage: {result.get('stage')}",
             'first failure: ' + (short(result['first_failure']) if result.get('first_failure') else 'none')]
    if 'boot_once' in result and result.get('expected_reset'):
        lines.append('expected card boot reset')
    elif result.get('expected_reset') and 'rearm_expiry' in result:
        software = result['rearm_expiry']['variant'] == 'srst'
        lines.append('expected software reset' if software else 'expected watchdog expiry')
    elif result.get('expected_reset'):
        value = resident_stop_value(OS_STOP_REBOOT_USB)
        lines.append(f'expected resident stop: RTC EL3_STOP {value:#06x}; DRAM lost')
    if 'decoded' in result:
        decoded = result['decoded']
        if isinstance(decoded, dict) and 'passed' in decoded:
            lines.append(f"passed: {decoded['passed']}")
        lines.append('decoded: ' + short(decoded))
    else:
        lines.append('decoded: none (no decoder, or the image did not return a result)')
    if result.get('decoder_failures'):
        lines.append('decoder failures: ' + short(result['decoder_failures']))
    if result.get('decode_error'):
        lines.append('decode error: ' + short(result['decode_error']))
    return lines


def check_image(args):
    """Apply launch admission and prepare uploads without constructing a USB owner."""
    source_record = {}
    if getattr(args, 'session_revision', None):
        source_record = {'session_revision': args.session_revision, 'policy_revision': revisions.head(ROOT)}
    check_wifi_stage(args)
    wifi = getattr(args, 'wifi', None)
    if wifi:
        load_wifi(wifi)
    if args.kind == 'rail-helper':
        require(images.sha(args.image) == state.RAIL_HELPER_SHA256, 'Rail helper binary differs from the pinned one.')
        report = {**source_record, 'admitted': True, 'physical_access': False, 'image_sha256': images.sha(args.image)}
        save(evidence_directory(args.evidence)/'admission.json', report)
        print(json.dumps(report, indent=2))
        return 0
    descriptor = args.descriptor or Path(str(args.image)+'.board.json')
    info = images.inspect(args.image, args.kind,
                          json.loads(descriptor.read_text()) if descriptor.exists() else None,
                          args.host_tree, enters=images.enters_image(args),
                          pinned=bool(getattr(args, 'session_revision', None)))
    images.policy(info, args)
    evidence = evidence_directory(args.evidence)
    application_inputs(args, info, evidence, getattr(args, 'image_store', None))
    images.load('storage_bounds', ROOT/'tools/storage_bounds.py').verify_delivered(args)
    if not images.enters_image(args):
        # The card's stage 2 stops before the image: no upload and no result to check.
        report = {**source_record, 'admitted': True, 'physical_access': False, 'image_sha256': images.sha(args.image), 'watchdog': info['watchdog'],
                  'uploads': []}
        save(evidence/'admission.json', report)
        print(json.dumps(report, indent=2))
        return 0
    if getattr(args, 'boot_once_slot', None):
        # The card boots the slot's own image: nothing is uploaded.
        report = {**source_record, 'admitted': True, 'physical_access': False, 'image_sha256': images.sha(args.image),
                  'watchdog': info['watchdog'], 'uploads': []}
        save(evidence/'admission.json', report)
        print(json.dumps(report, indent=2))
        return 0
    live = json.loads(args.state.read_text()) if args.state else {}
    require(info.get('native_probe') or info.get('card_fel_recovery') or live.get('words'),
            'Offline application preparation requires --state with captured words.')
    plan = offline_plan(args, info, live, evidence/'bundle')
    report = {**source_record, 'admitted': True, 'physical_access': False, 'image_sha256': images.sha(args.image),
              'watchdog': plan['watchdog'],
              'uploads': [{'address': a, 'file': str(p), 'sha256': images.sha(p)} for a, p in plan['uploads']]}
    verification = images.upload_verification(plan, getattr(args, 'verify', 'readback'))
    report['upload_verify'] = {'mode': verification['mode'], 'reason': verification['reason'],
                               'digest': [hex(a) for a, _ in verification['digest']],
                               'digest_bytes': sum(Path(p).stat().st_size for _, p in verification['digest']),
                               'readback_bytes': sum(Path(p).stat().st_size for _, p in verification['readback'])}
    if verification['mode'] == 'digest':
        report['upload_verify']['helper_sha256'] = images.sha(images.build_upload_digest(evidence/'upload-digest'))
    report.update({k: plan[k] for k in ('epoch', 'generation', 'lease', 'lifetime', 'marker', 'profile', 'volume', 'credential') if k in plan})
    save(evidence/'admission.json', report)
    print(json.dumps(report, indent=2))
    return 0


def offline_plan(args, info, live, out):
    return images.prepare(args, info, live, out)


def application_inputs(args, info, evidence, store):
    """Freeze the run's inputs before device access, each as EVIDENCE/input-I/NAME: NAME is the file's name under /input
    on the bench volume (--input NAME=PATH, else the file's own name; input-I for an input the decoder or the default
    supplies), and the order is the command line's (tools/storage_bounds.py reads the first). With a STORE, the queue's, the
    file is a link to the input stored there (board_image_store.py)."""
    if not info.get('generic'):
        return
    tree = args.host_tree or ROOT
    host = images.load('runner_application_records', tree/'apps/os/host.py')
    application = host.image_info(args.image)['application']
    if getattr(args, 'decode_application', False) and not args.decoder and application:
        candidate = tree/'apps'/application/'host.py'
        if candidate.is_file():
            args.decoder = candidate
    decoder = None
    if args.decoder:
        target = evidence/'decoder.py'
        origin = args.decoder.resolve()
        if getattr(args, 'session_revision', None) and not origin.is_relative_to(args.host_tree):
            origin = target
        args.decoder_origin = getattr(args, 'decoder_origin', None) or origin
        target.write_bytes(args.decoder.read_bytes())
        args.decoder = target
        decoder = load_decoder(args)
        require(callable(getattr(decoder, 'decode', None)), 'Decoder requires decode(payload).')
        if hasattr(decoder, 'BINDING'):
            binding = decoder.BINDING
            require(isinstance(binding, dict) and binding.get('image_sha256') == images.sha(args.image),
                    'Frozen decoder BINDING must name the selected image SHA-256.')
    # Each input's name under /input is the one the image opens: NAME of --input NAME=FILE, or the name the
    # application's host.py declares in inputs() ({name: bytes}). The runner supplies no input of its own.
    named = [(images.input_name(p), p.read_bytes()) for p in args.input]
    if not named and getattr(args, 'decode_application', False) and decoder and hasattr(decoder, 'inputs'):
        declared = decoder.inputs()
        require(isinstance(declared, dict) and all(isinstance(k, str) and isinstance(v, bytes) for k, v in declared.items()),
                'The decoder\'s inputs() must return {name: bytes}, each name the file the image opens under /input.')
        named = list(declared.items())
    fat32 = images.load('runner_fat32', ROOT/'tools/fat32_image.py')
    for name, _ in named:
        fat32.check_name(name)
    require(len({name.casefold() for name, _ in named}) == len(named), 'Two inputs have the same name under /input.')
    frozen = []
    for i, (name, value) in enumerate(named):
        target = evidence/f'input-{i}'/name
        target.parent.mkdir(parents=True, exist_ok=True)
        if store:
            image_store.place(target, value, store)
        else:
            target.write_bytes(value)
        frozen.append(target)
    args.input = frozen


def load_decoder(args):
    """Execute frozen decoder bytes while retaining its source-relative resource paths."""
    origin = getattr(args, 'decoder_origin', None) or args.decoder
    module = types.ModuleType('board_application_decoder')
    module.__file__ = str(origin)
    exec(compile(args.decoder.read_bytes(), str(origin), 'exec'), module.__dict__)
    return module


class Queue:
    """One durable state file and an append-only event ledger under a short lock."""
    def __init__(self, root, guard=None):
        self.root = Path(root).resolve()
        self.root.mkdir(parents=True, exist_ok=True)
        self.serving_revision = None
        # USB safety (tools/usb_guard.py) reads this host's kernel log for the queue that drives this host's boards;
        # another root (a model queue in a check) gets the guard only when one is passed.
        self.guard = guard if guard is not None else (usb_guard if self.root == (CACHE/'board-queue').resolve() else None)

    @contextlib.contextmanager
    def locked(self):
        with (self.root/'queue.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            path = self.root/'state.json'
            text = path.read_text() if path.exists() else None
            state = json.loads(text) if text else {'jobs': [], 'pauses': {}}
            state.setdefault('history', [])
            for job in [j for j in state['jobs'] if j['state']=='done']:
                self.archive(state, job)
            yield state
            # The daemon takes this lock several times a second; rewrite and fsync only on change.
            if text is None or json.dumps(state, indent=2, sort_keys=True)+'\n' != text:
                save(path, state)

    HISTORY = 20  # per port: the status listing and the DRAM and release rules read the most recent runs

    @staticmethod
    def summary(job):
        """The few fields of a finished job that the queue's own rules and the status listing read."""
        result = job['result']
        return {'id': job['id'], 'worker': job['worker'], 'port': job['port'], 'assigned_port': job.get('assigned_port'),
                'kind': job.get('kind'), 'image_sha256': job['image_sha256'],
                'submitted': job['submitted'], 'completed': job.get('completed'), 'directory': job['directory'],
                'result_path': job['result_path'], 'outcome': result.get('outcome'), 'stage': result.get('stage'),
                'site': (result.get('first_failure') or {}).get('site'),
                'instance': (result.get('instances') or [{}])[-1].get('identity')}

    def archive(self, state, job):
        """Move a finished job out of the live state. The full record stays in its entry directory."""
        save(Path(job['directory'])/'entry.json', job)
        state['jobs'].remove(job)
        history = state['history'] + [self.summary(job)]
        port = lambda j: j.get('assigned_port') or j['port']
        state['history'] = [j for i, j in enumerate(history)
                            if sum(port(k)==port(j) for k in history[i+1:]) < self.HISTORY]

    def job(self, identifier):
        """The full record of a live or finished job."""
        with self.locked() as state:
            live = next((dict(j) for j in state['jobs'] if j['id']==identifier), None)
        if live is not None:
            return live
        path = self.root/'entries'/identifier/'entry.json'
        return json.loads(path.read_text()) if path.exists() else None

    def event(self, event, **fields):
        with (self.root/'ledger.jsonl').open('a') as stream:
            stream.write(json.dumps({'event':event, 'time':time.time(), **fields}, sort_keys=True)+'\n')
            stream.flush()
            os.fsync(stream.fileno())

    def pause(self, state, port, reason):
        if port in state['pauses']:
            return
        value = {'port': port, 'reason': reason, 'time': time.time()}
        state['pauses'][port] = value
        save(self.root/f'paused-{port}.json', value)
        self.event('paused', **value)

    def refused(self, state, job, detail):
        result = {'schema': 'sunstone-board-result-v1', 'outcome': 'refused-before-launch',
                  'image_sha256': job['image_sha256'], 'port': job['port'], 'kind': job['kind'],
                  'first_failure': {'site': 'queue', 'detail': detail}, 'quarantined': False,
                  'launch_attempted': False, 'durations': {}, 'evidence_path': job['directory'],
                  'reference': job.get('reference'), 'wifi': job.get('wifi')}
        save(job['result_path'], result)
        job.update(state='done', result=result, completed=time.time())
        self.event('result', job=job['id'], outcome='refused-before-launch', detail=detail)
        self.archive(state, job)

    @property
    def revision_store(self):
        return self.root/'sources'

    def policy_approvals(self):
        """{path: [object ID or "deleted"]} the coordinator reviewed for branch board runs."""
        path = self.root/'policy-approvals.json'
        records = json.loads(path.read_text()) if path.is_file() else []
        approved = {}
        for record in records:
            approved.setdefault(record['path'], set()).add(record['blob'])
        return approved

    def approve_policy(self, revision, reason):
        """Record the content of every policy path at REVISION that differs from the daemon's policy."""
        record = self.root/'daemon.json'
        policy = (revisions.snapshot(self.revision_store, Path(json.loads(record.read_text())['root']),
                                     json.loads(record.read_text())['started_revision'], DAEMON_SOURCE)
                  if record.is_file() else ROOT)
        revision = revisions.head(ROOT, revision)
        # Only files the branch itself changed. A difference inherited from an older main is not a reviewed change;
        # merging main removes it.
        base = revisions.git(ROOT, 'merge-base', revisions.head(policy), revision)
        own = set(revisions.policy_changes(policy, ROOT, revision)) & set(revisions.policy_changes_between(policy, ROOT, base, revision))
        added = [{'path': path, 'blob': revisions.blob(ROOT, path, revision), 'revision': revision,
                  'reason': reason, 'time': time.time()}
                 for path in sorted(own)]
        path = self.root/'policy-approvals.json'
        with (self.root/'policy-approvals.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            records = json.loads(path.read_text()) if path.is_file() else []
            temporary = path.with_suffix('.tmp')
            temporary.write_text(json.dumps(records + added, indent=1) + '\n')
            os.replace(temporary, path)
        self.event('policy-approved', revision=revision, paths=[item['path'] for item in added], reason=reason)
        return added

    @contextlib.contextmanager
    def admission(self, args, argv):
        """Keep policy fixed from selecting the daemon through publication (never through --wait)."""
        lock_path = self.root/'admission.lock'
        inherited = os.environ.pop('SUNSTONE_BOARD_ADMISSION_FD', None)
        with (lock_path.open('a') if inherited is None else os.fdopen(int(inherited), 'a')) as lock:
            require(os.path.samestat(os.fstat(lock.fileno()), lock_path.stat()), 'Incorrect queue admission lock.')
            os.set_inheritable(lock.fileno(), False)
            fcntl.flock(lock, fcntl.LOCK_SH)
            record = self.root/'daemon.json'
            source = (args.host_tree or ROOT).resolve()
            if record.is_file():
                running = json.loads(record.read_text())
                require(running.get('session_protocol') == 1,
                        'The daemon at %s predates frozen branch sessions. The coordinator must install the runner '
                        'and start it once while idle.' % running.get('started_revision', 'unknown'))
                policy = revisions.snapshot(self.revision_store, Path(running['root']), running['started_revision'], DAEMON_SOURCE)
            else:
                # An offline queue has no daemon yet. Its first daemon rechecks the policy at claim.
                ref = 'refs/heads/main' if self.root == CACHE/'board-queue' else 'HEAD'
                policy = revisions.snapshot(self.revision_store, ROOT, revisions.head(ROOT, ref), DAEMON_SOURCE)
            if policy != ROOT:
                if source != ROOT:
                    revisions.require_policy(policy, ROOT, working_files=True)
                command = [sys.executable, '-B', str(policy/'tools/board.py'), *argv, '--host-tree', str(source)]
                require((policy/'tools/board_revisions.py').is_file(), 'The selected policy revision predates branch sessions.')
                os.set_inheritable(lock.fileno(), True)
                os.execve(sys.executable, command, dict(os.environ, SUNSTONE_BOARD_ADMISSION_FD=str(lock.fileno())))
            revisions.require_policy(policy, source, working_files=True, approved=self.policy_approvals())
            revision = revisions.head(source)
            # One submission checkout, held for the whole admission: submissions take their turn on it. The entry's
            # options name it only until the claim moves them to the port's checkout.
            self.revision_store.mkdir(parents=True, exist_ok=True)
            held = (self.revision_store/(SUBMIT_SOURCE+'-use.lock')).open('a')
            fcntl.flock(held, fcntl.LOCK_EX)
            tree = revisions.snapshot(self.revision_store, source, revision, SUBMIT_SOURCE)
            revisions.require_policy(policy, tree, approved=self.policy_approvals())
            if args.decoder:
                path = args.decoder.resolve()
                if path.is_relative_to(source) and (tree/path.relative_to(source)).is_file():
                    args.decoder = tree/path.relative_to(source)
                # A standalone decoder has only its copied bytes. Repository decoders can use
                # source-relative resources from the same detached revision.
                args.decoder_origin = args.decoder if args.decoder.is_relative_to(tree) else None
            if getattr(args, 'reference', None):
                path, mark, anchor = args.reference.partition('#')
                if mark and Path(path).is_absolute() and Path(path).is_relative_to(source):
                    args.reference = str(Path(path).relative_to(source)) + mark + anchor
            args.host_tree = tree
            args.session_revision = revision
            try:
                yield
            finally:
                held.close()

    def submit(self, args):
        require(re.fullmatch(r'[A-Za-z0-9_.-]{1,80}', args.worker), 'Invalid worker name.')
        require(bool(args.hypothesis.strip()), 'A nonempty hypothesis is required.')
        reference = check_reference(args)
        check_wifi_stage(args)
        wifi = None
        if getattr(args, 'wifi', None):
            # The job's record carries the fingerprint only. The name is the runner's input and stays in options['wifi'],
            # the private queue entry and the runner's command line; it never enters the run's evidence. The value stays
            # in the user's config directory.
            wifi = {'fingerprint': wifi_module().fingerprint(load_wifi(args.wifi)['pmk'])}
        identifier = f'{time.time_ns()}-{uuid.uuid4().hex[:8]}'
        directory = self.root/'entries'/identifier
        directory.mkdir(parents=True, exist_ok=False)
        source = args.image.resolve()
        pinned = bool(getattr(args, 'session_revision', None))
        if args.decoder and not args.decoder_origin and not pinned:
            args.decoder_origin = args.decoder.resolve()
        data = source.read_bytes()
        image = directory/('image.elf' if data[:4] == b'\x7fELF' else 'image.bin')
        image_store.place(image, data, self.root/image_store.STORE)       # written once per distinct image (board_image_store.py)
        if pinned:
            args.descriptor = args.descriptor or Path(str(source)+'.board.json')
            args.image = image
        if (args.decode_application or (pinned and args.decoder)) and args.kind != 'rail-helper':
            descriptor = args.descriptor or Path(str(source)+'.board.json')
            info = images.inspect(args.image, args.kind,
                                  json.loads(descriptor.read_text()) if descriptor.exists() else None,
                                  args.host_tree, enters=images.enters_image(args),
                                  pinned=bool(getattr(args, 'session_revision', None)))
            application_inputs(args, info, directory, self.root/image_store.STORE)
        # Freeze all caller-controlled launch inputs before queue visibility.
        options = {'reference': 'none' if reference.get('none') else f"{reference['path']}#{reference['anchor']}"}
        if reference.get('none'):
            options['reference_reason'] = reference['reason']
        for name in FROZEN_OPTIONS:
            value = getattr(args,name)
            options[name] = str(value.resolve()) if isinstance(value,Path) else value
        for name in ('decoder', 'boot_once_slot'):
            path = getattr(args, name, None)
            if path:
                target = directory/(name+path.suffix)
                if path.resolve() != target.resolve():
                    shutil.copy2(path, target)
                options[name] = str(target)
        if getattr(args, 'decoder_origin', None):
            options['decoder_origin'] = str(args.decoder_origin)
        if wifi:
            options['wifi'], options['wifi_fingerprint'] = args.wifi, wifi['fingerprint']
        options['input'] = []
        for i,path in enumerate(args.input):
            # Each input keeps its name under /input on the bench volume (application_inputs).
            target = directory/f'input-{i}'/images.input_name(path)
            if Path(path).resolve() != target.resolve():
                target.parent.mkdir(exist_ok=True)
                image_store.place(target, Path(path).read_bytes(), self.root/image_store.STORE)
            options['input'].append(str(target))
        descriptor = args.descriptor or Path(str(source)+'.board.json')
        if descriptor.exists():
            target = directory/'image.board.json'
            target.write_bytes(descriptor.read_bytes())
            options['descriptor'] = str(target)
        # Capture the complete queued input inventory.
        frozen = {str(p.relative_to(directory)): images.sha(p) for p in directory.rglob('*') if p.is_file()}
        job = {'id': identifier, 'submitted': time.time(), 'image': str(image),
               'image_sha256': hashlib.sha256(data).hexdigest(), 'port': args.port, 'kind': args.kind,
               'worker': args.worker, 'hypothesis': args.hypothesis.strip(), 'state': 'queued', 'reference': reference,
               'directory': str(directory), 'result_path': str(directory/'run/result.json'), 'options': options, 'frozen': frozen}
        if pinned:
            job['session_revision'] = options['session_revision'] = args.session_revision
            job['policy_revision'] = revisions.head(ROOT)
        if wifi:
            job['wifi'] = wifi
        with self.locked() as state:
            state['jobs'].append(job)
            save(directory/'entry.json', job)
            self.event('entry', job=identifier, worker=job['worker'], port=job['port'], kind=job['kind'],
                       image_sha256=job['image_sha256'])
        return job

    def claim(self, port):
        with self.locked() as state:
            if port in state['pauses'] or any(j['state']=='running' and j.get('assigned_port')==port for j in state['jobs']):
                return None
            job = next((j for j in state['jobs'] if j['state']=='queued' and j['port'] in ('any',port)), None)
            if job is None:
                return None
            if not port_idle(port):
                return None
            # USB safety before the board is touched (tools/usb_guard.py): a dead controller or a port whose enumeration
            # failed pauses it; a port that re-enumerated by itself (a reset loop) pauses it.
            reason = self.usb_refusal(port)
            if reason:
                self.pause(state, port, reason)
                return None
            directory = Path(job['directory'])
            if any(not (directory/name).is_file() or images.sha(directory/name) != digest for name,digest in job['frozen'].items()):
                self.refused(state, job, 'Queued input bytes changed; execution refused.')
                return None
            if job.get('session_revision'):
                try:
                    # The port runs nothing now, so its checkout moves to this entry's commit in place.
                    tree = revisions.snapshot(self.revision_store, ROOT, job['session_revision'], 'run-'+port)
                    revisions.require_policy(ROOT, tree, approved=self.policy_approvals())
                    submitted = job['options'].get('host_tree')
                    origin = job['options'].get('decoder_origin')
                    if submitted and origin and Path(origin).is_relative_to(submitted):
                        job['options']['decoder_origin'] = str(tree/Path(origin).relative_to(submitted))
                    job['options']['host_tree'] = str(tree)
                    job['options']['session_revision'] = job['session_revision']
                except (ValueError, OSError) as error:
                    self.refused(state, job, str(error))
                    return None
            elif self.serving_revision or job['options'].get('host_tree'):
                self.refused(state, job, 'This entry has no frozen session revision. Resubmit with the branch-aware client.')
                return None
            if job.get('wifi'):
                try:
                    load_wifi(job['options']['wifi'], job['wifi']['fingerprint'])
                except ValueError as error:
                    self.refused(state, job, str(error))
                    return None
            job.update(state='running', assigned_port=port, started=time.time())
            self.event('running', job=job['id'], port=port)
            return dict(job)

    def usb_refusal(self, port):
        """Why PORT must be paused before a run, or None. A clean reading is kept for USB_CHECK_S per port, so the daemon
        reads the kernel log at most that often; a refusal is not kept, since the pause it causes stops the checks until
        an operator resumes the port."""
        if self.guard is None:
            return None
        cache = self.__dict__.setdefault('usb_checked', {})
        if time.monotonic() - cache.get(port, -USB_CHECK_S) < USB_CHECK_S:
            return None
        reason = self.guard.port_refusal(port) or self.guard.loop_reason(port)
        if reason is None:
            cache[port] = time.monotonic()
        return reason

    def complete(self, identifier, result):
        with self.locked() as state:
            job = next((j for j in state['jobs'] if j['id']==identifier), None)
            if job is None or job['state']=='done':
                return
            if job.get('stop_requested') and not result.get('host_stop'):
                return  # The coordinator must retire helpers and observe the port lock first.
            save(job['result_path'], result)
            images.record_board_words(result)
            job.update(state='done', result=result, completed=time.time())
            if result.get('credential_may_remain'):
                # The runner could not read the credential region back as zero; the port's next credential run zeroes it first.
                job['credential_may_remain'] = True
                self.event('credential-may-remain', job=job['id'], port=job['assigned_port'])
            self.event('result', job=job['id'], outcome=result['outcome'], stage=result.get('stage'),
                       site=(result.get('first_failure') or {}).get('site'))
            self.archive(state, job)
            port = job['assigned_port']
            if result.get('usb_unresponsive'):
                self.pause(state,port,f"{usb_guard.UNRESPONSIVE}: {result['usb_unresponsive']}")
            elif result.get('usb_health'):
                self.pause(state,port,result['usb_health'])
            elif result['outcome']=='no-return' or result.get('quarantined'):
                self.pause(state,port,'No return within the watchdog recovery window; inspect recovery before resuming.')
            history = [j for j in state['history'] if j.get('assigned_port')==port]
            if len(history)>=2 and all(j['stage']=='dram' and j['outcome']!='returned' for j in history[-2:]):
                self.pause(state,port,'Two consecutive DRAM bring-ups failed.')

    def resume(self, port):
        if self.guard:
            self.guard.acknowledge(port)
        with self.locked() as state:
            state['pauses'].pop(port,None)
            path = self.root/f'paused-{port}.json'
            if path.exists():
                archive = self.root/'resumed'
                archive.mkdir(exist_ok=True)
                path.rename(archive/f'{time.time_ns()}-{port}.json')
            self.event('resumed',port=port)

    @staticmethod
    def refused_before_launch_is_safe(result, access, node):
        """True when a run refused before launch left DRAM ownership with nobody, and the instance is a live FEL one.

        Why the quarantine is safe to clear in this case: no image was launched, so nothing the run promised or the
        image owned lives in DRAM. The only DRAM the run wrote is the rail helper's two runner-owned regions (its load
        region and its 16 KiB result page), with their host-side backups; the helper's writes are residue that the next
        run's DRAM stage overwrites when it initializes DRAM from the training record before any later stage depends on
        it. The watchdog is the one hazard that outlives the run: it must be disarmed on this instance (the helper's
        return record shows the disarm read back clear, and the run then reset to a fresh instance, `fresh_fel`), the
        current instance's ROM descriptor must be the verified A733 service, and no transport or cleanup failure may
        have been recorded. A run that launched an image, or whose disarm or FEL state is unverified, still needs a
        power cycle."""
        if result.get('outcome')!='refused-before-launch' or result.get('launch_attempted') is not False:
            return False
        returned = ((result.get('rail_runs') or {}).get('rails') or {}).get('return') or result.get('rail_return') or {}
        if not (result.get('fresh_fel') is True and result.get('setup_watchdog_reset') is True and
                returned.get('mode_before_disarm',0)&0xffff==0xb1 and returned.get('mode_after_disarm',1)&1==0):
            return False
        try:
            return (access.target(node)/'bcdDevice').read_text().strip()=='02b3'
        except (OSError,ValueError):
            return False

    def release(self, port, reason, access=None):
        """Coordinator only: clear the DRAM-ownership quarantine of a fresh instance after a watchdog reset.

        Uses sysfs metadata and the device node's inode identity; the device is never opened."""
        require(port in PORTS,'Invalid port.')
        require(bool(reason.strip()),'A nonempty reason is required.')
        access = access or images.load('board_access', ROOT/'tools/usb-access.py')
        node = access.discover(port)
        observed = access.identity(node)
        require(access.target(node).name==port,'The enumerated instance is not on the requested port.')
        base = access.RECOVERY_REQUIRED
        paths = ([base] if base.exists() else []) + sorted(base.parent.glob(base.stem+'-*.json'))
        found = [(p,json.loads(p.read_text())) for p in paths]
        found = [(p,r) for p,r in found if r['identity']==observed]
        require(found,f'The instance enumerated on {port} has no quarantine record.')
        require(all(r['reason']==DRAM_UNRESOLVED for _,r in found),
                'Only an unresolved-DRAM-ownership quarantine can be released; other reasons need a replug.')
        with self.locked() as state:
            jobs = [j for j in state['history'] if j.get('assigned_port')==port]
        run = next((j for j in reversed(jobs) if j['instance']==observed),None)
        require(run is not None,'No finished run on this port ended on the quarantined instance.')
        result = json.loads(Path(run['result_path']).read_text())
        reset = (result.get('outcome')=='watchdog-reset' and result.get('rom_returned') is True and result.get('dram_lost') is True)
        refused = self.refused_before_launch_is_safe(result, access, node)
        require(reset or refused,
                'The run did not end in a watchdog reset with a verified ROM return, nor was it refused before any launch with '
                'its watchdog disarmed on a verified FEL instance; a replug is required.')
        require(not any(result.get(key) for key in ('cleanup_failure','usb_vbus_cleanup_failure','transport_recovered')),
                'The run recorded a cleanup or transport failure; a replug is required.')
        trash = CACHE/'trash/recovery-required-released'
        trash.mkdir(parents=True,exist_ok=True)
        for path,_ in found:
            shutil.move(str(path),str(trash/f'{time.time_ns()}-{path.name}'))
        self.event('released',port=port,job=run['id'],identity=observed,reason=reason.strip())
        return run['id']

    def withdraw(self, identifier, reason):
        """Refuse one queued entry before launch; running and finished entries are never touched."""
        require(re.fullmatch(r'[0-9]+-[a-f0-9]{8}',identifier),'Invalid entry ID.')
        require(bool(reason.strip()),'A nonempty reason is required.')
        with self.locked() as state:
            job = next((j for j in state['jobs'] if j['id']==identifier),None)
            if job is None and any(j['id']==identifier for j in state['history']):
                job = {'state': 'done'}
            require(job is not None,f'No queue entry {identifier}.')
            require(job['state']=='queued',f"Entry {identifier} is {job['state']}; only a queued entry can be withdrawn.")
            self.refused(state,job,'Withdrawn by the coordinator: '+reason.strip())
            self.event('withdrawn',job=identifier,reason=reason.strip(),port=job['port'])

    def recover(self, exclude=()):
        """The daemon collects stopped orphans; live runners retain their claims."""
        exclude = set(exclude)
        with self.locked() as state:
            interrupted = [dict(j) for j in state['jobs'] if j['state']=='running' and j['id'] not in exclude]
        for job in interrupted:
            if job.get('stop_requested'):
                continue
            port = job['assigned_port']
            path = Path(job['directory'])/'run/result.json'
            lease = Path(job['directory'])/'runner-process.json'
            identity = json.loads(lease.read_text()) if lease.exists() else job.get('process')
            alive = identity is not None and process_alive(identity)
            if alive:
                continue
            if identity and identity.get('session') and session_members(identity['session']):
                with self.locked() as state:
                    self.pause(state,port,'Runner exited with live session helpers; host retirement is unresolved.')
                continue
            if path.exists() and port_idle(port):
                self.complete(job['id'],json.loads(path.read_text()))
            else:
                with self.locked() as state:
                    self.pause(state,port,'Daemon interrupted during a run; inspect the runner and port lock.')
                if port_idle(port) and identity is not None:
                    self.complete(job['id'],{'outcome':'host-error','image_sha256':job['image_sha256'],
                        'port':port,'durations':{},'evidence_path':job['directory'],
                        'first_failure':{'site':'daemon-interrupted','detail':'No child result; image is not replayed.'}})

    def stop_board(self, port, evidence, backend=Live):
        """After the host side is retired, stop the board itself: an OS serving USB0 is sent `reboot usb` and its return
        to FEL awaited (Live.reclaim_os, the runner's own reclaim), so the OS does not serve on until the next run's
        contact. A board already in FEL needs nothing. An OS that does not answer, or does not reach FEL, is recorded and
        the port stays paused, as for a runner whose reclaim failed (Live.quarantine); the lock is released either way."""
        evidence.mkdir(parents=True, exist_ok=True)
        record = {}
        live = backend(argparse.Namespace(port=port), evidence, record, guard=self.guard)
        node = live.os_node()
        if node is None:
            try:
                live.access.discover(port)
                record['board_stop'] = {'state': 'fel'}
            except (OSError, ValueError):
                record['board_stop'] = {'state': 'unreachable', 'detail': 'neither an OS USB0 device nor FEL on the port'}
        else:
            try:
                with live.access.board_lock(node) as node:
                    live.reclaim_os(node, 'host-stop')
                record['board_stop'] = {'state': 'fel', 'reclaimed': record['reclaimed'][-1]}
            except (NoReturn, OSError, ValueError) as error:
                record['board_stop'] = {'state': 'no-return', 'detail': str(error)[:300],
                                        'reclaimed': (record.get('reclaimed') or [None])[-1]}
        live.journal()
        self.event('board-stop', port=port, **record['board_stop'])
        return record['board_stop']

    def stop(self, port, reason, identifier=None):
        """Pause one port, retire its verified host runner, then stop the board (stop_board)."""
        require(port in PORTS,'Invalid port.')
        require(bool(reason.strip()),'A nonempty reason is required.')
        with self.locked() as state:
            job = next((j for j in state['jobs'] if j['state']=='running' and j.get('assigned_port')==port),None)
            if identifier is not None:
                require(job is not None and job['id']==identifier,'The selected entry is not running on this port.')
            self.pause(state,port,'Coordinator stopped host activity: '+reason.strip())
            if job is not None:
                job['stop_requested'] = {'reason':reason.strip(),'time':time.time()}
                job = dict(job)
        if job is None:
            idle = port_idle(port)
            self.event('host-stop',port=port,reason=reason.strip(),retired=idle)
            require(idle,'The host port lock is held without a recorded running entry; host retirement is unresolved.')
            board = self.stop_board(port, self.root/'host-stops'/f'{time.time_ns()}-{port}')
            require(board['state']=='fel', f"The board on port {port} did not stop: {board}")
            return None
        try:
            identity = job.get('process')
            require(identity is not None,'No recorded runner identity; host retirement is unresolved.')
            current = process_identity(identity['pid'])
            # Even a dead recorded PID may have left live helpers. Only a live,
            # verified isolated leader authorizes signalling its process group.
            if current and current['start_ticks']!=identity['start_ticks']:
                raise ValueError('Runner PID was reused; refusing to signal it.')
            if process_alive(identity):
                retire_process_group(identity)
            else:
                require(identity.get('session')==identity['pid']==identity.get('pgrp'),
                        'Stopped legacy runner has no isolated session; host retirement is unresolved.')
                require(not session_members(identity['pid']),
                        'Runner exited with live helpers; host retirement is unresolved.')
            require(port_idle(port),'The host port lock is still held; host retirement is unresolved.')
            path = Path(job['directory'])/'run/result.json'
            result = json.loads(path.read_text()) if path.exists() else {
                'schema':'sunstone-board-result-v1','outcome':'host-error','image_sha256':job['image_sha256'],'port':port,
                'durations':{},'evidence_path':job['directory'], 'quarantined':True,
                'first_failure':{'site':'host-stop','detail':'Host execution cancelled; board retirement is unverified.'}}
            board = self.stop_board(port, Path(job['directory'])/'host-stop')
            result['host_stop'] = {'reason':reason.strip(),'host_retired':True,'device_commands':True,'board':board}
            self.complete(job['id'],result)
            self.event('host-stop',port=port,job=job['id'],reason=reason.strip(),retired=True)
            require(board['state']=='fel', f"The board on port {port} did not stop: {board}")
            return job['id']
        except (ValueError,OSError) as error:
            self.event('host-stop',port=port,job=job['id'],reason=reason.strip(),retired=False,error=str(error))
            raise

    def status(self):
        with self.locked() as state:
            return {'queue':str(self.root), 'boards':{port:{'pause':state['pauses'].get(port),
                'running':[j for j in state['jobs'] if j['state']=='running' and j.get('assigned_port')==port],
                'queued':[j for j in state['jobs'] if j['state']=='queued' and j['port'] in ('any',port)],
                'results':[j for j in state['history'] if (j.get('assigned_port') or j['port'])==port][-20:]}
                for port in PORTS}}

    @staticmethod
    def runner_command(job, port):
        """The runner process for a claimed job. A Wi-Fi credential appears as its name (the input) and fingerprint only."""
        command = [str(PYTHON),'-B',str(ROOT/'tools/board.py'),'run',job['image'],'--port',port,
                   '--evidence',str(Path(job['directory'])/'run'),
                   '--process-record',str(Path(job['directory'])/'runner-process.json'),
                   '--image-store',str(Path(job['directory']).parent.parent/image_store.STORE),
                   # The marker directory belongs to the queue that claimed the job (<queue>/entries/<id>), so a queue under
                   # test, or any other root, never writes into the live queue's directory.
                   '--credential-residue',str(Path(job['directory']).parent.parent/'credential-residue')]
        for name,value in job['options'].items():
            flag = '--'+name.replace('_','-')
            if isinstance(value,bool):
                if value: command.append(flag)
            elif isinstance(value,list):
                for item in value: command += [flag,str(item)]
            elif value is not None:
                command += [flag,str(value)]
        return command

    def exec_revision(self, source, revision, once, daemon_lock, admission_lock, follow_main, previous=None):
        # The daemon is idle and holds the admission lock exclusively here, so nothing runs from its checkout while it moves.
        tree = revisions.snapshot(self.revision_store, source, revision, DAEMON_SOURCE)
        for lock in (daemon_lock, admission_lock):
            os.set_inheritable(lock.fileno(), True)
        env = dict(os.environ, SUNSTONE_BOARD_SERVE=json.dumps({
            'daemon': daemon_lock.fileno(), 'admission': admission_lock.fileno(),
            'source_root': str(source), 'follow_main': follow_main, 'previous_revision': previous}))
        cmd = [sys.executable, '-B', str(tree/'tools/board.py'), '--queue', str(self.root), 'serve']
        os.execve(sys.executable, cmd + (['--once'] if once else []), env)

    def serve_pinned(self, once=False):
        inherited = os.environ.pop('SUNSTONE_BOARD_SERVE', None)
        if inherited is None:
            with (self.root/'daemon.lock').open('a') as daemon:
                fcntl.flock(daemon, fcntl.LOCK_EX | fcntl.LOCK_NB)
                with (self.root/'admission.lock').open('a') as admission:
                    fcntl.flock(admission, fcntl.LOCK_EX)
                    follow = revisions.git(ROOT, 'rev-parse', '--abbrev-ref', 'HEAD') == 'main'
                    revision = revisions.head(ROOT)
                    with self.locked() as state:
                        # Resume the policy that actually served this queue. A submission cannot
                        # nominate the revision of the physical daemon.
                        record = self.root/'daemon.json'
                        if state['jobs'] and record.is_file():
                            previous = json.loads(record.read_text())
                            if previous.get('session_protocol') == 1 and previous['source_root'] == str(ROOT):
                                revision = previous['started_revision']
                    self.exec_revision(ROOT, revision, once, daemon, admission, follow)
        locks = json.loads(inherited)
        with os.fdopen(locks['daemon'], 'a') as daemon:
            os.set_inheritable(daemon.fileno(), False)
            source = Path(locks['source_root'])
            revision = self.serving_revision = revisions.head(ROOT)
            with os.fdopen(locks['admission'], 'a'):
                save(self.root/'daemon.json', {'root': str(ROOT), 'source_root': str(source), 'pid': os.getpid(),
                                              'session_protocol': 1, 'started_revision': revision,
                                              'previous_revision': locks['previous_revision']})
                print('Serving board queue %s at %s' % (self.root, revision), flush=True)
            self.serve(once, daemon, source if locks['follow_main'] else None, revision)

    def follow_main(self, source, started, once, daemon):
        revision = revisions.head(source, 'refs/heads/main')
        if revision == started:
            return
        with (self.root/'admission.lock').open('a') as admission:
            try:
                fcntl.flock(admission, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                return  # A check or a submission is using this revision.
            with self.locked() as state:
                if state['jobs']:
                    return  # Includes paused queues and live children recovered after a crash.
                revision = revisions.head(source, 'refs/heads/main')
                if revision != started:
                    print('Idle board daemon updating from %s to %s' % (started, revision), flush=True)
                    self.event('daemon-reexec', previous_revision=started, revision=revision)
                    self.exec_revision(source, revision, once, daemon, admission, True, started)

    def serve(self, once=False, daemon=None, source=None, revision=None):
        # Embedded host fixtures can exercise the queue loop with their own child backend.
        with contextlib.ExitStack() as stack:
            if daemon is None:
                daemon = stack.enter_context((self.root/'daemon.lock').open('a'))
                fcntl.flock(daemon, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.recover()
            active = {}
            try:
                while True:
                    self.recover(job['id'] for _,job,_ in active.values())
                    for port in PORTS:
                        if port in active:
                            process, job, log = active[port]
                            if process.poll() is None:
                                continue
                            log.close()
                            if session_members(process.pid) or not port_idle(port):
                                try:self.stop(port,'Runner exited before its host session retired',job['id'])
                                except (ValueError,OSError):pass
                                del active[port]
                                continue
                            path = Path(job['directory'])/'run/result.json'
                            if path.exists():
                                result = json.loads(path.read_text())
                            else:
                                result = {'outcome':'host-error', 'first_failure':{'site':'runner-process','detail':f'exit {process.returncode}'},
                                          'image_sha256':job['image_sha256'], 'port':port, 'durations':{}, 'evidence_path':job['directory']}
                            self.complete(job['id'],result)
                            self.fold_images(job)
                            del active[port]
                        job = self.claim(port)
                        if job is not None:
                            command = self.runner_command(job,port)
                            log = (Path(job['directory'])/'runner.log').open('a')
                            with defer_shutdown():
                                with self.locked() as state:
                                    entry = next(j for j in state['jobs'] if j['id']==job['id'])
                                    if port in state['pauses'] or entry.get('stop_requested'):
                                        log.close()
                                        continue
                                    process = subprocess.Popen(command,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
                                    active[port] = (process,job,log)
                                    entry['process'] = process_identity(process.pid)
                    if source is not None and not active:
                        self.follow_main(source, revision, once, daemon)
                    if once and not active:
                        status = self.status()['boards']
                        if not any(v['queued'] and not v['pause'] and port_idle(p) for p,v in status.items()):
                            return
                    time.sleep(.1 if active else .5)
            finally:
                # A normal shutdown retires the same scoped host sessions as
                # explicit stop. A crash leaves identities for reconciliation.
                for process,job,log in active.values():
                    log.close()
                    try:
                        self.stop(job['assigned_port'],'Daemon shutdown',job['id'])
                        process.wait(timeout=.1)
                    except (ValueError,OSError,subprocess.TimeoutExpired):
                        pass  # stop retained the claim, pause and refusal event.

    def fold_images(self, job):
        """After a run has finished, hold the entry's copies of its image and inputs as hard links to the queue's store
        (tools/board_image_store.py). The bytes at every path stay the same; a failure leaves the copies and is recorded."""
        try:
            folded, freed = image_store.fold_entry(Path(job['directory']), self.root/image_store.STORE)
            self.event('images-folded', job=job['id'], copies=folded, freed_bytes=freed)
        except (OSError, image_store.StoreMismatch) as error:
            self.event('images-fold-failed', job=job['id'], error=str(error))


# The caller-controlled launch options a submission freezes in its queue entry.
FROZEN_OPTIONS = ('kind','lifetime','approved_by','storage_write','host_tree','fel','rail_helper','ddr_build','ddr_restore','training_dir','preserve_dram','preserve_budget_s','decode_application','objcopy','volume_mib','run_seconds','radio_stage_limit','marker_clear_test','verify','boot_once_slot','rearm_expiry','boot_once_measure','observe_boot','usb0_run','keep_transfers')


def run_seconds(text):
    """Argument type of --run-seconds: a positive whole number of seconds."""
    value = int(text, 10)
    if value <= 0:
        raise argparse.ArgumentTypeError('give a positive number of seconds')
    return value


def volume_mib(text):
    """Argument type of --volume-mib: a positive even number of MiB below 4 GiB."""
    value = int(text, 10)
    if not (0 < value < 4096 and value % 2 == 0):
        raise argparse.ArgumentTypeError('give an even number of MiB between 2 and 4094')
    return value


class InputPath(type(Path())):
    """An --input path with the name it has under /input on the bench volume (tools/board_images.py input_name)."""
    volume_name = None


def input_argument(text):
    """Argument type of --input: NAME=PATH, or PATH named by its own file name. Text with '=' that names an existing
    file is that file."""
    name, mark, path = text.partition('=')
    if not mark or Path(text).exists() or not name or '/' in name:
        return InputPath(text)
    value = InputPath(path)
    value.volume_name = name
    return value


def run_limit(plan):
    """How long the runner lets a launched run take before it reclaims or waits out the board: the runner's limit
    (--run-seconds) for an OS image or a native probe, neither of which has a length of its own; a raw probe's or the
    card recovery gate's watchdog marker still names one."""
    return plan['run_seconds'] if 'run_seconds' in plan else plan['watchdog']['seconds']


def radio_stage_limit(text):
    """Argument type of --radio-stage-limit: a stage the radio profile defines (tools/radio_scan_prepare.py)."""
    prepare = images.load('radio_scan_prepare', ROOT/'tools/radio_scan_prepare.py')
    try:
        return prepare.check_stage_limit(int(text, 10))
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error))


def run_options(parser, submit=False):
    parser.add_argument('image', type=Path)
    parser.add_argument('--lifetime', choices=('returning', 'resident'), default='returning',
                        help='Resident expects the OS stop\'s system reset (`reboot usb` at the runner\'s limit) in place of a returned result; requires coordinator approval.')
    parser.add_argument('--run-seconds', type=run_seconds, default=RUN_SECONDS, metavar='N',
                        help='How long an OS run may take from launch (default %d s). When it passes the runner sends '
                        '`reboot usb`; an OS run has no length of its own. Pass a longer one for a run known to need it, '
                        'such as an interactive login.' % RUN_SECONDS)
    parser.add_argument('--port', choices=('any',*PORTS) if submit else PORTS, required=True)
    if not submit:
        parser.add_argument('--credential-residue', type=Path, default=None, help=argparse.SUPPRESS)  # the queue's marker directory
    parser.add_argument('--kind', choices=('cpu-return','gpu-return','npu','probe','usb-class','rail-helper'), default='cpu-return', required=submit)
    parser.add_argument('--objcopy', type=Path, default=Path('/usr/bin/llvm-objcopy-21'))
    parser.add_argument('--volume-mib', type=volume_mib, metavar='MIB',
                        help='Size of the bench volume in MiB, a multiple of 2 (default: the files plus a 32 MiB margin for outputs, '
                        'at least the smallest FAT32 volume; tools/board_images.py VOLUME_MARGIN).')
    parser.add_argument('--radio-stage-limit', type=radio_stage_limit, default=0, metavar='N',
                        help='How far the radio scan image runs: 0 a full run (default), 1 enumeration, 2 plus the chip-ID words, 3 through the firmware upload, 4 the CE entropy stage alone, 5 association with the --wifi network and the four-way handshake (entropy unqualified, bring-up only), 6 association, then DHCP and one DNS lookup, 7 the address stage, then one HTTP GET over TCP to a public host, 8 the address stage, then the network kept up for the sockets of the OS services until the startup deadline (the serve stage). Frozen in the queue entry and written into the prepared radio profile.')
    parser.add_argument('--approved-by', choices=('coordinator',))
    parser.add_argument('--reference', help='PATH#ANCHOR of the tracked docs heading that derives the subsystem vendor sequence and the diff against it; '
                        '"none" needs --approved-by coordinator and --reference-reason.')
    parser.add_argument('--reference-reason', help='Why a coordinator exempts this run from a reference.')
    parser.add_argument('--storage-write', action='store_true')
    parser.add_argument('--marker-clear-test', action='store_true',
                        help='At first contact, write 0x16aa0000 to the cold-boot marker, read it, set it again and record both '
                        'readbacks (docs/designs/card-fel-recovery.md); requires --approved-by coordinator.')
    parser.add_argument('--rearm-expiry', choices=('runner', 'gate', 'stage2', 'srst'),
                        help='Measure whether a WDT0 re-arm with no disarm resets the board (docs/board-runner.md, "WDT0 re-arm expiry test"): '
                             '"runner" arms 0x41, then writes 0xb1 and restarts it over FEL and launches nothing; "gate" runs the '
                             'warm-entry SRAM proof, which re-arms 0xb1 over the runner\'s 0x41, and leaves WDT0 armed; "stage2" resets '
                             'through the card gate, then replays the gate\'s cold-path arming and, 3 s later, stage 2\'s arm(); "srst" writes WDT0\'s '
                             'software reset register from a disarmed WDT0 over FEL and times the reset (A733 manual 8.3.6.3). '
                             'Requires --approved-by coordinator and the warm-entry proof image.')
    parser.add_argument('--boot-once-slot', type=Path, metavar='MANIFEST.json',
                        help='Boot the card once instead of launching over FEL: write the boot-once value to GP2, reset through WDT0 and wait, '
                        'with no FEL session, for the slot image to run and end in its watchdog reset. IMAGE is the slot\'s runtime ELF, '
                        'checked against the slot manifest (the plan of tools/boot-slots.py); requires --lifetime resident and --approved-by '
                        'coordinator (docs/board-runner.md).')
    parser.add_argument('--observe-boot', action='store_true',
                        help='With --boot-once-slot, inspect the OS already running on this port and reclaim it. '
                             'Never start another boot to replace a missing one.')
    parser.add_argument('--boot-once-measure', metavar='STAGE', choices=sorted(BOOT_ONCE_MEASURES),
                        help='With --boot-once-slot, boot a card whose stopping stage 2 ends the boot in STAGE (os: parks after its 0x41 '
                        'arming; stage2: resets the system through WDT_SRST_REG, and the runner starts the epoch the same way). Allowed '
                        'when tools/boot_chain.py measurable() admits STAGE; requires --approved-by coordinator '
                        '(docs/designs/card-boot.md, stage 2).')
    parser.add_argument('--usb0-run', action='append', metavar='COMMAND',
                        help='With --boot-once-slot, run COMMAND (repeatable, default exit 0, or "@expect N COMMAND") over USB0, then a '
                        'request the OS must refuse and the first command again, and record their output (tools/usb0_console.py).')
    parser.add_argument('--descriptor', type=Path, help='Hash-bound image metadata; defaults to IMAGE.board.json.')
    parser.add_argument('--preserve-dram', action='store_true',
                        help='Qualification run: save the image DRAM before launch and restore it after retirement. Development runs skip both.')
    parser.add_argument('--keep-transfers', action='store_true',
                        help='Keep generated upload segments, bench volume and readbacks even after a successful queued run.')
    parser.add_argument('--verify', choices=images.VERIFY_MODES, default='digest',
                        help='How the runner verifies uploads before launch: digest (default) writes each DRAM upload once '
                        'and compares SHA-256 digests the board computes; readback reads every uploaded byte back '
                        '(docs/board-runner.md, "Verify uploads by digest").')
    parser.add_argument('--preserve-budget-s', type=float,
                        help='Longest estimated backup and restore time, in seconds, that a --preserve-dram run accepts; the plan is refused above it.')
    parser.add_argument('--decoder', type=Path, help='Application payload decoder; its decoded result is recorded in the result.')
    parser.add_argument('--decoder-origin', type=Path, help=argparse.SUPPRESS)
    parser.add_argument('--decode-application', action='store_true', help='Use the application decoder and its default inputs when available.')
    parser.add_argument('--host-tree', type=Path, help='Host source tree for image geometry and return validation.')
    parser.add_argument('--input', action='append', type=input_argument, default=[], metavar='[NAME=]PATH',
                        help='A file the application reads as /input/NAME on the bench volume (NAME defaults to the file\'s name). Repeatable.')
    parser.add_argument('--wifi', metavar='NAME', help='Give the run the Wi-Fi network NAME (created by tools/wifi-credential.py) as /sunstone/wifi/network '
                        'on the bench volume (a fixed path: the name never enters the volume). The run records carry the credential fingerprint only; the name stays in the private queue entry, and the daemon reads the file at '
                        'launch and writes it into the volume from memory.')
    parser.add_argument('--wifi-fingerprint', help=argparse.SUPPRESS)
    parser.add_argument('--fel', type=Path, default=state.FEL)
    parser.add_argument('--rail-helper', type=Path, default=state.RAIL_HELPER)
    parser.add_argument('--ddr-build', type=Path, default=CACHE/'build/a733-ddr')
    parser.add_argument('--ddr-restore', type=Path, default=CACHE/'build/a733-ddr-restore')
    parser.add_argument('--training-dir', type=Path, default=CACHE/'ddr-records')
    parser.add_argument('--process-record',type=Path,help=argparse.SUPPRESS)
    parser.add_argument('--image-store',type=Path,help=argparse.SUPPRESS)   # the daemon's queue image store (runner_command)


def main(argv=None):
    host_priority.raise_runner()      # the runner and the daemon keep their I/O ahead of the gate's (tools/host_priority.py)
    host_space.use_disk_tmp(CACHE)    # temporary files on the main disk: /tmp has run out of inodes and of quota (tools/host_space.py)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--queue', type=Path, default=CACHE/'board-queue')
    commands = parser.add_subparsers(dest='command',required=True)
    run = commands.add_parser('run')
    run_options(run)
    run.add_argument('--session-revision', help=argparse.SUPPRESS)
    run.add_argument('--evidence',type=Path)
    check = commands.add_parser('check')
    run_options(check)
    check.set_defaults(kind='probe')
    check._option_string_actions['--port'].required = False
    # Offline checks use captured words only; the port selects metadata, never a device.
    check.add_argument('--state', type=Path)
    check.add_argument('--evidence', type=Path, required=True)
    submit = commands.add_parser('submit')
    run_options(submit,True)
    submit.add_argument('--worker',required=True)
    submit.add_argument('--hypothesis',required=True)
    waiting = submit.add_mutually_exclusive_group()
    waiting.add_argument('--no-wait',action='store_true',help='Print the result path without waiting for the result.')
    waiting.add_argument('--wait',action='store_true',
                         help='Wait for the result, then print its outcome, stage, first failure and decoded summary before the path; '
                              'exit 0 for a returned image or the exact expected resident watchdog reset.')
    commands.add_parser('status')
    watch = commands.add_parser('watch')
    watch.add_argument('entry',nargs='?',help='Entry ID to wait for, or display status on changes.')
    serve = commands.add_parser('serve')
    serve.add_argument('--once',action='store_true',help='Drain currently runnable entries and exit.')
    resume = commands.add_parser('resume')
    resume.add_argument('port',choices=PORTS)
    withdraw = commands.add_parser('withdraw',help='Coordinator only: refuse one queued entry before launch.')
    withdraw.add_argument('entry')
    withdraw.add_argument('--reason',required=True)
    stop = commands.add_parser('stop',help='Coordinator only: pause one port, stop its verified host processes, then send '
                               '`reboot usb` to a serving OS and wait for FEL.')
    stop.add_argument('port',choices=PORTS)
    stop.add_argument('--entry',help='Require this running entry on the selected port.')
    stop.add_argument('--reason',required=True)
    approve = commands.add_parser('approve-policy',help='Coordinator only: after reviewing them, admit the board policy '
                                  'files of REVISION that differ from the daemon, by exact content, for branch runs.')
    approve.add_argument('revision')
    approve.add_argument('--reason',required=True)
    release = commands.add_parser('release',help='Coordinator only: clear the quarantine of a fresh instance after a watchdog reset.')
    release.add_argument('port',choices=PORTS)
    release.add_argument('--reason',required=True)
    args = parser.parse_args(argv)
    if getattr(args, 'observe_boot', False):
        require(args.boot_once_slot and args.kind == 'cpu-return' and args.port in PORTS and
                not (args.usb0_run or args.boot_once_measure or args.wifi or args.input),
                '--observe-boot requires a named port and --boot-once-slot without commands, measurements or inputs.')
    if args.command=='run':
        if args.process_record:
            save(args.process_record,process_identity(os.getpid()))
        live = Path(args.queue).resolve() == (CACHE/'board-queue').resolve()
        result = run_image(args, guard=usb_guard if live else None)
        return 0 if result_passed(result, decoded=False) else 1
    queue = Queue(args.queue)
    if args.command in ('submit', 'check'):
        with queue.admission(args, sys.argv[1:] if argv is None else argv):
            if args.command == 'check':
                return check_image(args)
            job = queue.submit(args)
        path = Path(job['result_path'])
        if not args.no_wait:
            try:
                while not path.exists():
                    time.sleep(.2)
            except KeyboardInterrupt:
                print(f"still queued: {job['id']} (board.py watch {job['id']}); result will be {path}",file=sys.stderr)
                return 130
        if args.wait:
            result = json.loads(path.read_text())
            print('\n'.join(result_summary(result)))
            print(path)
            return 0 if result_passed(result) else 1
        print(path)
    elif args.command=='status':
        print(json.dumps(queue.status(),indent=2))
    elif args.command=='resume':
        queue.resume(args.port)
        print(f'{args.port} resumed')
    elif args.command=='release':
        print(f"{args.port} released (run {queue.release(args.port,args.reason)}); resume the port if it is paused")
    elif args.command=='approve-policy':
        for item in queue.approve_policy(args.revision,args.reason):
            print(item['path'], item['blob'])
    elif args.command=='withdraw':
        queue.withdraw(args.entry,args.reason)
        print(f'{args.entry} withdrawn')
    elif args.command=='stop':
        identifier = queue.stop(args.port,args.reason,args.entry)
        print(f"{args.port} paused; host processes retired; board in FEL"+(f' (run {identifier})' if identifier else ''))
    elif args.command=='serve':
        def terminate(signum, frame):
            raise SystemExit(128+signum)
        previous = signal.signal(signal.SIGTERM,terminate)
        try:queue.serve_pinned(args.once)
        finally:signal.signal(signal.SIGTERM,previous)
    elif args.command=='watch':
        last = None
        while True:
            if args.entry:
                require(re.fullmatch(r'[0-9]+-[a-f0-9]{8}',args.entry),'Invalid entry ID.')
                path = queue.root/'entries'/args.entry/'run/result.json'
                if path.exists():
                    print(path)
                    return 0
            else:
                status = json.dumps(queue.status(),sort_keys=True,indent=2)
                if status!=last:
                    print(status,flush=True)
                    last = status
            time.sleep(.5)
    return 0


if __name__=='__main__':
    try:
        sys.exit(main())
    except (ValueError,OSError) as error:
        print(str(error),file=sys.stderr)
        sys.exit(2)
