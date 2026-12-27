# SPDX-License-Identifier: GPL-2.0-only
"""Raising the dilation factor while a simulation runs.

How much dilation a simulation needs depends on the host and on the traffic, and
is only known once traffic flows. The simulator reports what a simulated second
costs (ns3/model/dilation-progress.h). When that exceeds the current factor,
DilationController raises it everywhere at once: the containers, whatever else
the caller stretches, and the simulator itself.
"""

from __future__ import annotations

import json
import logging
import threading
from collections.abc import Callable, Iterable, Mapping
from pathlib import Path

from time_dilation import cgroups, launch

logger = logging.getLogger(__name__)


def last_record(progress_file: Path) -> dict | None:
    """The last complete JSON line of a progress file, if there is one.

    Reads the whole file each time. It holds one short line per second, and this
    way a writer that starts late or is killed mid-line does no harm."""
    try:
        lines = progress_file.read_text().splitlines()
    except OSError:
        return None
    for line in reversed(lines):
        try:
            return json.loads(line)
        except json.JSONDecodeError:
            continue
    return None


class DilationController:
    """Raises the factor when the simulator can't hold the pace it was given.

    Only ever raises it. Lowering it would gain nothing but a shorter run, and a
    factor that was needed once under peak load is the right one to keep.
    """

    SAMPLE_INTERVAL_S = 1.0
    #: How far the measured cost may exceed the factor before anything happens.
    #: Pacing jitter alone reaches a few percent.
    TRIGGER_RATIO = 1.1
    #: How many simulation events from the host may be waiting. The cost is a
    #: median over a window, so a backlog built up in a burst slides out of it
    #: long before it has drained; this is what still sees it. A healthy run
    #: stays below 5, a stuck one goes into the hundreds.
    TRIGGER_PENDING = 20
    #: Consecutive samples over either trigger, so that one slow second can't
    #: move the factor.
    TRIGGER_SAMPLES = 3
    #: Applied to the measured cost, not to the current factor.
    HEADROOM = 1.25
    #: Largest single step. Too large a factor is no safe failure: the run takes
    #: that much longer.
    MAX_STEP = 2.0
    #: A run that wants more than this does not need a bigger number, it needs a
    #: bigger host or a smaller network.
    MAX_FACTOR = 32.0
    #: How often to look for restarted containers, one `docker inspect` each.
    RECONCILE_INTERVAL_S = 5.0

    def __init__(
        self,
        *,
        progress_file: Path,
        control_file: Path,
        initial_factor: float = 1.0,
        cgroup_ids: Iterable[int] = (),
        containers: Mapping[str, Path] | None = None,
        on_change: Callable[[float], None] | None = None,
    ) -> None:
        """
        cgroup_ids: cgroups to keep at the current factor
        containers: Docker containers started with launch.gated(), by name, with
            the host directory mounted at launch.GATE_MOUNT. They are tagged and
            released here, again after every restart.
        on_change: called with the new factor before the simulator changes, for
            anything else that has to follow, like network.stretch_timeouts()
        """
        self._progress_file = progress_file
        self._control_file = control_file
        self._factor = initial_factor
        self._cgroup_ids = set(cgroup_ids)
        self._containers = dict(containers or {})
        self._container_cgroups: dict[str, int] = {}
        self._on_change = on_change
        self._over = 0
        self._history: list[dict] = []
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

    @property
    def factor(self) -> float:
        return self._factor

    def history(self) -> list[dict]:
        """Every change so far, with the measurement behind it."""
        return list(self._history)

    def start(self) -> None:
        for cgroup_id in self._cgroup_ids:
            cgroups.set_dilation(cgroup_id, self._factor)
        self._reconcile_containers()
        self._control_file.write_text(f"{self._factor}\n")
        self._thread = threading.Thread(target=self._run, name="dilation-controller", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=5)

    def _run(self) -> None:
        since_reconcile = 0.0
        while not self._stop.wait(self.SAMPLE_INTERVAL_S):
            record = last_record(self._progress_file)
            if record:
                self._check(record)
            since_reconcile += self.SAMPLE_INTERVAL_S
            if since_reconcile >= self.RECONCILE_INTERVAL_S:
                since_reconcile = 0.0
                self._reconcile_containers()

    def _reconcile_containers(self) -> None:
        """Tags and releases containers that are new or came back.

        A restarted container has a new cgroup, which nobody has tagged, and is
        waiting at its gate. The gate is opened ONLY together with a new tag.
        Opening it on every pass would leave it open between passes, and a
        container that crashed would run on, undilated, before it was tagged."""
        for name, gate in self._containers.items():
            try:
                cgroup_id = cgroups.container_cgroup_id(name)
            except RuntimeError:
                continue  # between exit and restart: next pass
            previous = self._container_cgroups.get(name)
            if cgroup_id == previous:
                continue
            try:
                cgroups.set_dilation(cgroup_id, self._factor)
            except RuntimeError as error:
                logger.warning("could not tag %s: %s", name, error)
                continue
            if previous is not None:
                logger.info("%s restarted, tagged again at factor %.2f", name, self._factor)
                self._cgroup_ids.discard(previous)
                cgroups.clear_dilation(previous)
            self._cgroup_ids.add(cgroup_id)
            self._container_cgroups[name] = cgroup_id
            launch.open_gate(gate)

    def _check(self, record: dict) -> None:
        """Decides, from one progress record, whether to raise the factor."""
        cost = record.get("windowLagRatio") or record.get("lagRatio") or 0.0
        pending = (record.get("injection") or {}).get("pending") or 0
        backlogged = pending >= self.TRIGGER_PENDING
        if cost <= self._factor * self.TRIGGER_RATIO and not backlogged:
            self._over = 0
            return
        self._over += 1
        if self._over < self.TRIGGER_SAMPLES:
            return
        self._over = 0
        largest = min(self.MAX_FACTOR, self._factor * self.MAX_STEP)
        # With a backlog the cost is not to be trusted, so take a full step.
        target = largest if backlogged else min(largest, round(cost * self.HEADROOM, 3))
        if target > self._factor:
            self._apply(target, cost, pending, record)

    def _apply(self, target: float, cost: float, pending: int, record: dict) -> None:
        # Containers first, simulator last. In between, the containers run
        # slower than the network, which gives their timeouts more room. The
        # other way round they would briefly have less, and a timeout that
        # fires early is what all this is there to prevent.
        for cgroup_id in self._cgroup_ids:
            try:
                cgroups.set_dilation(cgroup_id, target)
            except RuntimeError as error:
                logger.warning("could not tag cgroup %s: %s", cgroup_id, error)
        if self._on_change:
            self._on_change(target)
        self._control_file.write_text(f"{target}\n")
        self._history.append(
            {
                "atSimS": record.get("tSimS"),
                "atRealS": record.get("tRealS"),
                "cost": cost,
                "pending": pending,
                "fromFactor": self._factor,
                "toFactor": target,
            }
        )
        logger.info(
            "a simulated second costs %.2f s with %d events waiting: factor %.2f -> %.2f",
            cost, pending, self._factor, target,
        )
        self._factor = target
