#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""NFC on a factory-fresh device (playbook AT-NFC-01/02). A module of its own:
module fixtures live until the module ends and two simulators cannot share
the NFC port."""

import pytest


def test_basic_info_plain(bare):
    """AT-NFC-01: plaintext get_basic_info on a factory-fresh device."""
    r = bare.nfc({"get_basic_info": {}}, channel="plain")[0]
    assert r["basic_info"]["fw_major"] == 2


def test_encrypted_needs_key(bare):
    """AT-NFC-02: the owner channel is refused before a key is provisioned."""
    with pytest.raises(RuntimeError):
        bare.nfc({"get_info": {}}, channel="owner")
