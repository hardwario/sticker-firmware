"""Tests for the alarmgen west command (#601): the alarm type registry
app_alarm_types.yaml, its validation, the append-only numbering guard, and that
the committed generated outputs (app_alarm_types.h, the proto / decoder / doc
regions, alarm_types.json) are in sync with the YAML.

Run: `pytest scripts/west_commands/tests` (from the repo root, inside the venv).
"""
import copy
import json
from pathlib import Path

import yaml as pyyaml

import alarmgen

REPO = Path(__file__).resolve().parents[3]
REGISTRY = REPO / "app" / "src" / "app_alarm_types.yaml"


def _registry():
    return pyyaml.safe_load(REGISTRY.read_text())


def _type(reg, name):
    return next(t for t in reg["types"] if t["name"] == name)


# --- committed registry ---------------------------------------------------

def test_committed_registry_is_valid():
    assert alarmgen.validate(_registry()) == []


def test_committed_outputs_are_up_to_date():
    """`west alarmgen --check` passes: every generated file matches the YAML."""
    assert alarmgen.run(REGISTRY, check=True) == 0


def test_builtin_rules_fit_the_raw_format_and_skip_event_log_markers():
    m = alarmgen.build_model(_registry())
    for t in m["types"]:
        if t["rule"] is not None:
            # raw format carries 7 bits; 0xFA..0xFD are event log markers
            assert t["rule"] < 0x7F, t["name"]


def test_json_lists_every_type_with_its_rule():
    data = json.loads((REPO / "app" / "decoder" / "alarm_types.json").read_text())
    names = {t["name"]: t for t in data["types"]}
    assert names["no_data"]["rule"] == 0x40
    assert names["sensor_mismatch"]["rule"] == 0x41
    assert names["battery_low"]["rule"] == 0x60
    assert names["restart"]["rule"] == 0x70
    assert names["low"]["rule"] is None


# --- validation -----------------------------------------------------------

def test_rejects_overlapping_sections():
    reg = _registry()
    reg["sections"]["power"]["rule"] = [0x50, 0x6F]
    assert any("overlaps" in e for e in alarmgen.validate(reg))


def test_rejects_duplicate_rule_code():
    reg = _registry()
    _type(reg, "sensor_mismatch")["code"] = 0
    assert any("duplicate rule code" in e for e in alarmgen.validate(reg))


def test_rejects_code_outside_section():
    reg = _registry()
    _type(reg, "restart")["code"] = 0x40
    assert any("code must be" in e for e in alarmgen.validate(reg))


def test_rejects_user_type_with_code():
    reg = _registry()
    _type(reg, "low")["code"] = 1
    assert any("user type has no rule code" in e for e in alarmgen.validate(reg))


def test_rejects_duplicate_status_bit_and_unknown_codec():
    reg = _registry()
    _type(reg, "restart")["status_bit"] = 4
    _type(reg, "battery_low")["value"] = "nope"
    errors = alarmgen.validate(reg)
    assert any("duplicate status_bit" in e for e in errors)
    assert any("unknown value codec" in e for e in errors)


def test_rejects_unknown_key():
    reg = _registry()
    _type(reg, "restart")["colour"] = "red"
    assert any("unknown key 'colour'" in e for e in alarmgen.validate(reg))


# --- numbering guard ------------------------------------------------------

def _header(reg):
    return alarmgen.render_header(alarmgen.build_model(reg))


def test_guard_accepts_unchanged_and_appended():
    reg = _registry()
    committed = _header(reg)
    grown = copy.deepcopy(reg)
    grown["types"].append({"id": 8, "name": "test_new", "section": "system", "code": 1,
                           "label": "x", "since": "2.1"})
    assert alarmgen.validate(grown) == []
    assert alarmgen.guard_no_renumber(_header(reg), committed) == []
    assert alarmgen.guard_no_renumber(_header(grown), committed) == []


def test_guard_rejects_renumbered_type_and_rule():
    reg = _registry()
    committed = _header(reg)
    changed = copy.deepcopy(reg)
    _type(changed, "restart")["id"] = 9
    _type(changed, "battery_low")["code"] = 1
    errors = alarmgen.guard_no_renumber(_header(changed), committed)
    assert any("APP_ALARM_TYPE_RESTART" in e for e in errors)
    assert any("APP_ALARM_RULE_BATTERY_LOW" in e for e in errors)


def test_guard_rejects_removed_type():
    reg = _registry()
    committed = _header(reg)
    removed = copy.deepcopy(reg)
    removed["types"] = [t for t in removed["types"] if t["name"] != "restart"]
    assert any("removed" in e for e in alarmgen.guard_no_renumber(_header(removed), committed))
