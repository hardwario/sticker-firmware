#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""NFC scenarios on a provisioned device, through the simulated phone (playbook AT-NFC)."""

import pytest

from simctl import Sim


@pytest.fixture(scope="module")
def keyed(exe, log_dir):
    dev = Sim(exe, log_dir, "nfc-keyed").start("lorawan", ("config interval-report 60",))
    # Let the boot finish (join, first uplink) so the mailbox is served at once
    dev.wait_uplink(port=2, timeout=180, since=0)
    yield dev
    dev.stop()


def test_owner_get_info(keyed):
    """AT-NFC-02: encrypted get_info, every page."""
    pages = keyed.nfc({"get_info": {}})
    assert pages and "info" in pages[0], pages


def test_set_param_save_reboot(keyed):
    """AT-NFC-03: set_param + settings_save over NFC survives the reboot."""
    keyed.nfc({"set_param": {"application": {"interval_report": 300}}})
    at = keyed.sim.mark()
    keyed.nfc({"settings_save": {}})
    keyed.sim.expect(r"main: Alive", 30, at)
    keyed.phone = None  # nonce state starts over after the reboot
    keyed.shell("send")
    keyed.wait_uplink(port=2, timeout=180)  # boot done, mailbox free
    assert "interval-report 300" in keyed.shell("config show")


def test_clock_sync_nfc(keyed):
    """AT-CLK-02: clock_sync{unix_time} over NFC answers Info with the time."""
    r = keyed.nfc({"clock_sync": {"unix_time": 1767225600}})[0]
    assert int(r["info"]["unix_time"]) == 1767225600, r
