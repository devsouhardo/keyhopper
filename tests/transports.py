"""Local transport experiment. Only called from lab.py's isolated network and /dev."""
from contextlib import ExitStack
import os
import select
import shlex
import shutil
import socket
import subprocess as sp
import time


def credentials(d):
    for role in ("server", "client"):
        sp.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                "ec_paramgen_curve:P-256", "-noenc", "-days", "1",
                "-subj", f"/CN={role}", "-addext", f"subjectAltName=DNS:{role}",
                "-keyout", d/f"{role}.key", "-out", d/f"{role}.crt"],
               check=True, stderr=sp.DEVNULL)


def tls(d, role, peer):
    return (f",min-version=TLS1.3,cert={d}/{role}.crt,key={d}/{role}.key,"
            f"verify=1,cafile={d}/{peer}.crt,commonname={peer}")


def endpoints(lab, stack, ssh_only=False):
    d = lab.D
    if socket.if_nameindex() != [(1, "lo")]:
        raise RuntimeError("transport benchmark requires an isolated loopback network")
    if not ssh_only:
        credentials(d)
    envs = {}
    for name, port in [("SSH", 34001), ("mTLS", 34002), ("TCP", 34003)]:
        if ssh_only and name != "SSH":
            continue
        env = lab.environment(lab.BUILD)
        envs[name] = env
        options = f"{port},bind=127.0.0.1,fork,reuseaddr,nodelay"
        if name == "SSH":
            # Give sshd the accepted socket itself, without a forwarding proxy.
            listener = "TCP4-LISTEN:" + options
            backend = f"EXEC:{shutil.which('sshd')} -i -e -f {d}/server,nofork"
            env["KEYHOPPER_SSH_OPTS"] = (
                f"-o ProxyCommand=none -o HostName=127.0.0.1 -o HostKeyAlias=kh-local "
                f"-p {port} " + env["KEYHOPPER_SSH_OPTS"])
        else:
            # Both experimental transports use the same two socat adapters.
            # Only synthetic data crosses these sockets. No app listener ships.
            folder = d/name
            folder.mkdir()
            env["PATH"] = f"{folder}:{env['PATH']}"
            base = f"127.0.0.1:{port},nodelay"
            if name == "TCP":
                listener = "TCP4-LISTEN:" + options
                dest = "TCP4:" + base
            else:
                listener = "OPENSSL-LISTEN:" + options + tls(d, "server", "client")
                dest = "OPENSSL:" + base + tls(d, "client", "server")
            wrapper = folder / "ssh"
            wrapper.write_text("#!/bin/sh\nexec socat STDIO " + shlex.quote(dest) + "\n")
            wrapper.chmod(0o700)
            receiver = folder / "receiver"
            receiver.write_text("#!/bin/sh\nexec " + shlex.join(
                [str(lab.BUILD/"keyhopper-recv"), "mock", "--persistent"]) + "\n")
            receiver.chmod(0o700)
            backend = f"EXEC:{receiver}"
        proc = stack.enter_context(lab.running(["socat", listener, backend]))
        time.sleep(.05)
        assert proc.poll() is None
    return envs


def cycle(lab, env, metrics):
    cmd = [lab.BUILD/"keyhopper", "--keyboard-only", "--persistent"]
    (lab.D/"grabs").write_text("")
    begin = lab.CLOCK()
    with lab.running(cmd, env=env, stderr=sp.PIPE) as owner:
        try:
            for i in range(11):
                if i:
                    begin = lab.CLOCK()
                    sp.run(cmd, env=env, check=True, timeout=3)
                grabbed = lab.wait_grab(owner, 1, i+1)
                metrics["resume" if i else "cold"].append(grabbed-begin)
                time.sleep(.005)
                if i:
                    for frame in [lab.DOWN, lab.UP]*10 + [(lab.DOWN+lab.UP)*16]*2:
                        t = lab.CLOCK()
                        os.write(lab.KEYS, frame)
                        data = lab.exact(lab.OUT, len(frame))
                        elapsed = lab.CLOCK()-t
                        assert data == frame
                        metrics["burst" if len(frame) > 48 else "key"].append(elapsed)
                        time.sleep(.001)
                t = lab.CLOCK()
                os.write(lab.KEYS, lab.ESCAPE)
                metrics["return"].append(lab.wait_grab(owner, 0, i+1)-t)
                time.sleep(.005)
            sp.run([cmd[0], "--stop"], env=env, check=True, timeout=3)
            assert owner.wait(timeout=4) == 0
            assert not select.select([lab.OUT], [], [], 0)[0]
        except Exception:
            if owner.poll() is None:
                owner.kill()
            print(owner.stderr.read().decode(errors="replace"))
            raise


def run(lab):
    with ExitStack() as stack:
        envs = endpoints(lab, stack)
        # Separate startup costs from the benefits of retaining virtual devices.
        opts = shlex.split(envs["SSH"]["KEYHOPPER_SSH_OPTS"])
        control = str(lab.D/"master")
        master = stack.enter_context(lab.running(
            ["ssh", *opts, "-S", control, "-MN", lab.HOST]))
        for _ in range(200):
            if os.path.exists(control):
                break
            time.sleep(.01)
        assert os.path.exists(control) and master.poll() is None
        envs["one-shot"] = envs["SSH"].copy()
        envs["multiplexed"] = dict(envs["SSH"], KEYHOPPER_SSH_OPTS=shlex.join(
            opts + ["-S", control]))
        stats = {n: {k: [] for k in ("cold", "resume", "key", "burst", "return")}
                 for n in envs}
        for i in range(10):
            labels = list(envs)
            for name in labels[i%5:] + labels[:i%5]:
                if name in ("one-shot", "multiplexed"):
                    start, keys, bursts, release = lab.session(
                        lab.BUILD, lab.BUILD, rounds=100, env=envs[name])
                    stats[name]["cold"].append(start)
                    stats[name]["key"].extend(keys)
                    stats[name]["burst"].extend(bursts)
                    stats[name]["return"].append(release)
                    assert master.poll() is None
                else:
                    cycle(lab, envs[name], stats[name])
            print("completed round", i+1, flush=True)
    for name, series in stats.items():
        for metric, values in series.items():
            if not values:
                continue
            values.sort()
            print(name, metric, len(values), "p50/p95/p99/max ms",
                  *(round(values[min(len(values)-1, int(len(values)*q))]/1e6, 6)
                    for q in [.5, .95, .99, 1]))
