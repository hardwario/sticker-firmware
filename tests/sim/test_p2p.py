#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""P2P (TOWER protocol) scenarios against the simulated hub (playbook AT-LRW-09, HIL-P2P)."""

import time

UNIX_2027 = 1798761600  # 2027-01-01


def test_telemetry(p2p):
    up = p2p.wait_uplink(port=2, timeout=90)
    assert up["transport"] == "p2p"
    assert "temperature" in up["decoded"]


def test_get_info(p2p):
    r = p2p.command({"seq": 31, "get_info": {}})
    assert "info" in r, r


def test_clock_sync_unix_time(p2p):
    """#584: clock_sync{unix_time} over P2P sets the RTC."""
    r = p2p.command({"seq": 32, "clock_sync": {"unix_time": UNIX_2027}})
    assert int(r["info"]["unix_time"]) == UNIX_2027, r
    assert abs(p2p.clock() - UNIX_2027) < 30


def test_clock_sync_out_of_range(p2p):
    r = p2p.command({"seq": 33, "clock_sync": {"unix_time": 1}})
    assert r.get("error", {}).get("code") == "BAD_REQUEST", r


def test_clock_sync_network(p2p):
    r = p2p.command({"seq": 34, "clock_sync": {}}, timeout=300)
    assert "info" in r, r
    assert abs(p2p.clock() - time.time()) < 120
