"""Local Keyhopper v2 study at a215330. Run with python3 docs/performance-lab.py.

Requires Linux, Git history, Python 3, OpenSSH client and server. Uses disposable keys and
sshd's stdio mode only. No network listener, physical input or virtual devices.
"""
import contextlib
import json
import os
from pathlib import Path
import platform
import runpy
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
BASE = "a2153300361876cbd3b6a7b348c83ee3c254ed16"
HOST = "kh-local"
CLOCK = time.perf_counter_ns


def baseline(d):
    for name in ("keyhopper", "keyhopper-recv"):
        code = subprocess.check_output(["git", "show", f"{BASE}:bin/{name}"], cwd=ROOT)
        (d / name).write_bytes(code)
        (d / name).chmod(0o700)


def receiver():
    # Run in a separate process. Keep the protocol, parser and startup sleep.
    # Substitute a sink and acknowledge only AFTER the event batch is written.
    module = runpy.run_path(str(RECV))
    namespace = module["main"].__globals__
    with open(os.devnull, "wb") as sink:
        def write(fd, buf):
            size = os.write(fd, buf)
            if buf.endswith(struct.pack("llHHi", 0, 0, 0, 0, 0)):
                module["say"](b"W")
            return size

        namespace["os"] = SimpleNamespace(
            open=lambda *args: os.dup(sink.fileno()), close=os.close,
            O_WRONLY=os.O_WRONLY, read=os.read, write=write)
        namespace["fcntl"] = SimpleNamespace(ioctl=lambda *args: 0)
        namespace["create"] = lambda desc: os.dup(sink.fileno())
        module["main"]()


def summary(label, samples):
    values = sorted(samples)

    def p(q):
        return round(values[min(len(values)-1, int(q * len(values)))] / 1e6, 4)

    print(label, json.dumps(dict(n=len(values), p50_ms=p(.5), p95_ms=p(.95),
                                 p99_ms=p(.99), max_ms=p(1))), flush=True)


def configure(d):
    for name in ("client", "host"):
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f",
                        d / name], check=True)
    (d / "hosts").write_text(HOST + " " + (d / "host.pub").read_text())
    (d / "server").write_text(f"""HostKey "{d}/host"
AuthorizedKeysFile "{d}/client.pub"
PasswordAuthentication no
KbdInteractiveAuthentication no
DisableForwarding yes
PermitTTY no
PermitUserRC no
LogLevel ERROR
""")
    sshd = shutil.which("sshd")
    if not sshd:
        raise RuntimeError("sshd required")
    proxy = shlex.join([sshd, "-i", "-e", "-f", str(d / "server")])
    (d / "config").write_text(f"""Host {HOST}
    ProxyCommand {proxy}
    IdentityFile "{d}/client"
    IdentitiesOnly yes
    IdentityAgent none
    StrictHostKeyChecking yes
    UserKnownHostsFile "{d}/hosts"
    GlobalKnownHostsFile /dev/null
    BatchMode yes
""")


@contextlib.contextmanager
def session(sender, options):
    remote = shlex.join([sys.executable, str(Path(__file__).resolve()), "--sink", str(RECV)])
    with patch.dict(os.environ, KEYHOPPER_REMOTE=remote,
                    KEYHOPPER_SSH_OPTS=shlex.join(options)):
        start = CLOCK()
        proc = sender["start_ssh"](HOST, [{"name": "synthetic"}])
        with proc:
            try:
                yield proc, start
            finally:
                proc.stdin.close()
                if proc.wait(timeout=5):
                    raise RuntimeError("receiver failed")


def key(sender, proc, value):
    proc.stdin.write(b"E" + sender["EVENT"].pack(0, 1, 30, value)
                     + b"E" + sender["EVENT"].pack(0, 0, 0, 0))
    if proc.stdout.read(1) != b"W":
        raise RuntimeError("missing write reply")
    return CLOCK()


def transport(sender, d):
    configure(d)
    fresh = ["-F", str(d / "config")]
    mux = fresh + ["-S", str(d / "master")]
    cold, reused = [], []
    with subprocess.Popen(["ssh", *mux, "-MN", HOST]) as master:
        try:
            for _ in range(500):
                if (d / "master").exists():
                    break
                time.sleep(.01)
            subprocess.run(["ssh", *mux, "-O", "check", HOST], check=True)
            for _ in range(20):
                for samples, opts in [(cold, fresh), (reused, mux)]:
                    with session(sender, opts) as (proc, start):
                        samples.append(key(sender, proc, 1) - start)
                        key(sender, proc, 0)
            summary("Fresh SSH to first write ACK", cold)
            summary("Reused SSH to first write ACK", reused)
        finally:
            master.terminate()
    with session(sender, fresh) as (proc, _):
        ping, replay, total = [], [], []
        for i in range(1010):
            time.sleep(.005)
            start = CLOCK()
            proc.stdin.write(b"P")
            if proc.stdout.read(1) != b"P":
                raise RuntimeError("missing ping reply")
            middle = CLOCK()
            end = key(sender, proc, 1)
            key(sender, proc, 0)
            if i >= 10:
                ping.append(middle - start)
                replay.append(end - middle)
                total.append(end - start)
        summary("Open receiver, ping then first write ACK", total)
        summary("Open channel ping RTT", ping)
        summary("Synthetic key + SYN through sink ACK RTT", replay)


def reordered():
    # In-memory experiment on v2. Move the device cleanup before child shutdown.
    source = SEND.read_text()
    a = source.index("        if p:\n", source.index("    finally:"))
    b = source.index("        for fd, _, _ in devices:", a)
    c = source.index("        try: os.unlink(PIDFILE)", b)
    ns = {"__name__": "ungrab_first"}
    exec(compile(source[:a] + source[b:c] + source[a:b] + source[c:],
                 str(SEND), "exec"), ns)
    return ns


def release(sender, d):
    # Exercise share() with a pipe in place of evdev and an unresponsive child.
    ns = sender["share"].__globals__
    read_fd, write_fd = os.pipe2(os.O_NONBLOCK)
    os.write(write_fd, b"x")
    times = {}

    def ioctl(fd, op, arg):
        if op == sender["EVIOCGKEY"]:
            return bytes(96)
        if op == sender["EVIOCGRAB"] and arg == 0:
            times["ungrab"] = CLOCK()

    # Supply the chord only after the pre-grab queue drain.
    def select_ready(*args):
        os.write(write_fd, b"".join(struct.pack("llHHi", 0, 0, 1, code, 1)
                                   for code in (125, 29, 37)))
        times["hotkey"] = CLOCK()
        return [read_fd], [], []

    with subprocess.Popen([sys.executable, "-c", "import time; time.sleep(10)"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        old = signal.getsignal(signal.SIGTERM)
        try:
            with patch.dict(ns, PIDFILE=str(d / "pid"), notify=lambda *a: None,
                            input_devices=lambda _: [(read_fd, "keyboard", {})],
                            start_ssh=lambda *a: child, fcntl=SimpleNamespace(ioctl=ioctl),
                            select=SimpleNamespace(select=select_ready)):
                sender["share"](HOST)
        finally:
            signal.signal(signal.SIGTERM, old)
            os.close(write_fd)
            child.kill()
    return times["ungrab"] - times["hotkey"]


def parsing():
    # Compare the checked-in E branch to a cursor, isolating contiguous
    # records. Include native packing, held state, grouping and final join.
    import textwrap
    import timeit

    recv = runpy.run_path(str(RECV))
    source = RECV.read_text()
    section = source[source.index("            while buf:"):
                     source.index("                elif tag == b'P':")]
    cursor = (section.replace("while buf:", "for pos in range(0, len(buf), 10):")
              .replace("buf[:1]", "buf[pos:pos+1]")
              .replace("len(buf) <", "len(buf) - pos <")
              .replace("buf, 1); buf = buf[1 + EVENT.size:]", "buf, pos+1)"))
    if "buf = buf[" in cursor:
        raise RuntimeError("unexpected v2 parser")

    def compile_loop(code):
        body = "def parse(buf):\n    writes, devs, held = [], {0}, {0:set()}\n"
        body += textwrap.indent(textwrap.dedent(code), "    ")
        body += "    return b''.join(writes[0][1]), held\n"
        exec(body, recv)
        return recv["parse"]

    loops = [compile_loop(code) for code in (section, cursor)]
    for count in [2, 64, 1024, 6552]:
        data = b"".join(b"E" + recv["EVENT"].pack(0, *event)
                        for i in range(count // 2)
                        for event in [(1, 30, 1 - i % 2), (0, 0, 0)])
        assert loops[0](data) == loops[1](data)
        repeats = 32768 // count

        def measure(loop):
            times = timeit.repeat(lambda: loop(data), number=repeats, repeat=7)
            return round(sorted(times)[3] * 1e6 / repeats, 3)

        print(count, "events, v2/cursor us per chunk", *map(measure, loops), flush=True)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--sink"]:
        RECV = Path(sys.argv[2])
        receiver()
    else:
        import hashlib
        from unittest.mock import patch

        with tempfile.TemporaryDirectory(dir=Path.home()) as tmp:
            baseline(Path(tmp))
            SEND = Path(tmp) / "keyhopper"
            RECV = Path(tmp) / "keyhopper-recv"
            # The source-level experiments depend on this exact release.
            for script, digest in [
                (SEND, "0059882adaf21299b918d5d590c5d15b682fe7e95b017042b54de61fd24198ef"),
                (RECV, "aa253693ac1de7a28998d85ce7eea98c027dc89994251182b48d8bd8ac49bb90"),
            ]:
                if hashlib.sha256(script.read_bytes()).hexdigest() != digest:
                    sys.exit("Use the bin/ scripts from a215330 for this study.")
            print(platform.platform(), sys.version, flush=True)
            subprocess.run(["ssh", "-V"], check=True)
            sender = runpy.run_path(str(SEND))
            parsing()
            for label, code in [("v2", sender), ("ungrab first", reordered())]:
                summary(label + " stalled child, chord to ungrab",
                        [release(code, Path(tmp)) for _ in range(3)])
            transport(sender, Path(tmp))
