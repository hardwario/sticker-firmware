#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""LoRaWAN (EU868) scenarios against sim_air.py (playbook AT-LRW, AT-CFG, AT-CLK)."""

import time

UNIX_2026 = 1767225600  # 2026-01-01
UNIX_2099 = 4070908800  # 2099-01-01, first rejected second


def test_telemetry_decoded(lrw):
    """AT-LRW-01/05: joined, periodic telemetry decodes."""
    up = lrw.wait_uplink(port=2, timeout=90)
    assert up["transport"] == "lorawan"
    assert "temperature" in up["decoded"] and "voltage" in up["decoded"]


def test_get_info(lrw):
    """AT-LRW-04/06: get_info downlink answers Info with the request seq."""
    r = lrw.command({"seq": 11, "get_info": {}})
    assert "info" in r, r
    assert r["info"]["fw_version"].startswith("2.")


def test_set_param_get_param(lrw):
    """AT-CFG-01/03, AT-LRW-06: set_param over the radio, read back by get_param."""
    r = lrw.command({"seq": 12, "set_param": {"application": {"interval_report": 120}}})
    assert "error" not in r, r
    r = lrw.command({"seq": 13, "get_param": {"application_field": [3]}})
    assert "error" not in r, r
    assert '"interval_report": 120' in str(r).replace("'", '"'), r


def test_set_param_out_of_range(lrw):
    """AT-CFG-02: an out-of-range value is refused with an Error."""
    r = lrw.command({"seq": 14, "set_param": {"application": {"interval_report": 1}}})
    assert "error" in r, r


def test_clock_sync_unix_time(lrw):
    """#584 / AT-CLK-02: clock_sync{unix_time} over LoRaWAN sets the RTC."""
    r = lrw.command({"seq": 21, "clock_sync": {"unix_time": UNIX_2026}})
    assert int(r["info"]["unix_time"]) == UNIX_2026, r
    assert abs(lrw.clock() - UNIX_2026) < 30


def test_clock_sync_out_of_range(lrw):
    """#584 / AT-ADV-09: unix_time outside 2024..2099 -> BAD_REQUEST, RTC kept."""
    for seq, unix in ((22, 1), (23, UNIX_2099)):
        before = lrw.clock()
        r = lrw.command({"seq": seq, "clock_sync": {"unix_time": unix}})
        assert r.get("error", {}).get("code") == "BAD_REQUEST", r
        assert abs(lrw.clock() - before) < 300


def test_clock_sync_network(lrw):
    """AT-CLK-02: bare clock_sync re-syncs from DeviceTimeAns and answers Info."""
    r = lrw.command({"seq": 24, "clock_sync": {}}, timeout=300)
    assert "info" in r, r
    assert abs(lrw.clock() - time.time()) < 120
