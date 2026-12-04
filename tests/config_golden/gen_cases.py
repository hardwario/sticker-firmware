#!/usr/bin/env python3
# Copyright (c) 2026 HARDWARIO a.s.
# SPDX-License-Identifier: Apache-2.0
"""Generate the SetParam / GetParam golden-test case table from app_config.yml.

The field list is NOT hand-written: it comes from configen's own ingest model
(build_ingest_model), i.e. exactly the fields, kinds, ranges, ZERO_OK flags,
enum bounds and transport gating the generated app_config_ingest.c is built
from. The C test (src/main.c) sets every field generically through the nanopb
field descriptors (pb_field_iter_find on the SetParam / GetParam submessage),
so no per-field C code exists in the test either.

Output: a C include with the case arrays. Invoked by CMakeLists.txt at build
time (so a new yml field automatically becomes new cases and the golden file
must be regenerated), and usable by hand:

    gen_cases.py <app_config.yml> <app_config.proto> <out.inc>
"""

import re
import sys
from pathlib import Path

import yaml

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "scripts" / "west_commands"))
try:
    import jinja2  # noqa: F401  (configen imports it; only its models are used here)
except ImportError:
    import types
    sys.modules["jinja2"] = types.SimpleNamespace(Environment=None, FileSystemLoader=None)
import configen  # noqa: E402

KIND = {"bool": "GK_INT", "enum": "GK_INT", "int_ranged": "GK_INT", "plain": "GK_INT",
        "bytes": "GK_BYTES"}


def msg_fields(proto_text, msg):
    """{field_name: number} of one nested message (`message <msg> { ... }`)."""
    m = re.search(r"message\s+" + msg + r"\s*\{(.*?)\n    \}", proto_text, re.S)
    if not m:
        sys.exit(f"message {msg} not found in proto")
    return {n: int(i) for n, i in re.findall(r"(\w+)\s*=\s*(\d+)\s*;", m.group(1))}


LIMITS = {"UINT8_MAX": 255, "UINT16_MAX": 65535, "UINT32_MAX": 4294967295,
          "INT8_MIN": -128, "INT8_MAX": 127, "INT16_MIN": -32768, "INT16_MAX": 32767,
          "INT32_MIN": -2147483648, "INT32_MAX": 2147483647}


def num(v):
    """A configen min/max string (literal or <stdint.h> limit macro) as int."""
    v = str(v).strip()
    return LIMITS[v] if v in LIMITS else int(v.rstrip("uUlL"), 0)


def c_int(v):
    return f"INT64_C({v})"


def main():
    yml, proto, out = map(Path, sys.argv[1:4])
    config = yaml.safe_load(yml.read_text())
    configen.normalize_access(config)
    model = configen.build_ingest_model(config)
    ptext = proto.read_text()
    sp = msg_fields(ptext, "SetParam")
    gp = msg_fields(ptext, "GetParam")

    sets = []   # (name, [(sp_tag, tag, kind, value)], alarms_replace)
    gets = []   # (name, gp_tag, tag)
    pages = []  # (name, gp_tag, [tags])
    last_fault = {}  # group -> the last OUT_OF_RANGE input of the group
    first_fault = {}  # group -> (sp_tag, tag, value) of a known OUT_OF_RANGE input
    first_valid = {}  # group -> (sp_tag, tag, kind, value) of a valid input

    for g in model["ingest_groups"]:
        key = g["key"]
        st, gt = sp[key], gp[f"{key}_field"]
        dump_tags = []
        for p in g["params"]:
            name = f"{key}.{p['proto_name']}"
            k = p["kind"]
            vals = []  # (label, value)
            if k == "bool":
                vals = [("valid", 1), ("valid0", 0)]
            elif k == "enum":
                vals = [("valid", p["enum_max"]), ("valid0", 0),
                        ("enum_oob", p["enum_max"] + 1), ("enum_neg", -1)]
            elif k == "int_ranged":
                lo, hi = num(p["min"]), num(p["max"])
                vals = [("min", lo), ("max", hi), ("min-1", lo - 1), ("max+1", hi + 1)]
                if p.get("zero_allowed"):
                    vals.append(("zero_ok", 0))
            elif k == "plain":
                vals = [("valid", 123456), ("valid0", 0), ("big", 0xFFFFFFFF)]
            elif k == "bytes":
                # value = fill seed; the C side fills the fixed-length array
                vals = [("pattern", 0x5A), ("zero", 0)]
            else:
                sys.exit(f"unhandled kind {k} for {name}")
            for label, v in vals:
                sets.append((f"{name}={label}", [(st, p["tag"], KIND[k], v)], False))
                if label in ("max+1", "enum_oob") and key not in first_fault:
                    first_fault[key] = (st, p["tag"], KIND[k], v)
                if label in ("max+1", "enum_oob"):
                    last_fault[key] = (st, p["tag"], KIND[k], v)
                if label in ("max", "valid", "pattern") and key not in first_valid:
                    first_valid[key] = (st, p["tag"], KIND[k], v)
            if (p["dump"] or p["dump_nfc_only"]) and not p["callback"]:
                dump_tags.append(p["tag"])
            gets.append((name, gt, p["tag"]))
        pages.append((f"{key}.*", gt, dump_tags[:16]))
        if len(dump_tags) > 16:
            pages.append((f"{key}.*16", gt, dump_tags[16:32]))
        if len(dump_tags) > 32:
            pages.append((f"{key}.*32", gt, dump_tags[32:48]))

    # Two faults in ONE group: fault_field must name the first offending tag.
    for key, lf in last_fault.items():
        if lf != first_fault[key]:
            sets.append((f"batch:{key}!!", [first_fault[key], lf], False))

    # Multi-group batches: a valid write in an earlier group + a fault in a later
    # group -> fault_field = group*100 + tag and the earlier write rolled back.
    keys = [g["key"] for g in model["ingest_groups"]]
    for i, a in enumerate(keys):
        for b in keys[i + 1:]:
            if a in first_valid and b in first_fault:
                sets.append((f"batch:{a}+{b}!", [first_valid[a], first_fault[b]], False))
            if a in first_fault and b in first_fault:
                sets.append((f"batch:{a}!+{b}!", [first_fault[a], first_fault[b]], False))

    # alarms_replace (hand-written path in app_cmd.c).
    al = next(g for g in model["ingest_groups"] if g["key"] == "alarms")
    slot = next(p for p in al["params"] if p["kind"] == "bytes")
    # Seed two other slots first so the clear done by alarms_replace is visible.
    seed = [(sp["alarms"], q["tag"], "GK_BYTES", 0x22)
            for q in [q for q in al["params"] if q["kind"] == "bytes"][1:3]]
    n_plain = len(sets)
    sets.append(("alarms_replace", [], True))
    sets.append(("alarms_replace+slot", [(sp["alarms"], slot["tag"], "GK_BYTES", 0x11)], True))
    for b in keys:
        if b != "alarms" and b in first_fault:
            sets.append((f"alarms_replace+slot+{b}!",
                         [(sp["alarms"], slot["tag"], "GK_BYTES", 0x11), first_fault[b]], True))

    sets = [(n, it, r, seed if i >= n_plain else []) for i, (n, it, r) in enumerate(sets)]

    def items(lst):
        return ", ".join(f"{{{s}, {t}, {k}, {c_int(v)}}}" for s, t, k, v in lst)

    L = ["/* GENERATED by tests/config_golden/gen_cases.py from app_config.yml",
         " * -- do not edit. */", ""]
    L.append("static const struct set_case set_cases[] = {")
    for name, its, rep, sd in sets:
        L.append(f'\t{{"{name}", {len(its)}, {{{items(its)}}}, {str(rep).lower()}, '
                 f'{len(sd)}, {{{items(sd)}}}}},')
    L.append("};\n")
    L.append("static const struct get_case get_cases[] = {")
    for name, gt, tag in gets:
        L.append(f'\t{{"{name}", {gt}, 1, {{{tag}}}}},')
    for name, gt, tags in pages:
        L.append(f'\t{{"{name}", {gt}, {len(tags)}, {{{", ".join(map(str, tags))}}}}},')
    L.append("};")
    out.write_text("\n".join(L) + "\n")


if __name__ == "__main__":
    main()
