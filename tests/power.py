"""Idle activity of a persistent sender and its SSH client in lab.py."""
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess as sp
import time

import transports


def sample(pid):
    proc = Path(f"/proc/{pid}")
    status = dict(line.split(":", 1) for line in (proc/"status").read_text().splitlines())
    io = dict(line.split(":", 1) for line in (proc/"io").read_text().splitlines())
    return [int(status["voluntary_ctxt_switches"]), int(io["syscw"]),
            int((proc/"schedstat").read_text().split()[0])]


def measure(lab, base, env, label, seconds=12):
    cmd = [base/"keyhopper", "--persistent"]
    (lab.D/"grabs").write_text("")
    with lab.running(cmd, env=env, stderr=sp.PIPE) as p:
        try:
            lab.wait_grab(p, 1, 2)
            time.sleep(.25)
            children = Path(f"/proc/{p.pid}/task/{p.pid}/children").read_text().split()
            ssh, = [pid for pid in children if Path(f"/proc/{pid}/comm").read_text().strip() == "ssh"]
            for phase in ("quiet", "parked"):
                if phase == "parked":
                    os.write(lab.KEYS, lab.ESCAPE)
                    lab.wait_grab(p, 0, 2)
                    time.sleep(.25)
                start = [sample(pid) for pid in (p.pid, ssh)]
                time.sleep(seconds)
                for task, pid, before in zip(("sender", "ssh"), (p.pid, ssh), start):
                    switches, writes, cpu = [b-a for a, b in zip(before, sample(pid))]
                    print(label, phase, seconds, task, switches, writes, round(cpu/1000), sep=",", flush=True)
            sp.run([cmd[0], "--stop"], env=env, check=True, timeout=3)
            assert p.wait(timeout=4) == 0
        except Exception:
            if p.poll() is None:
                p.kill()
            print(p.stderr.read().decode(errors="replace")[-500:])
            raise


def run(lab):
    versions = {"after": lab.BUILD}
    if os.environ.get("KH_COMPARE"):
        versions = {"before": Path(os.environ["KH_COMPARE"]).resolve(), **versions}
    with ExitStack() as stack:
        opts = transports.endpoints(lab, stack, ssh_only=True)["SSH"]["KEYHOPPER_SSH_OPTS"]
        print("build,phase,seconds,task,voluntary_switches,writes,cpu_us")
        for label, base in versions.items():
            env = dict(lab.environment(base), KEYHOPPER_SSH_OPTS=opts, KEYHOPPER_IDLE_SECONDS="60")
            measure(lab, base, env, label)
