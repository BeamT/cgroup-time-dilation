# SPDX-License-Identifier: GPL-2.0-only
"""Starting a process so that its clock is dilated from its first read.

A process's clock reads are switched over when it execs, so the cgroup has to be
tagged BEFORE the real program execs. For a container that means wrapping its
command in a gate: start the container, let the wrapper wait for a file, tag the
cgroup, then create the file.
"""

from __future__ import annotations

from pathlib import Path

#: Where the gate directory is mounted inside the container.
GATE_MOUNT = "/run/time-dilation"
GATE_FILE = "ready"
#: Creating a time namespace is privileged.
CAPABILITIES = ["SYS_ADMIN"]


def in_time_namespace(command: str) -> str:
    """Shell code that execs `command` in a time namespace of its own, or
    unchanged where that isn't possible.

    A private time namespace is what lets the module dilate clock reads inside
    the vDSO. Without one every read becomes a system call: still correct, and
    fine for an event-driven service, but ruinous for a program that polls the
    clock in a loop. The probe matters because busybox's `unshare`, common in
    small images, has no --time and would otherwise keep the container from
    starting at all."""
    return (
        "if unshare --time -- true 2>/dev/null; "
        f"then exec unshare --time -- {command}; "
        f"else exec {command}; fi"
    )


def gated(command: str) -> str:
    """Shell code that waits for the gate to open, then execs `command`.

    The gate file is consumed. A container that crashes and is restarted gets a
    new, untagged cgroup and must wait again until that one is tagged."""
    gate = f"{GATE_MOUNT}/{GATE_FILE}"
    return (
        f"while [ ! -f {gate} ]; do sleep 0.05; done; rm -f {gate}; "
        f"{in_time_namespace(command)}"
    )


def open_gate(directory: Path) -> None:
    """Lets the container whose GATE_MOUNT is `directory` proceed."""
    (directory / GATE_FILE).touch()
