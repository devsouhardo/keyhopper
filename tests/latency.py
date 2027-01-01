"""Open-loop input latency in lab.py's disposable network and device namespace."""
from collections import defaultdict, deque
from contextlib import ExitStack
import os
from pathlib import Path
import select
import subprocess as sp
import time

import transports


def stream(lab, stats, hz, count):
    # Each device has a separate FIFO and ordering guarantee. Press and release
    # pairs overlap the movement stream without waiting for the previous write.
    pending = defaultdict(deque)
    period = 1_000_000_000 // hz
    deadline = lab.CLOCK()
    received = sent = 0
    buffer = b""

    def send(fd, label, event):
        frame = event + lab.SYN
        start = lab.CLOCK()
        assert os.write(fd, frame) == len(frame)
        pending[fd].append((label, frame, start))

    while sent < count or received < sent:
        now = lab.CLOCK()
        if sent < count and now >= deadline:
            if hz == 1000 and sent % 5 == 0:
                value = 1 - (sent // 5) % 2
                if sent % 20 < 10:
                    send(lab.KEYS, "key", lab.native(1, 30, value))
                else:
                    send(lab.MOUSE, "click", lab.native(1, 272, value))
            else:
                send(lab.MOUSE, f"motion-{hz}", lab.native(2, sent % 2, sent % 17 - 8 or 1))
            sent += 1
            deadline += period
        wait = max(0, (deadline - lab.CLOCK()) / 1e9) if sent < count else 3
        if not select.select([lab.OUT], [], [], wait)[0]:
            if sent == count:
                raise TimeoutError(f"{received} of {sent} frames received")
            continue
        data = os.read(lab.OUT, 65536)
        end = lab.CLOCK()
        buffer += data
        while len(buffer) >= 48:
            item, buffer = buffer[:48], buffer[48:]
            fd = lab.KEYS if item[16:20] == b"\x01\x00\x1e\x00" else lab.MOUSE
            label, frame, start = pending[fd].popleft()
            assert item == frame, (item, frame)
            stats[label].append(end - start)
            received += 1
    assert not buffer and all(not q for q in pending.values())


def cycle(lab, base, opts, stats):
    cmd = [base/"keyhopper", "--persistent"]
    held, query = lab.D/"held", lab.D/"query"
    env = dict(lab.environment(base), KEYHOPPER_SSH_OPTS=opts, KH_HELD=str(held),
               KH_QUERY=str(query), KEYHOPPER_IDLE_SECONDS="60")
    held.write_bytes(b"")
    (lab.D/"grabs").write_text("")
    with lab.running(cmd, env=env, stderr=sp.PIPE) as owner:
        try:
            lab.wait_grab(owner, 1, 3)
            time.sleep(.01)
            stream(lab, stats, 1000, 3000)
            stream(lab, stats, 8000, 8000)
            for i in range(25):
                os.write(lab.KEYS, lab.ESCAPE)
                lab.wait_grab(owner, 0, (i+1)*3)
                held.write_bytes(b"1")
                sp.run(cmd, env=env, check=True, timeout=3)
                limit = lab.CLOCK() + 3_000_000_000
                while not query.exists():
                    assert lab.CLOCK() < limit
                    time.sleep(.0001)
                time.sleep(.006 + (i*7 % 25) * .0002)
                start = lab.release_shortcut(held)
                grabbed = lab.wait_grab(owner, 1, (i+2)*3)
                stats["release-to-grab"].append(grabbed - start)
                query.unlink()
                # The local shortcut release must never reach the receiver.
                os.write(lab.MOUSE, lab.native(2, 8, -1) + lab.SYN)
                assert lab.exact(lab.OUT, 48) == lab.native(2, 8, -1) + lab.SYN
            sp.run([cmd[0], "--stop"], env=env, check=True, timeout=3)
            assert owner.wait(timeout=4) == 0
            assert not select.select([lab.OUT], [], [], 0)[0]
        except Exception:
            if owner.poll() is None:
                owner.kill()
            print(owner.stderr.read().decode(errors="replace")[-500:])
            raise


def run(lab):
    versions = {"after": lab.BUILD}
    if os.environ.get("KH_COMPARE"):
        versions = {"before": Path(os.environ["KH_COMPARE"]).resolve(), **versions}
    stats = {label: defaultdict(list) for label in versions}
    with ExitStack() as stack:
        opts = transports.endpoints(lab, stack, ssh_only=True)["SSH"]["KEYHOPPER_SSH_OPTS"]
        for i in range(int(os.environ.get("KH_ROUNDS", "4"))):
            for name in (list(versions) if i % 2 == 0 else reversed(versions)):
                cycle(lab, versions[name], opts, stats[name])
    print("version,metric,n,p50_us,p95_us,p99_us,max_us")
    for name, series in stats.items():
        for label, values in series.items():
            values.sort()
            print(name, label, len(values), *(round(values[int((len(values)-1)*p)]/1000, 3)
                  for p in [.50, .95, .99, 1]), sep=",")
