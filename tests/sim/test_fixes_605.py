#
# Simulator checks for PR #605 (emulator test findings):
#   N-4 DevNonce reserved before the JoinRequest (power cut inside the join)
#   N-2 shell reboot flushes the pulse counters
#   N-5 req_events.priority skips the bulk reserve
#   shell `config lrw-datarate <n>`
#
import re
import time

import pytest

from simctl import Proc, Sim


def _joins(dev):
    return [l for l in dev.air.lines if "join DevEUI" in l]


def _devnonces(dev):
    return [int(m.group(1)) for l in _joins(dev) if (m := re.search(r"DevNonce (\d+)", l))]


@pytest.fixture(scope="module")
def lrw(exe, log_dir):
    d = Sim(exe, log_dir, "fix605").start("lorawan", (
        "config interval-report 60", "config lrw-adr false", "config lrw-datarate 5",
        "config cap-gpio-mode inputs", "config cap-gpio-input-a pulse",
        "config input-a-counter true", "config cap-hall-left true",
        "config interval-sample 5",
        "alarm set 0 mb hall-left-state from 0 to 1 dwell 0"))
    d.wait_uplink(port=2, timeout=120, since=0)
    yield d
    d.stop()


def test_lrw_datarate_plain_number(lrw):
    """`config lrw-datarate 5` is dr5 (start() set it with the number)."""
    out = lrw.shell("config lrw-datarate")
    assert "dr5" in out, out
    assert "invalid" in lrw.shell("config lrw-datarate 8").lower()


def test_n2_reboot_keeps_pulse_counter(lrw):
    """N-2: `ats device reboot` right after pulses keeps the counter."""
    lrw.shell("sim pulse gp_a 37 50", settle=3)
    time.sleep(4)
    at = lrw.sim.mark()
    lrw.sim.send("ats device reboot")
    lrw.sim.expect(r"main: Alive", 30, at)
    up = lrw.wait_uplink(port=2, timeout=180)
    vals = [v for k, v in up["decoded"].items() if k.startswith("input_a")]
    assert 37 in vals, up["decoded"]


def _hall_edge(dev):
    dev.shell("sim pin hall_l 0", settle=0.3)
    time.sleep(6)
    dev.shell("sim pin hall_l 1", settle=0.3)
    time.sleep(6)


def _wait_replay(dev, since, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            up = dev.wait_uplink(port=3, timeout=deadline - time.monotonic(), since=since)
        except Exception:
            return None
        since = dev.air.mark()
        if up["decoded"].get("replay"):
            return up
    return None


def test_n5_req_events_priority(lrw):
    """N-5: with the bulk reserve exhausted a plain req_events waits, the
    priority one is sent."""
    at = lrw.air.mark()
    _hall_edge(lrw)
    lrw.wait_uplink(port=3, timeout=120, since=at)
    lrw.shell("ats radio bulk_cap 1")  # 1 ms/h: no bulk air left
    try:
        # An empty bulk ledger lets one frame through (a frame over the whole
        # cap would otherwise never go): the first replay charges it.
        at = lrw.downlink({"seq": 20, "req_events": {"ranges": [0, 8]}})
        assert _wait_replay(lrw, at, 150) is not None, "first replay not sent"
        at = lrw.downlink({"seq": 21, "req_events": {"ranges": [0, 8]}})
        assert _wait_replay(lrw, at, 90) is None, "plain replay ignored the reserve"
        at = lrw.downlink({"seq": 22, "req_events": {"ranges": [0, 8], "priority": 1}})
        assert _wait_replay(lrw, at, 150) is not None, "priority replay not sent"
    finally:
        lrw.shell("ats radio bulk_cap 0")


@pytest.mark.parametrize("cut_s", [0.2, 1.0, 3.0])
def test_n4_devnonce_not_repeated_after_cut(lrw, cut_s):
    """N-4: a power cut between JoinRequest and JoinAccept must not make the
    next join repeat the DevNonce."""
    n = len(_joins(lrw))
    lrw.sim.stop()
    lrw.sim = Proc("cut", [lrw.exe, f"--flash={lrw.flash}"], lrw.log_dir)
    deadline = time.monotonic() + 60
    while len(_joins(lrw)) == n and time.monotonic() < deadline:
        time.sleep(0.05)
    assert len(_joins(lrw)) > n, "no JoinRequest after the restart"
    time.sleep(cut_s)
    lrw.sim.stop()  # cut inside the join
    lrw.sim = Proc("after", [lrw.exe, f"--flash={lrw.flash}"], lrw.log_dir)
    lrw.wait_uplink(port=2, timeout=180)
    dn = _devnonces(lrw)
    assert len(dn) == len(set(dn)), f"DevNonce repeated: {dn}"
