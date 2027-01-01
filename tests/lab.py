"""Exercise real executables with disposable OpenSSH and synthetic devices only."""
import contextlib
import fcntl
import json
import os
from pathlib import Path
import runpy
import select
import shlex
import signal
import struct
import subprocess as sp
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
CLOCK = time.monotonic_ns
HOST = "kh-local"


def sandbox(benchmark):
    with tempfile.TemporaryDirectory(dir=Path.home()) as tmp:
        d = Path(tmp)
        (d / "input").mkdir()
        for name in ("input/event0", "input/event1", "out"):
            os.mkfifo(d / name)
        if "--input" in sys.argv:
            os.mkfifo(d / "input/event2")
        (d / "notify-send").symlink_to("/usr/bin/true")
        sp.run(["cc", "-shared", "-fPIC", "-Wall", "-Werror", ROOT / "tests/devices.c",
                "-o", d / "devices.so"], check=True)
        study = runpy.run_path(str(ROOT / "docs/performance-lab.py"))
        study["baseline"](d)
        study["configure"](d)
        # Set delay only in a fresh loopback-only namespace. Restore the original
        # numeric user and group in a nested user namespace before starting sshd.
        isolate = ["bwrap", "--die-with-parent", "--unshare-net"]
        if "--delay" in sys.argv and ("--transports" in sys.argv or "--input" in sys.argv):
            isolate = ["unshare", "--user", "--map-root-user", "--net", "sh", "-ec",
                       'test "$(ip -o link show | wc -l)" -eq 1; ip link set lo up; '
                       'tc qdisc add dev lo root netem delay 1ms; tc qdisc show dev lo; exec "$@"',
                       "netem", "unshare", f"--map-user={os.getuid()}", f"--map-group={os.getgid()}",
                       "--", "bwrap", "--die-with-parent"]
        sp.run([*isolate, "--ro-bind", "/", "/", "--dev", "/dev",
                "--bind", tmp, tmp, "--bind", d / "input", "/dev/input",
                "--bind", d / "out", "/dev/uinput", "--setenv", "XDG_RUNTIME_DIR", tmp,
                "--setenv", "PATH", f"{tmp}:{os.environ['PATH']}",
                "--setenv", "LD_PRELOAD", d / "devices.so",
                "--setenv", "KH_GRABS", d / "grabs",
                "--", sys.executable, "-u", Path(__file__).resolve(), "--inside", tmp,
                *(["--benchmark"] if benchmark else []),
                *(["--power"] if "--power" in sys.argv else []),
                *(["--input"] if "--input" in sys.argv else []),
                *(["--transports"] if "--transports" in sys.argv else [])], check=True, timeout=180)


def native(typ, code, value):
    return struct.pack("llHHi", 0, 0, typ, code, value)


SYN = native(0, 0, 0)
DOWN = native(1, 30, 1) + SYN
UP = native(1, 30, 0) + SYN
ESCAPE = b"".join(native(1, code, 1) for code in [125, 29, 37]) + SYN


def exact(fd, n):
    data = b""
    while len(data) < n:
        if not select.select([fd], [], [], 3)[0]:
            raise TimeoutError(f"received {len(data)} of {n} bytes")
        chunk = os.read(fd, n-len(data))
        assert chunk
        data += chunk
    return data


def wait_grab(p, on, count=1):
    start = CLOCK()
    while CLOCK() - start < 8_000_000_000:
        lines = [line.split() for line in (D / "grabs").read_text().splitlines()]
        hits = [int(line[2]) for line in lines if len(line) == 3 and line[1] == str(on)]
        if len(hits) >= count:
            return hits[count-1]
        if p.poll() is not None:
            break
        time.sleep(.001)
    raise RuntimeError(f"missing grab transition {on}, status {p.poll()}")


def environment(receiver):
    remote = shlex.join(["env", f"LD_PRELOAD={D}/devices.so", str(receiver / "keyhopper-recv")])
    return dict(os.environ, KEYHOPPER_SSH_OPTS=shlex.join(["-F", str(D/"config")]),
                KEYHOPPER_REMOTE=remote, KEYHOPPER_HOST=HOST)


@contextlib.contextmanager
def running(cmd, **opts):
    with sp.Popen(cmd, **opts) as p:
        try:
            yield p
        finally:
            if p.poll() is None:
                p.kill()
            p.wait()


def session(sender, receiver, rounds=0, toggle=False, stall=False, env=None):
    (D / "grabs").write_text("")
    cmd = [sender / "keyhopper"]
    if rounds:
        cmd.append("--keyboard-only")
    env = env or environment(receiver)
    if stall:
        env["KEYHOPPER_REMOTE"] += " test; sleep 3 #"
    start = CLOCK()
    with running(cmd, env=env, stderr=sp.PIPE) as p:
        try:
            armed = wait_grab(p, 1, 1 if rounds else 2)
            # Notifications run immediately after grabbing. Wait for the sender
            # to enter its event loop before timing a steady stream.
            time.sleep(.01)
            if rounds:
                assert not any(line.startswith("1 1 ") for line in (D/"grabs").read_text().splitlines())
            times = []
            for i in range(rounds or 2):
                frame = DOWN if i % 2 == 0 else UP
                begin = CLOCK()
                os.write(KEYS, frame)
                data = exact(OUT, len(frame))
                times.append(CLOCK() - begin)
                assert frame == data
                if rounds:
                    time.sleep(.001)
            bursts = []
            if rounds and not stall:
                frame = (DOWN + UP) * 16
                for _ in range(10):
                    begin = CLOCK()
                    os.write(KEYS, frame)
                    data = exact(OUT, len(frame))
                    bursts.append(CLOCK() - begin)
                    assert data == frame
                    time.sleep(.001)
            if not rounds:
                frame = native(3, 53, -12) + SYN
                os.write(PAD, frame)
                assert exact(OUT, len(frame)) == frame
                os.write(KEYS, native(1, 30, 2) + SYN)
                assert exact(OUT, len(SYN)) == SYN
            stop = CLOCK()
            if toggle:
                sp.run(cmd, env=env, check=True, timeout=2)
            else:
                os.write(KEYS, ESCAPE)
            assert p.wait(timeout=5) == 0
            release = wait_grab(p, 0)
            assert not select.select([OUT], [], [], 0)[0], "unexpected replay"
            return armed-start, times, bursts, release-stop
        except Exception:
            if p.poll() is None:
                p.kill()
            print(p.stderr.read().decode(errors="replace"), file=sys.stderr)
            raise


def protocol():
    desc = dict(name="mock", id=[1, 2, 3, 4], keys=[30], rels=[], abs={}, msc=[], props=[])
    body = json.dumps(desc).encode()
    msg = b"D" + struct.pack("<BH", 0, len(body)) + body
    with running([BUILD / "keyhopper-recv"], stdin=sp.PIPE, stdout=sp.PIPE, bufsize=0) as p:
        assert p.stdout.readline() == b"KEYHOPPER 2\n"
        for x in [msg[:2], msg[2:5], msg[5:], b"D" + bytes([1]) + msg[2:], b"R"]:
            p.stdin.write(x)
            time.sleep(.005)
        assert p.stdout.readline() == b"READY\n"
        wire = b"E\x00" + DOWN[16:24] + b"E\x00" + SYN[16:]
        p.stdin.write(wire[:5])
        time.sleep(.01)
        p.stdin.write(wire[5:] + b"P")
        assert p.stdout.read(1) == b"P"
        assert exact(OUT, len(DOWN)) == DOWN
        # Cross two scratch-buffer boundaries, then fence the last short write.
        up = b"E\x00" + UP[16:24] + b"E\x00" + SYN[16:]
        p.stdin.write((up + wire)*33 + b"P")
        assert exact(OUT, len(DOWN)*66) == (UP + DOWN)*33
        assert p.stdout.read(1) == b"P"
        # Same-read interleaving matters for Ctrl+click. Verify the order in
        # the shared output FIFO, then leave one held key for EOF cleanup.
        other = native(1, 30, 1)
        records = [(1, other), (0, UP[:24]), (1, UP[:24]), (0, DOWN[:24]), (1, SYN), (0, SYN)]
        p.stdin.write(b"".join(b"E" + bytes([idx]) + event[16:] for idx, event in records))
        assert exact(OUT, len(records)*24) == b"".join(event for _, event in records)
        p.stdin.close()
        assert p.wait(timeout=2) == 0
        assert exact(OUT, len(UP)) == UP
    malformed = sp.run([BUILD / "keyhopper-recv"], input=b"E\x00", capture_output=True)
    assert malformed.returncode != 0 and b"truncated" in malformed.stderr


def failures():
    env = environment(BUILD)
    sender = BUILD / "keyhopper"
    (D / "grabs").write_text("")
    bad = dict(env, KEYHOPPER_REMOTE="printf 'KEYHOPPER 1\\n'; #")
    result = sp.run([sender], env=bad, timeout=5, capture_output=True)
    assert result.returncode and not (D / "grabs").read_text()
    # A synthetic queue overrun has to release both devices, without sending
    # SYN_DROPPED down the wire and replaying a stale key.
    with running([sender], env=env, stderr=sp.PIPE) as p:
        wait_grab(p, 1, 2)
        os.write(KEYS, native(0, 3, 0) + SYN)
        assert p.wait(timeout=5) == 1
        wait_grab(p, 0, 2)
        assert b"overflow" in p.stderr.read()
        assert not select.select([OUT], [], [], 0)[0]



def release_shortcut(held):
    # Do not expose a released key state before the corresponding evdev report.
    frame = native(1, 37, 0) + SYN
    with held.open("r+b") as state:
        fcntl.flock(state, fcntl.LOCK_EX)
        state.truncate(0)
        start = CLOCK()
        os.write(KEYS, frame)
    return start


def held_shortcut():
    held, query = D/"held", D/"query"
    env = dict(environment(BUILD), KH_HELD=str(held), KH_QUERY=str(query))
    for cancel in (False, True):
        held.write_bytes(b"1")
        (D/"grabs").write_text("")
        with running([BUILD/"keyhopper"], env=env) as p:
            limit = CLOCK() + 3_000_000_000
            while not query.exists():
                assert CLOCK() < limit and p.poll() is None
                time.sleep(.001)
            os.write(KEYS, DOWN)
            time.sleep(.01)
            assert not (D/"grabs").read_text()
            if not cancel:
                release_shortcut(held)
                wait_grab(p, 1, 2)
                os.write(KEYS, UP)
                data = exact(OUT, len(UP))
                assert data == UP, data
            p.terminate()
            assert p.wait(timeout=4) == 0
            assert not select.select([OUT], [], [], 0)[0]
            if cancel:
                assert not any(line.split()[1] == "1" for line in (D/"grabs").read_text().splitlines())
            held.unlink()
            query.unlink()


def persistent_tests():
    import power
    cmd = [BUILD / "keyhopper", "--persistent"]
    env = dict(environment(BUILD), KEYHOPPER_IDLE_SECONDS="1")
    (D/"grabs").write_text("")
    with running(cmd, env=env) as p:
        wait_grab(p, 1, 2)
        # An idle pause should not require a standalone 500 ms probe.
        # The first subsequent report carries P in the same SSH write.
        time.sleep(.1)
        writes = power.sample(p.pid)[1]
        time.sleep(.6)
        assert power.sample(p.pid)[1] == writes
        contact = native(3, 47, 2) + native(3, 57, 17) + SYN
        for fd, frame in [(KEYS, DOWN), (PAD, contact)]:
            os.write(fd, frame)
            assert exact(OUT, len(frame)) == frame
        assert power.sample(p.pid)[1] == writes + 2
        os.write(KEYS, ESCAPE)
        wait_grab(p, 0, 2)
        released = UP + native(3, 47, 2) + native(3, 57, -1) + SYN
        assert exact(OUT, len(released)) == released
        assert all("/dev/input/" not in os.readlink(f) for f in Path(f"/proc/{p.pid}/fd").iterdir())
        # Stale FIFO data must be discarded on the next activation.
        os.write(KEYS, DOWN)
        assert not select.select([OUT], [], [], .04)[0]
        wrong = sp.run(cmd + ["other-host"], env=env, capture_output=True)
        assert wrong.returncode != 0
        sp.run(cmd, env=env, check=True)
        wait_grab(p, 1, 4)
        os.write(KEYS, UP)
        assert exact(OUT, len(UP)) == UP
        sp.run(cmd, env=env, check=True)
        wait_grab(p, 0, 4)
        assert p.wait(timeout=4) == 0
    (D/"grabs").write_text("")
    # An old receiver must reject v3 before any grab.
    result = sp.run(cmd, env=environment(D), capture_output=True, timeout=5)
    assert result.returncode and not (D/"grabs").read_text()
    with running([BUILD / "keyhopper-recv", "mock", "--persistent"],
                 stdin=sp.PIPE, stdout=sp.PIPE) as p:
        assert p.stdout.readline() == b"KEYHOPPER 3\n"
        p.stdin.write(b"RASE" + bytes(9))
        p.stdin.flush()
        assert p.stdout.read(8) == b"READY\nAS"
        assert p.wait(timeout=2) != 0
    # Simulate a live SSH connection to a receiver that stops processing data.
    # The heartbeat must release the local grab before the remote process exits.
    (D/"grabs").write_text("")
    dead = dict(env, KEYHOPPER_REMOTE="printf 'KEYHOPPER 3\\nREADY\\nA'; sleep 6 #")
    with running(cmd, env=dead, stderr=sp.PIPE) as p:
        armed = wait_grab(p, 1, 2)
        returned = wait_grab(p, 0, 2)
        assert 2_000_000_000 < returned - armed < 4_000_000_000
        assert p.wait(timeout=4) == 1
        assert b"heartbeat" in p.stderr.read()
    print("persistent resume, cleanup, isolation, expiry, heartbeat and v3 negotiation passed")


def run_tests():
    import fallback
    fallback.run(sys.modules[__name__])
    held_shortcut()
    print("held shortcut release and cancellation passed")
    persistent_tests()
    protocol()
    print("fragmentation, held-key cleanup, malformed EOF passed")
    for a, b in [(BUILD, BUILD), (D, BUILD), (BUILD, D)]:
        session(a, b)
        print("SSH keyboard + touchpad + hotkey passed", a == BUILD, b == BUILD)
    session(BUILD, BUILD, toggle=True)
    result = sp.run([BUILD / "keyhopper", "--bench", HOST], env=environment(BUILD),
                    check=True, capture_output=True, timeout=10)
    assert b"300 pings" in result.stdout
    print("second launch toggle and --bench passed")
    failures()
    print("incompatible greeting and SYN_DROPPED rollback passed")


def benchmark():
    stats = {label: dict(setup=[], active=[], burst=[], release=[]) for label in ["Python", "Blood"]}
    for i in range(20):
        for label in (["Python", "Blood"] if i % 2 == 0 else ["Blood", "Python"]):
            base = BUILD if label == "Blood" else D
            setup, times, bursts, release = session(base, base, rounds=100)
            stats[label]["setup"].append(setup)
            stats[label]["active"].extend(times)
            stats[label]["burst"].extend(bursts)
            stats[label]["release"].append(release)
    for _ in range(3):
        for name, base in [("Python", D), ("Blood", BUILD)]:
            _, _, _, release = session(base, base, rounds=2, stall=True)
            stats[name].setdefault("stalled", []).append(release)
    for name, series in stats.items():
        for metric, values in series.items():
            values.sort()
            print(name, metric, len(values), "p50/p95/p99/max ms",
                  *(round(values[min(len(values)-1, int(len(values)*q))]/1e6, 5)
                    for q in [.5, .95, .99, 1]))


if __name__ == "__main__":
    if "--inside" not in sys.argv:
        sandbox("--benchmark" in sys.argv)
    else:
        D = Path(sys.argv[2])
        for path, other in [("/dev/input", D / "input"), ("/dev/uinput", D / "out")]:
            if not os.path.samefile(path, other):
                sys.exit("test device isolation failed")
        signal.alarm(160)
        KEYS, PAD, OUT = [os.open(path, os.O_RDWR | os.O_NONBLOCK)
                          for path in ("/dev/input/event0", "/dev/input/event1", "/dev/uinput")]
        if "--input" in sys.argv:
            import latency
            MOUSE = os.open("/dev/input/event2", os.O_RDWR | os.O_NONBLOCK)
            latency.run(sys.modules[__name__])
        elif "--power" in sys.argv:
            import power
            power.run(sys.modules[__name__])
        elif "--transports" in sys.argv:
            import transports
            transports.run(sys.modules[__name__])
        elif "--benchmark" in sys.argv:
            benchmark()
        else:
            run_tests()
