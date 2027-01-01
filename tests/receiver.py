"""Exercise the built receiver over pipes on macOS or Windows, without SSH.

It presses and releases F24, which has no effect on a normal desktop.
"""
import json
import struct
import subprocess as sp
import sys
from pathlib import Path

exe = Path(__file__).resolve().parent.parent / "build" / (
    "keyhopper-recv" + (".exe" if sys.platform == "win32" else ""))


def event(kind, code, value):
    return b"E\0" + struct.pack("<HHi", kind, code, value)


device = json.dumps(dict(name="test", id=[3, 1, 1, 1], keys=[16, 30, 44, 57, 194], rels=[],
                         abs={}, msc=[], props=[])).encode()
p = sp.Popen([exe, "'test'", "--persistent"], stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.PIPE)
greeting = p.stdout.readline()
if not greeting:
    message = p.stderr.read().decode()
    if sys.platform == "darwin" and "Accessibility" in message:
        print("SKIPPED: no Accessibility permission here:", message.strip())
        sys.exit(0)
    sys.exit("receiver did not start: " + message)
assert greeting == b"KEYHOPPER 3\n", greeting
p.stdin.write(b"D\0" + struct.pack("<H", len(device)) + device + b"R")
p.stdin.flush()
assert p.stdout.read(6) == b"READY\n"
for _ in range(3):  # activate, type, check the heartbeat and park
    p.stdin.write(b"A" + event(1, 194, 1) + event(0, 0, 0) + event(1, 194, 0) + event(0, 0, 0) + b"PS")
    p.stdin.flush()
    assert p.stdout.read(3) == b"APS"
p.stdin.close()
assert p.wait(timeout=5) == 0
print("receiver protocol ok")
