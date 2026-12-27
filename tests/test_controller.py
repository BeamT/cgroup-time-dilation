# SPDX-License-Identifier: GPL-2.0-only
from __future__ import annotations

from pathlib import Path

import pytest

from time_dilation import cgroups, launch
from time_dilation.controller import DilationController, last_record


@pytest.fixture
def kernel(monkeypatch):
    """Stands in for /proc/time_dilation and Docker."""

    class Kernel:
        tags: dict[int, float] = {}
        containers: dict[str, int] = {}
        log: list = []

        def set(self, cgroup_id, factor):
            self.tags[cgroup_id] = factor
            self.log.append(("tag", cgroup_id, factor))

        def container(self, name):
            if name not in self.containers:
                raise RuntimeError("no such container")
            return self.containers[name]

    fake = Kernel()
    fake.tags, fake.containers, fake.log = {}, {}, []
    monkeypatch.setattr(cgroups, "set_dilation", fake.set)
    monkeypatch.setattr(cgroups, "clear_dilation", lambda i: fake.tags.pop(i, None))
    monkeypatch.setattr(cgroups, "container_cgroup_id", fake.container)
    return fake


def controller(tmp_path: Path, factor: float = 3.0, **kwargs) -> DilationController:
    return DilationController(
        progress_file=tmp_path / "progress.jsonl",
        control_file=tmp_path / "factor",
        initial_factor=factor,
        **kwargs,
    )


def record(cost: float, pending: int = 0) -> dict:
    return {
        "tSimS": 10.0,
        "tRealS": 30.0,
        "windowLagRatio": cost,
        "lagRatio": 1.0,
        "injection": {"pending": pending},
    }


def feed(c: DilationController, *records: dict) -> None:
    for r in records:
        c._check(r)


def test_a_simulation_that_keeps_up_is_left_alone(tmp_path, kernel):
    c = controller(tmp_path)
    feed(c, *[record(3.1, pending=4)] * 10)
    assert c.factor == 3.0
    assert c.history() == []


def test_too_high_a_cost_raises_the_factor_with_headroom(tmp_path, kernel):
    c = controller(tmp_path)
    feed(c, *[record(4.0)] * 3)
    assert c.factor == pytest.approx(4.0 * DilationController.HEADROOM)
    assert c.history()[0]["fromFactor"] == 3.0


def test_one_step_at_most_doubles_the_factor(tmp_path, kernel):
    c = controller(tmp_path, factor=1.0)
    feed(c, *[record(1174.0)] * 3)
    assert c.factor == 2.0


def test_the_factor_has_a_ceiling(tmp_path, kernel):
    c = controller(tmp_path, factor=30.0)
    feed(c, *[record(100.0)] * 6)
    assert c.factor == DilationController.MAX_FACTOR
    assert len(c.history()) == 1


def test_a_backlog_raises_the_factor_even_when_the_cost_looks_fine(tmp_path, kernel):
    c = controller(tmp_path)
    feed(c, *[record(1.0, pending=300)] * 3)
    assert c.factor == 6.0
    assert c.history()[0]["pending"] == 300


def test_a_short_spike_does_nothing(tmp_path, kernel):
    c = controller(tmp_path)
    feed(c, record(9.0), record(9.0, pending=300), record(3.0), record(9.0), record(9.0))
    assert c.factor == 3.0


def test_containers_change_before_the_simulator(tmp_path, kernel):
    seen = []

    def on_change(factor):
        seen.append((factor, dict(kernel.tags), (tmp_path / "factor").exists()))

    c = controller(tmp_path, cgroup_ids=[1, 2], on_change=on_change)
    feed(c, *[record(4.0)] * 3)
    assert seen == [(5.0, {1: 5.0, 2: 5.0}, False)]
    assert (tmp_path / "factor").read_text() == "5.0\n"


def test_a_new_container_is_tagged_before_its_gate_opens(tmp_path, kernel):
    kernel.containers["web"] = 111
    c = controller(tmp_path, containers={"web": tmp_path})
    c._reconcile_containers()
    assert kernel.tags == {111: 3.0}
    assert (tmp_path / launch.GATE_FILE).exists()


def test_a_restarted_container_is_tagged_again_and_follows_later_changes(tmp_path, kernel):
    kernel.containers["web"] = 111
    c = controller(tmp_path, containers={"web": tmp_path})
    c._reconcile_containers()
    kernel.containers["web"] = 999
    c._reconcile_containers()
    assert kernel.tags == {999: 3.0}
    feed(c, *[record(4.0)] * 3)
    assert kernel.tags == {999: 5.0}


def test_the_gate_only_opens_together_with_a_new_tag(tmp_path, kernel):
    gate = tmp_path / launch.GATE_FILE
    kernel.containers["web"] = 111
    c = controller(tmp_path, containers={"web": tmp_path})
    c._reconcile_containers()
    gate.unlink()  # what the wrapper does before it execs
    c._reconcile_containers()
    assert not gate.exists()
    kernel.containers["web"] = 999
    c._reconcile_containers()
    assert gate.exists()


def test_a_container_between_exit_and_restart_is_skipped(tmp_path, kernel):
    c = controller(tmp_path, containers={"web": tmp_path})
    c._reconcile_containers()
    assert kernel.tags == {}
    assert not (tmp_path / launch.GATE_FILE).exists()


def test_last_record_survives_a_missing_file_and_a_cut_off_line(tmp_path):
    path = tmp_path / "progress.jsonl"
    assert last_record(path) is None
    path.write_text('{"tSimS": 1}\n{"tSimS": 2}\n{"tSi')
    assert last_record(path) == {"tSimS": 2}
