#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Dilates a real Docker container, restarts it and changes its factor.

Needs root, Docker and the module. Meant for the VM, where it starts a Docker
daemon of its own:

    tests/vm/with-host-files.sh <vmlinuz> <headers> <modules root> tests/vm/docker_test.py
"""

from __future__ import annotations

import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "src"))

from time_dilation import cgroups, launch, network  # noqa: E402
from time_dilation.controller import DilationController  # noqa: E402

IMAGE = "time-dilation-test"
NAME = "time-dilation-test"
WORK = Path("/run/docker-test")

# Prints its own uptime and clock forever; "crashes" when told to.
PROGRAM = """
import os, time
start = time.monotonic()
while not os.path.exists("/run/time-dilation/crash"):
    print(f"{time.monotonic() - start:.3f}", flush=True)
    time.sleep(0.05)
os.remove("/run/time-dilation/crash")
raise SystemExit(1)
"""


def docker(*args: str) -> str:
    proc = subprocess.run(["docker", *args], capture_output=True, text=True)
    if proc.returncode:
        raise RuntimeError(f"docker {args[0]}: {proc.stderr}")
    return proc.stdout + (proc.stderr if args[0] == "logs" else "")


def own_clock() -> float:
    lines = docker("logs", "--tail", "1", NAME).split()
    return float(lines[-1]) if lines else -1.0


def rate(seconds: float = 5.0) -> float:
    """How fast the container's clock runs, measured on this process's clock."""
    # The time is taken before each read, so that the time a read takes cancels.
    t0, c0 = time.monotonic(), own_clock()
    time.sleep(seconds)
    t1, c1 = time.monotonic(), own_clock()
    return (c1 - c0) / (t1 - t0)


def check(name: str, got: float, want: float) -> None:
    ok = abs(got - want) < want * 0.12
    print(f"{'ok  ' if ok else 'FAIL'} {name}: rate {got:.3f}, want {want:.3f}", flush=True)
    if not ok:
        raise SystemExit(1)


def main() -> None:
    WORK.mkdir()
    gate = WORK / "gate"
    gate.mkdir()
    (gate / "program.py").write_text(PROGRAM)
    daemon = subprocess.Popen(
        ["dockerd", "--data-root", f"{WORK}/data", "--exec-root", f"{WORK}/exec", "-H",
         "unix:///var/run/docker.sock", "--bridge=none", "--iptables=false", "--ip6tables=false",
         "--storage-driver=vfs"],
        stdout=subprocess.DEVNULL, stderr=(WORK / "dockerd.log").open("w"),
    )
    for _ in range(120):
        if subprocess.run(["docker", "info"], capture_output=True).returncode == 0:
            break
        time.sleep(0.5)
    # An image without a download: empty, with this machine's own /usr mounted.
    subprocess.run(
        f"mkdir {WORK}/root && cd {WORK}/root && mkdir usr tmp run && "
        "ln -s usr/bin bin && ln -s usr/lib lib && ln -s usr/lib64 lib64 && "
        f"tar c . | docker import - {IMAGE}",
        shell=True, check=True, stdout=subprocess.DEVNULL,
    )
    docker(
        "run", "-d", "--name", NAME, "--network", "none", "--restart", "always",
        *(f"--cap-add={c}" for c in launch.CAPABILITIES),
        "-v", "/usr:/usr:ro", "-v", f"{gate}:{launch.GATE_MOUNT}",
        "--entrypoint", "/bin/sh", IMAGE, "-c",
        launch.gated(f"{os.path.realpath(sys.executable)} {launch.GATE_MOUNT}/program.py"),
    )
    controller = DilationController(
        progress_file=WORK / "progress", control_file=WORK / "factor",
        initial_factor=4, containers={NAME: gate},
    )
    try:
        time.sleep(1)
        assert own_clock() < 0, "the program ran before its gate opened"
        controller.start()
        time.sleep(3)
        check("factor 4", rate(), 1 / 4)

        first = cgroups.container_cgroup_id(NAME)
        (gate / "crash").touch()
        time.sleep(12)
        assert cgroups.container_cgroup_id(NAME) != first, "the container did not restart"
        assert list(cgroups.tagged()) == [cgroups.container_cgroup_id(NAME)]
        check("factor 4 after a crash and restart", rate(), 1 / 4)

        for _ in range(3):
            controller._check({"windowLagRatio": 1.0, "injection": {"pending": 100}})
        check("raised to 8 while running", rate(), 1 / 8)

        pid = int(docker("inspect", "--format", "{{.State.Pid}}", NAME))
        network.stretch_timeouts(pid, 8)
        got = subprocess.run(
            ["nsenter", f"--net=/proc/{pid}/ns/net", "sysctl", "-n", "net.ipv4.tcp_syn_retries"],
            capture_output=True, text=True, check=True).stdout.strip()
        assert got == network.timeout_settings(8)["net.ipv4.tcp_syn_retries"], got
        print("ok   network timeouts stretched in the container", flush=True)
        for line in Path("/proc/time_dilation").read_text().splitlines()[2:]:
            print(line)
    except BaseException:
        print(docker("logs", "--tail", "5", NAME), flush=True)
        raise
    finally:
        controller.stop()
        docker("rm", "-f", NAME)
        cgroups.clear_all()
        daemon.terminate()
        daemon.wait()


if __name__ == "__main__":
    main()
