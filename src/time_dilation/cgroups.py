# SPDX-License-Identifier: GPL-2.0-only
"""Tagging cgroups through /proc/time_dilation.

Nothing here loads the module. Changing the running kernel is a decision of its
own, so `insmod` stays an explicit, separate step.

Tagging is by cgroup, not PID: every process a container starts inherits the
dilation through its cgroup. A cgroup's id is the inode number of its cgroupfs
directory, which is the same number the kernel's cgroup_id() returns.
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

PROC_PATH = Path("/proc/time_dilation")
CGROUP_ROOT = Path("/sys/fs/cgroup")


def run(cmd: list[str], *, input_text: str | None = None) -> str:
    """Runs a command as root, through sudo if needed, and returns its output."""
    if os.geteuid() != 0:
        cmd = ["sudo", *cmd]
    proc = subprocess.run(cmd, input=input_text, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)} failed: {proc.stderr.strip()}")
    return proc.stdout


def require_module_loaded() -> None:
    if not PROC_PATH.exists():
        raise RuntimeError(
            f"{PROC_PATH} does not exist: the time_dilation kernel module isn't loaded. "
            "Build it in kernel/ and load it with insmod."
        )


def set_dilation(cgroup_id: int, factor: float) -> None:
    """Tags a cgroup, or changes the factor of one that is already tagged.

    Changing it does not step the clocks of the processes inside."""
    require_module_loaded()
    run(["tee", str(PROC_PATH)], input_text=f"set {cgroup_id} {round(factor * 1000)}\n")


def clear_dilation(cgroup_id: int) -> None:
    """Drops a tag. Best effort, so that it is safe in teardown paths.

    Do this after the processes have exited: see README.md, "Limitations"."""
    if not PROC_PATH.exists():
        return
    try:
        run(["tee", str(PROC_PATH)], input_text=f"clear {cgroup_id}\n")
    except RuntimeError:
        pass


def tagged() -> dict[int, float]:
    """Every tagged cgroup id and its factor."""
    if not PROC_PATH.exists():
        return {}
    out: dict[int, float] = {}
    # A line with the current time, one with the vDSO mode, the column names,
    # then one line per cgroup.
    for line in run(["cat", str(PROC_PATH)]).splitlines():
        parts = line.split()
        if parts and parts[0].isdigit():
            out[int(parts[0])] = int(parts[1]) / 1000
    return out


def clear_all() -> int:
    """Drops every tag and returns how many there were.

    Worth calling before a run, not only after one. A run that was killed never
    cleared its tags, and the kernel reuses cgroup ids, so a leftover tag can
    end up on an unrelated container."""
    ids = list(tagged())
    for cgroup_id in ids:
        clear_dilation(cgroup_id)
    return len(ids)


def pid_cgroup_id(pid: int) -> int:
    """The cgroup v2 id of a running process."""
    for line in Path(f"/proc/{pid}/cgroup").read_text().splitlines():
        if line.startswith("0::"):
            return (CGROUP_ROOT / line[3:].lstrip("/")).stat().st_ino
    raise RuntimeError(f"process {pid} is not in a cgroup v2 hierarchy")


def container_cgroup_id(container: str) -> int:
    """The cgroup v2 id of a running Docker container."""
    proc = subprocess.run(
        ["docker", "inspect", "--format", "{{.State.Pid}}", container],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"docker inspect {container} failed: {proc.stderr.strip()}")
    pid = int(proc.stdout)
    if pid == 0:
        raise RuntimeError(f"container {container!r} is not running")
    try:
        return pid_cgroup_id(pid)
    except OSError as error:
        raise RuntimeError(f"container {container!r} exited: {error}") from error
