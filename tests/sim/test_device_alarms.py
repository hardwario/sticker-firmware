#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""Built-in device alarms (#601) with the emulated peripherals: no_data of an
on-board chip and of a machine probe part, and the restart event."""

import pytest


@pytest.fixture(scope="module")
def dev(exe, log_dir):
    from simctl import Sim

    d = Sim(exe, log_dir, "device_alarms").start("lorawan", (
        "config interval-report 60", "config interval-sample 5",
        "config cap-light-sensor true", "config cap-accelerometer true",
        "config cap-w1-sensors true"))
    d.wait_uplink(port=2, timeout=120, since=0)
    yield d
    d.stop()


def _alarm(dev, since, timeout=120, **want):
    """The next fPort 3 alarm whose decoded fields match `want`."""
    deadline_ups = 6
    at = since
    for _ in range(deadline_ups):
        up = dev.wait_uplink(port=3, timeout=timeout, since=at)
        at = dev.air.mark()
        for a in (up.get("decoded") or {}).get("alarms", []):
            if all(a.get(k) == v for k, v in want.items()):
                return a
    raise AssertionError(f"no alarm {want}")


def test_onboard_illuminance_no_data(dev):
    """OPT3001 stops answering → no_data on illuminance (rule sensor), recovers."""
    at = dev.air.mark()
    dev.shell("sim light off")
    a = _alarm(dev, at, type="no_data", channel="illuminance", event="activate")
    assert a["rule"] == "sensor"
    at = dev.air.mark()
    dev.shell("sim light on")
    _alarm(dev, at, type="no_data", channel="illuminance", event="deactivate")


def test_probe_part_no_data_names_missing_channels(dev):
    """A machine probe whose LIS2DH12 NACKs → no_data part + missing channels."""
    dev.shell("sim w1 0 probe")
    at = dev.sim.mark()
    dev.shell("w1 enroll")
    slot = "s" + dev.sim.expect(r"Slot (\d) auto-enrolled machine-probe", 30, at)[1]
    at = dev.air.mark()
    dev.shell("sim probe 0 accel nack")
    a = _alarm(dev, at, timeout=180, type="no_data", part="lis2dh12", event="activate")
    assert a["slot"] == slot
    assert a["missing"] == ["accel-x", "accel-y", "accel-z"], a
    assert "channel" not in a
    at = dev.air.mark()
    dev.shell("sim probe 0 accel ok")
    _alarm(dev, at, timeout=180, type="no_data", part="lis2dh12", event="deactivate")


def test_restart_event(dev):
    """`alarm sim restart` → one-shot restart event, device_status bit 7."""
    at = dev.air.mark()
    dev.shell("alarm sim restart")
    a = _alarm(dev, at, type="restart")
    assert a["rule"] == "system"
    assert a["event"] == "activate"
    assert "alarm-restart" in dev.shell("ats device info")
