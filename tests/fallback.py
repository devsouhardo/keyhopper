"""Route failures with real SSH, disposable host keys and private FIFO inputs."""
import json
import os
import select
import shlex
import shutil
import signal
import struct
import subprocess as sp
import time


def ownership(lab):
    cmd = [lab.BUILD/"keyhopper-recv", "test-source", "--handoff"]
    opts = dict(stdin=sp.PIPE, stdout=sp.PIPE, bufsize=0)
    with lab.running(cmd, **opts) as old, lab.running(cmd, **opts) as new:
        for receiver in old, new:
            assert receiver.stdout.readline() == b"KEYHOPPER 4\n"
        desc = dict(name="mock", id=[1, 2, 3, 4], keys=[30], rels=[], abs={}, msc=[], props=[])
        body = json.dumps(desc).encode()
        old.stdin.write(b"LD" + struct.pack("<BH", 0, len(body)) + body + b"RA")
        assert lab.exact(old.stdout.fileno(), 7) == b"READY\nA"
        old.stdin.write(b"E\0" + lab.DOWN[16:24] + b"E\0" + lab.SYN[16:])
        assert lab.exact(lab.OUT, len(lab.DOWN)) == lab.DOWN
        # A late SSH login with no L confirmation must not evict this owner.
        old.stdin.write(b"P")
        assert lab.exact(old.stdout.fileno(), 1) == b"P"
        # The new receiver must get ownership even while old stdin stays open.
        new.stdin.write(b"LRA")
        assert lab.exact(new.stdout.fileno(), 7) == b"READY\nA"
        assert old.wait(timeout=1) == 0
        assert lab.exact(lab.OUT, len(lab.UP)) == lab.UP
        new.stdin.close()
        assert new.wait(timeout=1) == 0


def run(lab):
    ownership(lab)
    d = lab.D
    folder = d/"routing"
    folder.mkdir()
    # Give both names the same pinned host key. Log and selectively stall
    # connections before exec. No test addresses a real network interface.
    cfg = (d/"config").read_text().replace("Host kh-local\n",
        "Host kh-local lan\n    HostKeyAlias kh-local\n")
    (folder/"config").write_text(cfg)
    client = folder/"ssh"
    client.write_text("""#!/bin/bash
host="${@: -2:1}"
echo "$host $$" >> "$KH_LOG"
case "$KH_MODE:$host" in
    unavailable:lan|both:*) exit 255 ;;
    silent:lan|backup-hangs:kh-local) exec sleep 12 ;;
esac
exec """ + shlex.quote(shutil.which("ssh")) + ' "$@"\n')
    client.chmod(0o700)
    log = folder/"attempts"
    env = dict(lab.environment(lab.BUILD), PATH=f"{folder}:{os.environ['PATH']}",
               KH_LOG=str(log), KEYHOPPER_SSH_OPTS=f"-F {folder}/config",
               KEYHOPPER_IDLE_SECONDS="20")
    env["KEYHOPPER_REMOTE"] = env["KEYHOPPER_REMOTE"].replace(
        "env ", f"env XDG_RUNTIME_DIR={d} ", 1)
    sender = lab.BUILD/"keyhopper"
    cmd = [sender, "--persistent", "lan", "--fallback", lab.HOST]
    grabs = d/"grabs"

    def reset(mode):
        grabs.write_text("")
        log.write_text("")
        env["KH_MODE"] = mode

    def attempts():
        return [line.split()[0] for line in log.read_text().splitlines()]

    def wait_for(check):
        limit = time.monotonic() + 5
        while not check():
            assert time.monotonic() < limit, attempts()
            time.sleep(.005)

    def exchange():
        for frame in lab.DOWN, lab.UP:
            os.write(lab.KEYS, frame)
            assert lab.exact(lab.OUT, len(frame)) == frame

    for mode in ("unavailable", "silent", "both", "healthy"):
        reset(mode)
        with lab.running(cmd, env=env) as p:
            if mode == "both":
                assert p.wait(timeout=4) != 0 and not grabs.read_text()
                assert attempts() == ["lan", lab.HOST]
                continue
            lab.wait_grab(p, 1, 2)
            exchange()
            assert attempts() == (["lan"] if mode == "healthy" else ["lan", lab.HOST])
            os.write(lab.KEYS, lab.ESCAPE)
            lab.wait_grab(p, 0, 2)
            # A stale parked primary must switch in the same invocation.
            if mode == "healthy":
                time.sleep(.05)
                os.kill(int(log.read_text().split()[1]), signal.SIGSTOP)
            sp.run(cmd, env=env, check=True)
            lab.wait_grab(p, 1, 4)
            exchange()
            assert attempts() == ["lan", lab.HOST]
            sp.run([sender, "--stop"], env=env, check=True)
            assert p.wait(timeout=4) == 0
    reset("silent")
    with lab.running(cmd, env=env) as p:
        wait_for(lambda: attempts() == ["lan"])
        sp.run([sender, "--stop"], env=env, check=True)
        assert p.wait(timeout=3) == 0 and attempts() == ["lan"] and not grabs.read_text()

    # Simulate losing the active route. The grab is continuous and reports
    # issued during the new SSH login must never get replayed on the desktop.
    for cancel in (False, True):
        reset("healthy")
        with lab.running(cmd, env=env, stderr=sp.PIPE, bufsize=0) as p:
            lab.wait_grab(p, 1, 2)
            exchange()
            os.kill(int(log.read_text().split()[1]), signal.SIGKILL)
            wait_for(lambda: len(attempts()) == 2)
            os.write(lab.KEYS, lab.ESCAPE if cancel else lab.DOWN + lab.UP)
            if not cancel:
                wait_for(lambda: select.select([p.stderr], [], [], 0)[0] and
                         b"now control kh-local" in p.stderr.readline())
                assert not select.select([lab.OUT], [], [], .03)[0]
                assert len(grabs.read_text().splitlines()) == 2
                exchange()
                os.write(lab.KEYS, lab.ESCAPE)
                lab.wait_grab(p, 0, 2)
                sp.run([sender, "--stop"], env=env, check=True)
            assert p.wait(timeout=4) == 0
            lab.wait_grab(p, 0, 2)
            assert attempts() == ["lan", lab.HOST]
            assert not select.select([lab.OUT], [], [], 0)[0]
    # If the primary stops answering heartbeats and the alternate stalls
    # during SSH login, return locally without a late re-grab.
    reset("backup-hangs")
    with lab.running(cmd, env=env) as p:
        lab.wait_grab(p, 1, 2)
        exchange()
        os.kill(int(log.read_text().split()[1]), signal.SIGSTOP)
        assert p.wait(timeout=6) == 1
        lab.wait_grab(p, 0, 2)
        assert attempts() == ["lan", lab.HOST]
    reset("healthy")
    with lab.running(cmd, env=env) as p:
        lab.wait_grab(p, 1, 2)
        os.write(lab.KEYS, lab.native(0, 3, 0) + lab.SYN)
        assert p.wait(timeout=4) == 1 and attempts() == ["lan"]
    print("verified startup, resume, active handoff, cancellation and exclusive cleanup")
