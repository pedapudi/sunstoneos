#!/usr/bin/env python3
"""Exercise the board VM, with host descriptors and the real registry and log readers."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

vm = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as root:
    directory = Path(root)
    (directory / "helper.py").write_text("def value(): return bytes(32)\n")
    source = """import gc, sys, time, helper, sunstone
path, ident = next(sunstone.iter('thermal'))
assert path == 'thermal/test'
assert sunstone.get(path) == sunstone.read(ident) == (10, {'temperature': -3250})
assert sunstone.schema(ident)['temperature']['unit'] == 'mC'
assert next(sunstone.logs())['message'] == b'startup'
for _ in range(5000): assert sunstone.read(ident)[1] == {'temperature': -3250}
for _ in range(300):
    for record in sunstone.logs(): pass
t = time.ticks_ms()
time.sleep_ms(1)
assert time.ticks_diff(time.ticks_ms(), t) >= 1
def roots(n):
    live = [helper.value(), n]
    if n: roots(n - 1)
    else: gc.collect()
    assert live == [bytes(32), n]
roots(12)
with open('../test.bin', 'wb') as f: f.write(b'\\x00xy')
with open('test.bin', 'rb') as f:
    assert f.seek(1) == 1 and f.read() == b'xy'
assert sys.stdin.read() == 'input'
for module in ('machine', 'uctypes', 'ffi', 'array', 'struct'):
    try: __import__(module)
    except ImportError: pass
    else: raise ValueError(module)
print('pass')
"""
    (directory / "test.py").write_text(source)
    r = subprocess.run([vm, "test.py"], cwd=root, input=b"input", stdout=subprocess.PIPE, timeout=10)
    assert (r.returncode, r.stdout.strip()) == (0, b"pass"), (r.returncode, r.stdout)
    raw = b"x=3\x04\x04print('x' in globals())\x04"
    r = subprocess.run([vm], cwd=root, input=raw, stdout=subprocess.PIPE, check=True, timeout=10)
    assert b"MPY: soft reboot\r\nraw REPL;" in r.stdout and b"False" in r.stdout, r.stdout

    # Edit the first character of a wide line using Home and Delete, then run it.
    line = b"Xprint('WIDE',len('" + b"w" * 1536 + b"'))"
    keys = b"\x02" + line + b"\x1b[H\x1b[3~\r\x04"
    r = subprocess.run([vm], cwd=root, input=keys, stdout=subprocess.PIPE, check=True, timeout=10)
    assert b"\x1b[%dD" % len(line) in r.stdout and b"\x1b[K" in r.stdout
    assert b"WIDE 1536" in r.stdout.splitlines()

    (directory / "catch.py").write_text(
        "try:\n print('ready')\n while True: pass\nexcept KeyboardInterrupt:\n print('caught')\nprint('alive')\n")
    with subprocess.Popen([vm, "catch.py"], cwd=root, stdout=subprocess.PIPE) as child:
        assert child.stdout.readline().strip() == b"ready"
        os.kill(child.pid, signal.SIGINT)
        assert child.communicate(timeout=10)[0].split() == [b"caught", b"alive"]
        assert child.returncode == 0

    for sig, script in [(signal.SIGINT, "while True: pass"),
                        (signal.SIGTERM, "while True:\n try:\n  while True: pass\n except: pass")]:
        (directory / "loop.py").write_text("print('ready')\n" + script + "\n")
        with subprocess.Popen([vm, "loop.py"], cwd=root, stdout=subprocess.PIPE) as child:
            assert child.stdout.readline().strip() == b"ready"
            os.kill(child.pid, sig)
            out = child.communicate(timeout=10)[0]
            assert child.returncode == 130, (child.returncode, out)
            if sig == signal.SIGINT:
                assert b"KeyboardInterrupt" in out, out
print("MicroPython host checks passed")
