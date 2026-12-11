"""Host checks for the returning SSH system-information image. The peer records only predicates and counts."""
from contextlib import contextmanager
import hashlib
import os
import ipaddress
import re
import select
import socket
import subprocess
import threading
import time
from mpremote_ssh import serial_bridge

FIXTURE = 'app/ssh-shell/fixture'
AUTHENTICATED = b'authenticated with an ssh-ed25519 key after 0 failures'
BOOT = (b'OS services starting', b'OS services ready')
# The board's measured 5 ms round trip admits many transfers during this collection interval.
GC_MS = 500
SCRIPT = f'''import gc, sys, time, sunstone
path = "{FIXTURE}"
identity = dict(sunstone.iter("app"))[path]
timestamp, fields = sunstone.read(identity)
assert timestamp and fields == sunstone.get(path)[1]
assert fields["payload_bytes"] == 16384 and fields["relay_core"] == 3
assert "payload_bytes" in sunstone.schema(identity)
roots = [bytearray(256) for i in range(64)]
for i in range(len(roots)):
    roots[i][0] = i
print("GC-READY")
command = input()
if command == "allocation":
    print("HEAP-PROBE")
    sys.exit(0)
if command == "interrupt":
    print("COMPUTING")
    try:
        while True:
            pass
    except KeyboardInterrupt:
        print("INTERRUPT-DELIVERED")
        raise
assert command == "go"
def rx_bytes():
    since = time.ticks_ms()
    while True:
        try:
            return sunstone.get("net/wifi0")[1]["received"]
        except OSError as error:
            if error.args[0] != 11 or time.ticks_diff(time.ticks_ms(), since) >= 500:
                raise
            time.sleep_ms(5)
print("GC-START")
rx = rx_bytes()
start = time.ticks_ms()
count = 0
while time.ticks_diff(time.ticks_ms(), start) < {GC_MS}:
    gc.collect()
    count += 1
assert all(roots[i][0] == i for i in range(len(roots)))
print("GC-END", count, rx_bytes() - rx)
'''.encode()


def digest(data):
    return hashlib.sha256(data).hexdigest()


class PeerError(Exception):
    """A failed requirement or transport operation with no private endpoint data."""


def require(ok, message):
    if not ok:
        raise PeerError(message)


@contextmanager
def process(board, *command, terminal=False):
    args = [*board.base[:-1], '-tt' if terminal else '-T', board.base[-1], *command]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          bufsize=0) as proc:
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()


def until(stream, marker, deadline):
    """Read through a marker. Stop at the first stream failure or deadline."""
    data = bytearray()
    while marker not in data:
        wait = deadline - time.monotonic()
        require(wait > 0 and select.select([stream], [], [], wait)[0], 'timed out waiting for command output')
        chunk = os.read(stream.fileno(), 4096)
        require(chunk, 'command ended before expected output')
        data.extend(chunk)
    return bytes(data)


def run(board, command, data=b'', status=0):
    reply, _ = board.run([command], data, timeout=8)
    require(reply.returncode == status, 'command exited %d (expected %d)' % (reply.returncode, status))
    return reply.stdout


def check_logs(board):
    # Run this before the first other login. Consume the follow connection's own authentication,
    # then open a distinct connection and require its new record on the original cursor.
    with process(board, 'log -f -i 0.25', terminal=True) as follow:
        until(follow.stdout, AUTHENTICATED, time.monotonic() + 4)
        boot_log = run(board, 'dmesg')
        require(all(m in boot_log for m in BOOT), 'early boot records absent')
        until(follow.stdout, AUTHENTICATED, time.monotonic() + 3)
        follow.stdin.write(b'\x03')
        require(follow.wait(3) == 130, 'log follow interrupt status')
    return {'boot_records': len(BOOT), 'later_authentications': 1}


def check_inventory(board):
    # Delimit every command in one exec request. Its success marker is conditional on its exit status.
    # Peripheral classes without a connected device or a measurement can be empty.
    commands = {
        'ps': [rb'task/[^\n]*name="relay"'],
        'sensors': [b'thermal/' + name for name in (b'cpub', b'ddr', b'npu', b'cpul', b'gpu')],
        'lsdev': [b'device/'], 'free': [rb'mem/ledger[^\n]*free_bytes=\d+'],
        'lsusb': [], 'irqs': [b'irq/'], 'rt': [], 'accel': [], 'clocks': [b'clock/'],
        'rails': [], 'net': [b'net/wifi0'], 'wifi': [b'net/wifi0'], 'bt': [],
        'info ' + FIXTURE: [FIXTURE.encode(), b'payload_bytes=16384', b'relay_core=3'],
    }
    parts = []
    for i, cmd in enumerate(commands):
        parts.append(f'echo BEGIN{i}; {cmd} && echo END{i}')
    data = run(board, '; '.join(parts))
    counts = {}
    for i, (cmd, patterns) in enumerate(commands.items()):
        match = re.search(rb'^BEGIN%d\n(.*?)^END%d$' % (i, i), data, re.M | re.S)
        require(match and all(re.search(p, match[1]) for p in patterns), 'registry inventory: ' + cmd)
        counts[cmd.split()[0]] = len(match[1].splitlines())
    # top reading a real-time core is a separate latency condition. The scheduler owner runs it.
    return counts


def check_heap_return(board, source):
    # Both samples use the same SSH connection and command list. Run after the GC and raw cases have
    # warmed the C allocator, whose reserved break can remain above its first invocation's value.
    with process(board, f'free mem/ledger && python {source} && free mem/ledger') as cmd:
        head = until(cmd.stdout, b'GC-READY', time.monotonic() + 5)
        tail, _ = cmd.communicate(b'allocation\n', timeout=4)
        require(cmd.returncode == 0 and b'HEAP-PROBE' in tail, 'allocation sample session failed')
        values = re.findall(rb'^mem/ledger[^\n]*? free_bytes=(\d+)', head + tail, re.M)
        require(len(values) == 2, 'allocation sample lost a ledger row')
        before, after = (int(value) for value in values)
        require(after >= before, 'the VM retained an allocation after exit')
        return {'before': before, 'after': after}


def check_network(board):
    # Route lookup selects the local interface used by this SSH connection. Keep identifiers out of evidence.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((board.address, 9))
        peer = route.getsockname()[0]
    echo = run(board, f'ping {peer} 1000')
    timing = re.fullmatch(re.escape(peer.encode()) + rb' (\d+) us\n', echo)
    require(timing, 'the echo reply differs from the fixture peer')
    name = run(board, 'nslookup example.org 2000').strip().decode('ascii', 'replace')
    try:
        parsed = ipaddress.IPv4Address(name)
    except ipaddress.AddressValueError:
        raise PeerError('resolver response is not an IPv4 address') from None
    require(parsed.is_global, 'resolver returned no public IPv4 answer for example.org')
    return int(timing[1])


def check_editor(board):
    # A cooked remote terminal echoes its input. Match the subsequent output on its own line.
    with process(board, terminal=True) as shell:
        shell.stdin.write(b'ec\t EDITOR-RESULT\r')
        until(shell.stdout, b'\r\nEDITOR-RESULT\r\n', time.monotonic() + 4)
        shell.stdin.write(b'\x1b[A\r')
        until(shell.stdout, b'\r\nEDITOR-RESULT\r\n', time.monotonic() + 3)
        shell.stdin.write(b'exit 3\r')
        require(shell.wait(3) == 3, 'editor session exit status')


def collect_during_transfer(board, script):
    """Count fully acknowledged, byte-verified relay round trips between the VM's own GC markers."""
    block = bytes(range(256)) * 64
    ended = threading.Event()
    samples = []
    failures = []
    with process(board, 'relay') as relay, process(board, 'python ' + script) as vm:
        def send():
            try:
                while not ended.is_set():
                    start = time.monotonic_ns()
                    relay.stdin.write(block)
                    data = bytearray()
                    while len(data) < len(block):
                        chunk = relay.stdout.read(len(block) - len(data))
                        require(chunk, 'relay closed before its acknowledgement')
                        data.extend(chunk)
                    require(data == block, 'relay byte mismatch')
                    samples.append((start, time.monotonic_ns()))
            except (OSError, PeerError) as error:
                failures.append(type(error).__name__)
        worker = threading.Thread(target=send)
        worker.start()
        try:
            until(vm.stdout, b'GC-READY', time.monotonic() + 5)
            vm.stdin.write(b'go\n')
            until(vm.stdout, b'GC-START', time.monotonic() + 3)
            before = time.monotonic_ns()
            tail, _ = vm.communicate(timeout=4)
            after = time.monotonic_ns()
            count = re.search(rb'GC-END (\d+) (\d+)', tail)
            require(vm.returncode == 0 and count and int(count[1]) > 0, 'card script or forced collection failed')
        finally:
            ended.set()
            worker.join(2)
            if worker.is_alive():
                relay.kill()
                worker.join()
        require(not failures and not worker.is_alive(), 'concurrent relay stopped')
        relay.stdin.close()
        require(relay.wait(3) == 0, 'concurrent relay exit status')
    echoed = sum(len(block) for start, end in samples if before <= start and end <= after)
    require(echoed >= len(block) and int(count[2]) >= len(block),
            'no complete radio relay round trip in the VM collection window')
    return {'collections': int(count[1]), 'collection_window_ms': GC_MS, 'concurrent_echo_bytes': echoed,
            'network_received_during_gc': int(count[2])}


def interrupt_script(board, source):
    with process(board, 'python ' + source, terminal=True) as vm:
        until(vm.stdout, b'GC-READY', time.monotonic() + 4)
        vm.stdin.write(b'interrupt\n')
        until(vm.stdout, b'COMPUTING', time.monotonic() + 3)
        vm.stdin.write(b'\x03')
        until(vm.stdout, b'INTERRUPT-DELIVERED', time.monotonic() + 3)
        require(vm.wait(3) == 130, 'Python compute loop interrupt status')


def mpremote_exec(board, mpremote):
    """Connect the two ends of a local raw PTY to OpenSSH and the upstream mpremote CLI."""
    with serial_bridge([*board.base[:-1], '-T', board.base[-1], 'python --raw'], stderr=subprocess.DEVNULL) as port:
        code = f'import sunstone; print(sunstone.get("{FIXTURE}")[1]["relay_core"])'
        result = subprocess.run([mpremote, 'connect', port, 'exec', code], capture_output=True, timeout=10)
        require(result.returncode == 0 and result.stdout.strip() == b'3', 'mpremote raw execution failed')


def exercises(board, epoch, mpremote, result, check):
    # Fail fast. No SSH output or command exceptions with endpoint details reach the result.
    try:
        result['log'] = check_logs(board)
        check('boot records and a later login on an independent follow cursor', True)
        result['rows'] = check_inventory(board)
        check('registry commands and the application publication', True)
        result['echo_us'] = check_network(board)
        check('the radio owner resolves a name and receives the fixture host echo reply', True)
        check_editor(board)
        check('tab completes a command and history replays it', True)

        folder = f'/sysinfo-{epoch:016x}'
        source = folder + '/gc.py'
        listing = run(board, 'ls /')
        require(folder[1:].encode().lower() not in listing.lower(), 'run directory already exists')
        # Capture the pre-write directory state without retaining other users' file names.
        result['root_listing_before_sha256'] = digest(listing)
        run(board, 'mkdir ' + folder)
        run(board, 'cat > ' + source, SCRIPT)
        require(run(board, f'cd {folder} && cat < gc.py | cat') == SCRIPT, 'redirected source differs')
        require(run(board, f'cd {folder} && pwd').strip() == folder.encode(), 'wrong shell working directory')
        # Capture the old source before append and compare the entire file afterwards.
        result['script_before_append_sha256'] = digest(SCRIPT)
        run(board, f'cd {folder} && echo "# end" >> gc.py')
        published = SCRIPT + b'# end\n'
        require(run(board, 'cat ' + source) == published, 'append or pipeline changed script bytes')
        result['script_sha256'] = digest(published)
        require(run(board, 'no-such-command && echo skipped; echo continued | relay | cat') == b'continued\n',
                'application pipeline or command short-circuit result')
        check('pipes, redirection, working directory and conditional execution', True)
        result['gc'] = collect_during_transfer(board, source)
        check('card Python script retains roots and concurrent radio relay makes progress', True)
        interrupt_script(board, source)
        check('Ctrl-C ends a Python compute loop', True)
        mpremote_exec(board, mpremote)
        check('mpremote executes over the authenticated raw REPL', True)
        result['vm_free_bytes'] = check_heap_return(board, source)
        check('the ledger regains the VM allocation on the same SSH connection', True)

        require(run(board, 'cat ' + source) == published, 'card source changed during execution')
        require(run(board, f'cd {folder} && rm gc.py && cd / && rmdir {folder}') == b'', 'fixture cleanup output')
        require(folder[1:].encode().lower() not in run(board, 'ls /').lower(), 'run directory remains')
        check('only the run directory and its source were created and removed', True)
    except (OSError, subprocess.TimeoutExpired, PeerError) as error:
        result['error'] = str(error) if isinstance(error, PeerError) else type(error).__name__
