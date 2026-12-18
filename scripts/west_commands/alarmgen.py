# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0

"""West command generating the alarm type registry from app_alarm_types.yaml (#601).

An alarm event names who raised it (`rule`: a user rule index or a built-in
section) and what fired (`type`). This command validates the YAML and generates:

- app_alarm_types.h: type / section enums, the wire rule code of every built-in
  type and the per-type flag table (latched, LED, buzzer, device_status bit);
- the `// BEGIN GENERATED ALARM_TYPES` region of app_config.proto (enum
  AlarmEvent.Type);
- the `// BEGIN GENERATED ALARM_TYPES` region of decoder/decoder.js (sections,
  types, value codecs: the decoder's alarm output is table driven);
- decoder/alarm_types.json: the same tables for the Manager app / Hub;
- the `<!-- BEGIN GENERATED ALARM_TYPES -->` region of doc/alarms.md.

Numbering is append-only: before overwriting, the committed header is parsed and
every type id / rule code it already defines must stay the same.
"""

import argparse
import json
import re
import sys
from pathlib import Path

import yaml
from west import log
from west.commands import WestCommand


REGION = "GENERATED ALARM_TYPES"
BEGIN = f"BEGIN {REGION}"
END = f"END {REGION}"

TOP_KEYS = {"version", "sections", "types", "value_codecs"}
SECTION_KEYS = {"rule", "json"}
TYPE_KEYS = {"id", "name", "section", "code", "latched", "led", "buzzer", "immediate", "status_bit",
             "status_hold_s", "value", "config", "since", "label", "retired"}
CODEC_KINDS = {"channel", "channel_mask", "sensor_type", "bitfield"}
NAME_RE = re.compile(r"^[a-z][a-z0-9_]*$")
# device_status bits owned by alarms (app_cmd.h: 0-7 alarms, 18+ free).
STATUS_BITS = set(range(4, 8)) | set(range(18, 32))


def validate(reg):
    """Return a list of error strings (empty = valid)."""
    err = []
    for k in set(reg) - TOP_KEYS:
        err.append(f"unknown top-level key '{k}'")
    for k in TOP_KEYS:
        if k not in reg:
            err.append(f"missing top-level key '{k}'")
    if err:
        return err

    secs = reg["sections"]
    if "user" not in secs:
        err.append("section 'user' is required")
    spans = []
    for name, s in secs.items():
        where = f"section '{name}'"
        for k in set(s) - SECTION_KEYS:
            err.append(f"{where}: unknown key '{k}'")
        r = s.get("rule")
        if (not isinstance(r, list) or len(r) != 2 or not all(isinstance(v, int) for v in r)
                or not 0 <= r[0] <= r[1] <= 0xF9):
            # 0xFA..0xFF: alarm log internal records (app_eventlog.c EV_RULE_*)
            err.append(f"{where}: rule must be [first, last] within 0x00..0xF9")
            continue
        for o, (a, b) in spans:
            if r[0] <= b and a <= r[1]:
                err.append(f"{where}: rule range overlaps section '{o}'")
        spans.append((name, r))
        if not isinstance(s.get("json"), str):
            err.append(f"{where}: json must be a string")

    codecs = reg["value_codecs"]
    for name, c in codecs.items():
        if c.get("kind") not in CODEC_KINDS:
            err.append(f"codec '{name}': kind must be one of {sorted(CODEC_KINDS)}")
        if c.get("kind") == "bitfield":
            for f, spec in (c.get("fields") or {}).items():
                if (not isinstance(spec, list) or len(spec) not in (2, 3)
                        or not 0 <= spec[0] <= spec[1] <= 31):
                    err.append(f"codec '{name}': field '{f}' must be [first, last, map?]")

    ids, names, rules, bits = set(), set(), set(), set()
    for t in reg["types"]:
        tname = t.get("name", "?")
        where = f"type '{tname}'"
        for k in set(t) - TYPE_KEYS:
            err.append(f"{where}: unknown key '{k}'")
        tid = t.get("id")
        if not isinstance(tid, int) or not 1 <= tid <= 127:
            err.append(f"{where}: id must be 1..127 (0 = none)")
        elif tid in ids:
            err.append(f"{where}: duplicate id {tid}")
        ids.add(tid)
        if not NAME_RE.match(tname):
            err.append(f"{where}: bad name")
        elif tname in names:
            err.append(f"{where}: duplicate name")
        names.add(tname)
        sec = t.get("section")
        if sec not in secs:
            err.append(f"{where}: unknown section '{sec}'")
            continue
        if sec == "user":
            if "code" in t:
                err.append(f"{where}: a user type has no rule code (rule = rule index)")
        else:
            code = t.get("code")
            lo, hi = secs[sec]["rule"]
            if not isinstance(code, int) or not 0 <= code <= hi - lo:
                err.append(f"{where}: code must be 0..{hi - lo} in section '{sec}'")
            elif lo + code >= 0x7F:
                # raw event format: 7-bit rule, 0x7F = "a rule above 0x7E"
                err.append(f"{where}: rule {lo + code:#x} does not fit the raw format (< 0x7F)")
            elif lo + code in rules:
                err.append(f"{where}: duplicate rule code {sec}+{code}")
            else:
                rules.add(lo + code)
        if t.get("value") is not None and t["value"] not in codecs:
            err.append(f"{where}: unknown value codec '{t['value']}'")
        sb = t.get("status_bit")
        if sb is not None:
            if sb not in STATUS_BITS:
                err.append(f"{where}: status_bit must be an alarm bit (4..7, 18..31)")
            elif sb in bits:
                err.append(f"{where}: duplicate status_bit {sb}")
            bits.add(sb)
        if t.get("status_hold_s") is not None and (t.get("latched", True) or sb is None):
            err.append(f"{where}: status_hold_s is for a one-shot type with a status_bit")
        if t["id"] >= 32 and t.get("immediate"):
            err.append(f"{where}: immediate needs id < 32")
        if t.get("buzzer") and not t.get("led"):
            err.append(f"{where}: buzzer needs led")
        if sec == "user" and (t.get("led") or t.get("buzzer") or sb is not None):
            err.append(f"{where}: user types take LED / buzzer / status from the rule engine")
    return err


def c_ident(name):
    return name.upper().replace("-", "_")


def build_model(reg):
    secs = []
    for name, s in reg["sections"].items():
        secs.append({"name": name, "first": s["rule"][0], "last": s["rule"][1],
                     "json": s["json"]})
    types = []
    for t in sorted(reg["types"], key=lambda t: t["id"]):
        sec = reg["sections"][t["section"]]
        rule = sec["rule"][0] + t["code"] if "code" in t else None
        types.append({
            "id": t["id"],
            "name": t["name"],
            "ident": c_ident(t["name"]),
            "section": t["section"],
            "rule": rule,
            "latched": bool(t.get("latched", True)),
            "led": bool(t.get("led")),
            "buzzer": bool(t.get("buzzer")),
            "immediate": bool(t.get("immediate")),
            "status_bit": t.get("status_bit"),
            "status_hold_s": t.get("status_hold_s", 0),
            "value": t.get("value"),
            "config": t.get("config"),
            "since": t.get("since", ""),
            "label": t.get("label", ""),
            "retired": bool(t.get("retired")),
        })
    return {"version": reg["version"], "sections": secs, "types": types,
            "codecs": reg["value_codecs"]}


def render_header(m):
    out = [
        "/*",
        " * Copyright (c) 2026 HARDWARIO a.s.",
        " *",
        " * SPDX-License-Identifier: Apache-2.0",
        " */",
        "",
        "/* GENERATED by `west alarmgen` from app_alarm_types.yaml (#601) - do not edit. */",
        "",
        "#ifndef APP_ALARM_TYPES_H_",
        "#define APP_ALARM_TYPES_H_",
        "",
        "#include <stdbool.h>",
        "#include <stdint.h>",
        "",
        "/* AlarmEvent.Type: what fired. */",
        "enum app_alarm_type {",
        "\tAPP_ALARM_TYPE_NONE = 0,",
    ]
    for t in m["types"]:
        out.append(f"\tAPP_ALARM_TYPE_{t['ident']} = {t['id']},")
    out += ["};", "", "#define APP_ALARM_TYPE_COUNT "
            f"{max(t['id'] for t in m['types']) + 1}", "",
            "/* Rule sections: who raised an alarm, by wire `rule` range. */"]
    for s in m["sections"]:
        out.append(f"#define APP_ALARM_SECTION_{c_ident(s['name'])}_FIRST 0x{s['first']:02X}")
        out.append(f"#define APP_ALARM_SECTION_{c_ident(s['name'])}_LAST  0x{s['last']:02X}")
    out += ["", "/* Wire rule of each built-in type (section first + code). */"]
    for t in m["types"]:
        if t["rule"] is not None:
            out.append(f"#define APP_ALARM_RULE_{t['ident']} 0x{t['rule']:02X}")
    out += [
        "",
        "#define APP_ALARM_F_LATCHED (1u << 0) /* activate / deactivate pair */",
        "#define APP_ALARM_F_LED     (1u << 1) /* drives the red LED */",
        "#define APP_ALARM_F_BUZZER  (1u << 2) /* plays the alarm melody */",
        "#define APP_ALARM_F_VALUE   (1u << 3) /* AlarmEvent.value carries a codec */",
        "",
        "#define APP_ALARM_NO_STATUS_BIT 0xFF",
        "",
        "struct app_alarm_type_desc {",
        "\tuint8_t rule;          /* wire rule (built-in types), 0 for user types */",
        "\tuint8_t flags;         /* APP_ALARM_F_* */",
        "\tuint8_t status_bit;    /* device_status bit or APP_ALARM_NO_STATUS_BIT */",
        "\tuint8_t status_hold_s; /* one-shot: seconds the status bit stays set */",
        "};",
        "",
        "/* Initializer of a `struct app_alarm_type_desc [APP_ALARM_TYPE_COUNT]` table. */",
        "#define APP_ALARM_TYPE_DESC_INIT \\",
        "\t{ \\",
    ]
    for t in m["types"]:
        flags = [f for f, on in (("APP_ALARM_F_LATCHED", t["latched"]),
                                 ("APP_ALARM_F_LED", t["led"]),
                                 ("APP_ALARM_F_BUZZER", t["buzzer"]),
                                 ("APP_ALARM_F_VALUE", t["value"] is not None)) if on]
        sb = t["status_bit"] if t["status_bit"] is not None else "APP_ALARM_NO_STATUS_BIT"
        rule = f"0x{t['rule']:02X}" if t["rule"] is not None else "0"
        out.append(f"\t\t[APP_ALARM_TYPE_{t['ident']}] = {{{rule}, {' | '.join(flags) or '0'}, "
                   f"{sb}, {t['status_hold_s']}}}, \\")
    imm = " | ".join(f"(1u << APP_ALARM_TYPE_{t['ident']})" for t in m["types"] if t["immediate"])
    out += ["\t}", "",
            "/* Types the alarm log uploads at once, whatever alarm_send_count says. */",
            f"#define APP_ALARM_IMMEDIATE_TYPES ({imm or '0u'})", "",
            "static inline bool app_alarm_type_immediate(uint8_t type)",
            "{",
            "\treturn type < 32 && ((APP_ALARM_IMMEDIATE_TYPES >> type) & 1u) != 0;",
            "}", "", "#endif /* APP_ALARM_TYPES_H_ */", ""]
    return "\n".join(out)


def render_proto(m):
    lines = ["    enum Type {", "        TYPE_NONE = 0;"]
    for t in m["types"]:
        lines.append(f"        TYPE_{t['ident']} = {t['id']};")
    lines.append("    }")
    return "\n".join(lines)


def registry_json(m):
    """The registry as plain data (decoder tables, alarm_types.json)."""
    return {
        "version": m["version"],
        "sections": [{"name": s["name"], "rule": [s["first"], s["last"]], "json": s["json"]}
                     for s in m["sections"]],
        "types": [{k: t[k] for k in ("id", "name", "section", "rule", "latched", "led",
                                     "buzzer", "immediate", "status_bit", "value", "since",
                                     "label")}
                  for t in m["types"] if not t["retired"]],
        "value_codecs": m["codecs"],
    }


def _codecs_js(codecs):
    out = {}
    for name, c in codecs.items():
        d = {"k": c["kind"]}
        if c.get("json"):
            d["j"] = c["json"]
        if c["kind"] == "bitfield":
            d["f"] = [[f, spec[0], spec[1], {str(k): v for k, v in spec[2].items()}
                       if len(spec) > 2 else None] for f, spec in c["fields"].items()]
        out[name] = d
    return out


def render_decoder(m):
    secs = [[s["first"], s["last"], s["json"]] for s in m["sections"]]
    types = {str(t["id"]): [t["name"], t["value"]] for t in m["types"]}
    rules = {str(t["rule"]): t["id"] for t in m["types"] if t["rule"] is not None}
    dump = lambda v: json.dumps(v, separators=(",", ":"))  # noqa: E731
    return "\n".join([
        "// Alarm type registry, generated by `west alarmgen` from app_alarm_types.yaml (#601).",
        f"var _ALARM_SECTIONS = {dump(secs)};",
        f"var _ALARM_TYPES = {dump(types)};",
        f"var _ALARM_RULE_TYPES = {dump(rules)};",
        f"var _ALARM_CODECS = {dump(_codecs_js(m['codecs']))};",
    ])


def render_doc(m):
    out = ["| Type (`type`) | id | `rule` | Wire rule | Latched | LED / buzzer | "
           "`device_status` bit | Value | Since | Description |",
           "|---|---|---|---|---|---|---|---|---|---|"]
    secs = {s["name"]: s for s in m["sections"]}
    for t in m["types"]:
        if t["retired"]:
            continue
        s = secs[t["section"]]
        wire = f"0x{t['rule']:02X}" if t["rule"] is not None else "0..63 (rule index)"
        ind = ("LED + buzzer" if t["buzzer"] else "LED" if t["led"]
               else "rule" if t["section"] == "user" else "-")
        sb = str(t["status_bit"]) if t["status_bit"] is not None else "-"
        if t["status_hold_s"]:
            sb += f" ({t['status_hold_s']} s)"
        cfg = f" (`{t['config']}`)" if t["config"] else ""
        out.append(f"| `{t['name']}` | {t['id']} | `{s['json']}` | {wire} | "
                   f"{'yes' if t['latched'] else 'one-shot'} | {ind} | {sb} | "
                   f"{t['value'] or '-'} | {t['since']} | {t['label']}{cfg} |")
    return "\n".join(out)


def parse_committed_ids(header_text):
    return {m.group(1): int(m.group(2), 0) for m in re.finditer(
        r"^\s*(?:#define\s+)?(APP_ALARM_(?:TYPE|RULE)_[A-Z0-9_]+)(?: = |\s+)(0x[0-9A-F]+|\d+),?$",
        header_text, re.M) if not m.group(1).endswith("_COUNT")}


def guard_no_renumber(new_header, committed_header):
    old = parse_committed_ids(committed_header)
    new = parse_committed_ids(new_header)
    err = []
    for sym, num in sorted(old.items()):
        if sym not in new:
            err.append(f"{sym} (= {num}) removed — mark the type `retired: true` instead")
        elif new[sym] != num:
            err.append(f"{sym} renumbered {num} -> {new[sym]} (numbering is append-only)")
    return err


def _clang_format(text, name, root):
    """`text` formatted like the rest of app/src (CI checks it); unchanged when
    clang-format is not installed."""
    import shutil
    import subprocess

    exe = shutil.which("clang-format")
    if not exe:
        log.wrn("clang-format not found in PATH; generated C left unformatted")
        return text
    return subprocess.run([exe, f"--assume-filename={root / name}"], input=text, text=True,
                          check=True, capture_output=True).stdout


def render_all(reg, src_dir=None):
    m = build_model(reg)
    header = render_header(m)
    if src_dir is not None:
        header = _clang_format(header, "app_alarm_types.h", src_dir)
    return {
        "header": header,
        "proto": render_proto(m),
        "decoder": render_decoder(m),
        "json": json.dumps(registry_json(m), indent=2) + "\n",
        "doc": render_doc(m),
    }


def paths(yaml_path):
    src = yaml_path.parent
    app = src.parent
    return {
        "header": src / "app_alarm_types.h",
        "proto": src / "app_config.proto",
        "decoder": app / "decoder" / "decoder.js",
        "json": app / "decoder" / "alarm_types.json",
        "doc": app.parent / "doc" / "alarms.md",
    }


def apply(out, p):
    """{path: new text} for every generated output."""
    return {
        p["header"]: out["header"],
        p["json"]: out["json"],
        p["proto"]: _rewrite(p["proto"].read_text(), out["proto"], "// ", "", str(p["proto"])),
        p["decoder"]: _rewrite(p["decoder"].read_text(), out["decoder"], "// ", "",
                               str(p["decoder"])),
        p["doc"]: _rewrite(p["doc"].read_text(), out["doc"], "<!-- ", " -->", str(p["doc"])),
    }


def _rewrite(text, body, pre, post, where):
    """Replace the lines between the `<indent><pre>BEGIN ...<post>` and
    `<indent><pre>END ...<post>` marker lines, keeping the markers as they are."""
    b, e = f"{pre}{BEGIN}{post}", f"{pre}{END}{post}"
    m = re.search(rf"^([ \t]*{re.escape(b)}\n).*?^([ \t]*{re.escape(e)})$", text, re.M | re.S)
    if not m:
        log.die(f"{where} is missing the '{b}' / '{e}' markers")
    return text[:m.start()] + m.group(1) + body + "\n" + m.group(2) + text[m.end():]


class Alarmgen(WestCommand):
    def __init__(self):
        super().__init__(
            "alarmgen",
            "generate the alarm type registry from app_alarm_types.yaml",
            __doc__,
            accepts_unknown_args=False,
            requires_workspace=False,
        )

    def do_add_parser(self, parser_adder):
        parser = parser_adder.add_parser(
            self.name, help=self.help, description=self.description,
            formatter_class=argparse.RawDescriptionHelpFormatter)
        parser.add_argument("yaml_file", type=Path, help="path to app_alarm_types.yaml")
        parser.add_argument("--check", action="store_true",
                            help="fail when a generated file is out of date, write nothing")
        return parser

    def do_run(self, args, unknown_args):
        sys.exit(run(args.yaml_file.resolve(), args.check))


def run(yaml_path, check=False):
    reg = yaml.safe_load(yaml_path.read_text())
    errors = validate(reg)
    if errors:
        for e in errors:
            log.err(e)
        log.die(f"{yaml_path.name}: {len(errors)} error(s)")
    p = paths(yaml_path)
    out = render_all(reg, yaml_path.parent)
    if p["header"].exists():
        errors = guard_no_renumber(out["header"], p["header"].read_text())
        if errors:
            for e in errors:
                log.err(e)
            log.die("alarm type numbering changed")
    stale = 0
    for path, text in apply(out, p).items():
        if path.exists() and path.read_text() == text:
            continue
        if check:
            log.err(f"{path} is out of date: run `west alarmgen {yaml_path}`")
            stale += 1
        else:
            path.write_text(text)
            log.inf(f"Generated: {path}")
    return 1 if stale else 0
