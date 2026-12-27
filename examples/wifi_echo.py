#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Real programs talking over a simulated Wi-Fi network, in dilated time.

    sudo examples/wifi_echo.py --ns3 <path to the dilated-wifi-taps binary> \\
        --neighbors 12 [--factor 1] [--adapt]

Every simulated station gets a network namespace with a client in it. The client
opens a TCP connection to a server behind the simulated access point once every
0.2 s, sends a line, and gives up after 1 s, all on its own clock. Neighboring
stations keep the channel busy, which makes the simulation slower than real time.

With --factor 1 the clients' timeouts are far too short for a network that slow.
With a sufficient --factor, or with --adapt, which finds one while running, the
clients see the network the simulation describes.

Without the kernel module only --factor 1 works, and nothing is dilated.
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import signal
import socket
import socketserver
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "src"))

from time_dilation import cgroups, network  # noqa: E402
from time_dilation.controller import DilationController, last_record  # noqa: E402

PREFIX = "td"
SERVER = "10.66.0.1"
PORT = 7000


def sh(*cmd: str, check: bool = True) -> None:
    subprocess.run(cmd, check=check, stderr=None if check else subprocess.DEVNULL)


# ---- what runs inside the network, on dilated clocks


class Echo(socketserver.BaseRequestHandler):
    def handle(self) -> None:
        self.request.settimeout(5)
        try:
            self.request.sendall(self.request.recv(100))
        except OSError:
            pass


def serve() -> None:
    # One thread per connection: a client that gave up must not hold up others.
    socketserver.ThreadingTCPServer.request_queue_size = 64
    with socketserver.ThreadingTCPServer((SERVER, PORT), Echo) as server:
        server.serve_forever()


def client(duration: float) -> None:
    replies, failures = [], []
    begin = time.monotonic()
    end = begin + duration
    while time.monotonic() < end:
        start = time.monotonic()
        try:
            with socket.create_connection((SERVER, PORT), timeout=1) as conn:
                conn.sendall(b"hello\n")
                if conn.recv(100) != b"hello\n":
                    raise OSError("short reply")
            replies.append(time.monotonic() - start)
        except OSError:
            failures.append(round(start - begin, 1))
        time.sleep(0.2)
    print(json.dumps({"replies": replies, "failures": failures}))


# ---- the set-up around it


def create_links(stations: int) -> None:
    def quiet(dev: str) -> None:
        # Stray IPv6 traffic would reach the taps before the clients' does.
        Path(f"/proc/sys/net/ipv6/conf/{dev}/disable_ipv6").write_text("1")

    def tap_on_bridge(tap: str, bridge: str) -> None:
        sh("ip", "tuntap", "add", "mode", "tap", tap)
        sh("ip", "link", "add", bridge, "type", "bridge")
        for dev in (tap, bridge):
            quiet(dev)
        sh("ip", "link", "set", tap, "master", bridge, "promisc", "on", "up")
        sh("ip", "link", "set", bridge, "up")

    tap_on_bridge(f"{PREFIX}-ap", f"{PREFIX}-br")
    sh("ip", "addr", "add", f"{SERVER}/24", "dev", f"{PREFIX}-br")
    for i in range(stations):
        ns, inner, outer = f"{PREFIX}-ns{i}", f"{PREFIX}-in{i}", f"{PREFIX}-out{i}"
        tap_on_bridge(f"{PREFIX}-sta{i}", f"{PREFIX}-br{i}")
        sh("ip", "netns", "add", ns)
        sh("ip", "link", "add", outer, "type", "veth", "peer", "name", inner)
        quiet(outer)
        quiet(inner)
        sh("ip", "link", "set", outer, "master", f"{PREFIX}-br{i}", "up")
        sh("ip", "link", "set", inner, "netns", ns)
        in_ns = ("ip", "-n", ns)
        sh(*in_ns, "link", "set", inner, "name", "eth0", "address", f"02:00:00:00:00:{i + 1:02x}")
        sh(*in_ns, "addr", "add", f"10.66.0.{i + 2}/24", "dev", "eth0")
        sh(*in_ns, "link", "set", "eth0", "up")


def delete_links(stations: int) -> None:
    for i in range(stations):
        sh("ip", "netns", "del", f"{PREFIX}-ns{i}", check=False)
        for dev in (f"{PREFIX}-out{i}", f"{PREFIX}-sta{i}", f"{PREFIX}-br{i}"):
            sh("ip", "link", "del", dev, check=False)
    for dev in (f"{PREFIX}-ap", f"{PREFIX}-br"):
        sh("ip", "link", "del", dev, check=False)


def start_in_cgroup(cgroup: Path, *args: str, netns: str | None = None) -> subprocess.Popen:
    """Joins the cgroup first and execs second, so the program starts dilated."""
    enter = ["ip", "netns", "exec", netns] if netns else []
    return subprocess.Popen(
        ["sh", "-c", f'echo $$ > {cgroup}/cgroup.procs; exec "$@"', "sh", *enter,
         "unshare", "--time", "--", sys.executable, __file__, *args],
        stdout=subprocess.PIPE, text=True,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--ns3", type=Path, help="the dilated-wifi-taps binary")
    parser.add_argument("--stations", type=int, default=2)
    parser.add_argument("--neighbors", type=int, default=0)
    parser.add_argument("--duration", type=float, default=15, help="seconds, on the clients' clock")
    parser.add_argument("--factor", type=float, default=1.0)
    parser.add_argument("--adapt", action="store_true", help="raise the factor while running")
    parser.add_argument("--serve", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--client", type=float, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.serve:
        serve()
    if args.client:
        client(args.client)
        return 0
    if not args.ns3:
        parser.error("--ns3 is required")

    logging.basicConfig(level=logging.INFO, format="%(message)s")
    dilated = args.adapt or args.factor != 1
    if dilated:
        cgroups.require_module_loaded()
    cgroup = Path("/sys/fs/cgroup") / f"{PREFIX}-example"
    cgroup.mkdir(exist_ok=True)
    cgroup_id = cgroup.stat().st_ino
    work = Path(tempfile.mkdtemp(prefix="wifi-echo-"))
    processes: list[subprocess.Popen] = []
    controller = None
    try:
        create_links(args.stations)
        if dilated:
            controller = DilationController(
                progress_file=work / "progress.jsonl",
                control_file=work / "factor",
                initial_factor=args.factor,
                cgroup_ids=[cgroup_id],
                on_change=lambda factor: [
                    network.stretch_timeouts(p.pid, factor) for p in processes[1:]
                ],
            )
            controller.start() if args.adapt else cgroups.set_dilation(cgroup_id, args.factor)

        # The simulation has to outlast the clients: it is stopped below.
        processes.append(subprocess.Popen(
            [args.ns3, f"--prefix={PREFIX}", f"--stations={args.stations}",
             f"--neighbors={args.neighbors}", "--duration=100000", f"--factor={args.factor}",
             f"--progress={work}/progress.jsonl", f"--control={work}/factor"]
        ))
        processes.append(start_in_cgroup(cgroup, "--serve"))
        clients = [
            start_in_cgroup(cgroup, f"--client={args.duration}", netns=f"{PREFIX}-ns{i}")
            for i in range(args.stations)
        ]
        processes += clients
        if dilated:
            for p in processes[1:]:
                network.stretch_timeouts(p.pid, args.factor)

        for i, process in enumerate(clients):
            result = json.loads(process.communicate()[0])
            replies = result["replies"]
            median = f"{statistics.median(replies) * 1000:.0f} ms" if replies else "-"
            failures = result["failures"]
            when = f" (last at {failures[-1]:.1f} s)" if failures else ""
            print(f"station {i}: {len(replies)} replies, median {median}, {len(failures)} timeouts{when}")
        last = last_record(work / "progress.jsonl") or {}
        print(
            f"factor {last.get('dilationFactor', 1):.2f}; a simulated second cost "
            f"{last.get('windowLagRatio', 0):.2f} s; {last.get('tSimS', 0):.0f} s simulated in "
            f"{last.get('tRealS', 0):.0f} s"
        )
        return 0
    finally:
        if controller:
            controller.stop()
        for process in processes:
            if process.poll() is None:
                process.send_signal(signal.SIGKILL)
            process.wait()
        if dilated:
            cgroups.clear_dilation(cgroup_id)
        delete_links(args.stations)
        for _ in range(50):
            try:
                cgroup.rmdir()
                break
            except OSError:
                time.sleep(0.1)


if __name__ == "__main__":
    if os.geteuid() != 0 and not {"--serve", "--client"} & set(sys.argv):
        sys.exit("needs root: it creates network devices and cgroups")
    sys.exit(main())
