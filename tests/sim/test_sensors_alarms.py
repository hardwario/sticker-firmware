#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""Sensors and alarms with the emulated peripherals (playbook AT-SEN, AT-ALM)."""

import pytest


@pytest.fixture(scope="module")
def dev(exe, log_dir):
    from simctl import Sim

    d = Sim(exe, log_dir, "sensors").start("lorawan", (
        "config interval-report 60", "config cap-barometer true",
        "config cap-accelerometer true",
        "config accel-motion-sensitivity high", "config cap-w1-sensors true",
        "config cap-hall-left true", "config interval-sample 5",
        "alarm set 0 mb hall-left-state from 0 to 1 dwell 0"))
    d.wait_uplink(port=2, timeout=120, since=0)
    yield d
    d.stop()


def test_sht_value_in_telemetry(dev):
    """AT-SEN-01: an emulated SHT40 value reaches the decoded telemetry."""
    dev.shell("sim sht 31.5 60")
    at = dev.air.mark()
    dev.sim.send("send")
    up = dev.wait_uplink(port=2, timeout=120, since=at)
    assert abs(up["decoded"]["temperature"] - 31.5) < 0.2, up["decoded"]


def test_barometer(dev):
    """AT-SEN-08."""
    at = dev.sim.mark()
    dev.shell("sim baro 950 18")
    dev.sim.expect(r"Pressure: 950\.00 hPa", 30, at)


def test_accelerometer_motion(dev):
    """AT-SEN-05."""
    at = dev.sim.mark()
    dev.shell("sim accel shake")
    dev.sim.expect(r"Accelerometer motion detected", 10, at)


def test_w1_enroll(dev):
    """AT-SEN-06: 1-Wire auto-enrolment of the emulated DS18B20."""
    at = dev.sim.mark()
    dev.shell("w1 enroll")
    dev.sim.expect(r"Slot 1 auto-enrolled dallas", 30, at)


def test_hall_edge_alarm(dev):
    """AT-ALM-03: a Hall edge fires the rule and sends an alarm uplink (fPort 3)."""
    at = dev.air.mark()
    dev.shell("sim pin hall_l 0")
    up = dev.wait_uplink(port=3, timeout=120, since=at)
    assert up["decoded"], up
