# SPDX-License-Identifier: GPL-2.0-only
"""Stretching the kernel's own network timers.

The module scales the waits a process asks for. It has no reach into the
kernel's TCP/IP stack: SYN retransmission and neighbour reachability run on the
real clock whichever cgroup owns the socket. When a packet takes many real
seconds to cross a slow simulated network, those timers give up on connections
that are doing fine in simulated time. This widens them per network namespace.
"""

from __future__ import annotations

from time_dilation.cgroups import run

#: The kernel's default for net.ipv4.neigh.*.base_reachable_time_ms.
NEIGH_REACHABLE_MS = 30_000
#: The kernel's ceiling for one retransmission interval. tcp_rto_max_ms can only
#: be lowered, so the number of retries is what has to grow.
TCP_RTO_MAX_S = 120.0
#: The kernel's ceiling for tcp_syn_retries.
TCP_MAX_RETRIES = 127
#: How long an undilated connection attempt may take, close to the kernel's
#: default of 6 retries.
CONNECT_BUDGET_S = 120.0


def retries_for(budget_s: float) -> int:
    """How many retransmissions, doubling from 1 s and capped at TCP_RTO_MAX_S,
    it takes to keep trying for `budget_s`."""
    total, retries, interval = 0.0, 0, 1.0
    while total < budget_s and retries < TCP_MAX_RETRIES:
        total += min(interval, TCP_RTO_MAX_S)
        interval *= 2
        retries += 1
    return max(retries, 1)


def timeout_settings(factor: float, device: str | None = None) -> dict[str, str]:
    """The sysctls that give a network namespace `factor` times the patience."""
    retries = str(retries_for(CONNECT_BUDGET_S * factor))
    settings = {
        "net.ipv4.tcp_syn_retries": retries,  # connecting
        "net.ipv4.tcp_synack_retries": retries,  # accepting
        "net.ipv4.tcp_retries2": retries,  # established
    }
    if device:
        settings[f"net.ipv4.neigh.{device}.base_reachable_time_ms"] = str(
            round(NEIGH_REACHABLE_MS * factor)
        )
    return settings


def stretch_timeouts(pid: int, factor: float, device: str | None = None) -> None:
    """Applies timeout_settings() to the network namespace of a process."""
    assignments = [f"{k}={v}" for k, v in timeout_settings(factor, device).items()]
    run(["nsenter", f"--net=/proc/{pid}/ns/net", "sysctl", "-q", "-w", *assignments])
