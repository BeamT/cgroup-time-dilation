# SPDX-License-Identifier: GPL-2.0-only
from __future__ import annotations

import subprocess
import time

from time_dilation import launch
from time_dilation.network import TCP_MAX_RETRIES, retries_for, timeout_settings


def test_a_gated_command_waits_and_consumes_the_gate(tmp_path):
    script = launch.gated("/bin/echo started").replace(launch.GATE_MOUNT, str(tmp_path))
    proc = subprocess.Popen(["/bin/sh", "-c", script], stdout=subprocess.PIPE, text=True)
    time.sleep(0.3)
    assert proc.poll() is None, "ran before the gate opened"
    launch.open_gate(tmp_path)
    assert proc.communicate(timeout=5)[0] == "started\n"
    assert not (tmp_path / launch.GATE_FILE).exists()


def test_retries_grow_with_the_budget_up_to_the_kernels_limit():
    assert retries_for(0) == 1
    assert retries_for(120) == 7
    # Once every interval is at its ceiling, each retry buys 120 s.
    assert retries_for(120 * 32) - retries_for(120 * 16) == 16
    assert retries_for(1e9) == TCP_MAX_RETRIES


def test_neighbour_reachability_scales_only_for_a_named_device():
    assert "net.ipv4.neigh.eth0.base_reachable_time_ms" not in timeout_settings(4)
    assert timeout_settings(4, "eth0")["net.ipv4.neigh.eth0.base_reachable_time_ms"] == "120000"
