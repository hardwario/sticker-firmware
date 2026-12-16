#!/usr/bin/env python3
#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""MCP server for the STICKER simulator (doc/simulator.md).

Lets an MCP client (Claude Code, an IDE agent, ...) drive a simulated STICKER
interactively: start/stop the simulator and its air peer (sim_air.py), run
shell commands, send LoRaWAN / P2P downlinks, wait for uplinks, talk NFC
(sim_nfc.py) and read the logs. It wraps the same building blocks as
smoke_test.py; nothing here is needed by the firmware or the CI.

Register it with Claude Code (stdio transport):

  claude mcp add sticker-sim -- python scripts/sim/sim_mcp.py \\
      --exe app/build-sim/zephyr/zephyr.exe

Needs `pip install mcp` on top of scripts/sim/requirements.txt.
"""

import argparse
import json
import re
import sys
import tempfile
import time
from pathlib import Path

from mcp.server.fastmcp import FastMCP

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from smoke_test import APPKEY, DEVEUI, Proc  # noqa: E402

SECRET_KEY = "000102030405060708090a0b0c0d0e0f"
VENDOR_TOKEN = "101112131415161718191a1b1c1d1e1f"

mcp = FastMCP("sticker-sim")

ARGS = None
STATE = {"sim": None, "air": None, "log_dir": None, "flash": None, "phone": None, "pb": None}

# sim_air.py uplink lines: LoRaWAN "<deveui> FCnt N FPort P ... payload <hex>",
# P2P "p2p <deveui>: up N [C] port P <hex>"; both followed by "decoded {...}".
RX_LRW = re.compile(r"(?P<deveui>[0-9a-f]{16}) FCnt (?P<fcnt>\d+) FPort (?P<port>\d+) .*"
                    r"payload (?P<hex>[0-9a-f]*)")
RX_P2P = re.compile(r"p2p (?P<deveui>[0-9a-f]{16}): up (?P<fcnt>\d+) (?:C )?port (?P<port>\d+) "
                    r"(?P<hex>[0-9a-f]*)")


def _proc(name):
    p = STATE[name]
    if p is None or p.proc.poll() is not None:
        raise RuntimeError(f"{name} is not running; call sim_start first")
    return p


def _pb():
    if STATE["pb"] is None:
        from sim_nfc import load_proto

        STATE["pb"] = load_proto()
    return STATE["pb"]


def _decode_response(hex_payload):
    """fPort 85 / P2P port 85 answer: version byte + Response, as a dict."""
    from google.protobuf import json_format

    raw = bytes.fromhex(hex_payload)
    if not raw or raw[0] != 0x01:
        return None
    resp = _pb().Response()
    try:
        resp.ParseFromString(raw[1:])
    except Exception:  # noqa: BLE001 - not a Response, leave it to the decoder line
        return None
    return json_format.MessageToDict(resp, preserving_proto_field_name=True)


def _uplink_at(air, i):
    """Parse an uplink line at index i (and its decoded line), or None."""
    line = air.lines[i]
    m = RX_LRW.search(line)
    transport = "lorawan"
    if not m:
        m, transport = RX_P2P.search(line), "p2p"
    if not m:
        return None
    up = {"transport": transport,
          "deveui": m["deveui"], "fcnt": int(m["fcnt"]), "port": int(m["port"]),
          "payload": m["hex"], "line": line.strip()}
    for nxt in air.lines[i + 1:i + 4]:
        d = re.search(r"decoded (\{.*\})\s*$", nxt)
        if d:
            try:
                up["decoded"] = json.loads(d[1])
            except json.JSONDecodeError:
                up["decoded_raw"] = d[1]
            break
    if up["port"] == 85 and "decoded" not in up:
        r = _decode_response(up["payload"])
        if r is not None:
            up["response"] = r
    return up


@mcp.tool()
def sim_start(fresh: bool = True, air: bool = True, provision: str = "",
              boot_timeout_s: float = 30) -> str:
    """Start the simulated STICKER (and the sim_air.py LoRaWAN server / P2P hub).

    fresh: start from an empty flash file (factory-fresh device).
    air: also start sim_air.py (AppKey 000102...0f for any DevEUI).
    provision: "lorawan" or "p2p" sets DevEUI 5876070000000001, the AppKey, the
      NFC secret_key / vendor_token (the nfc tool's defaults) and radio-mode,
      then `settings save` (reboots) - the device joins on its own.
    """
    sim_stop()
    log_dir = Path(ARGS.log_dir or tempfile.mkdtemp(prefix="sim_mcp_"))
    log_dir.mkdir(parents=True, exist_ok=True)
    flash = log_dir / "flash.bin"
    if fresh:
        flash.unlink(missing_ok=True)
    STATE.update(log_dir=log_dir, flash=flash)
    if air:
        STATE["air"] = Proc("air", [sys.executable, "-u", str(HERE / "sim_air.py"),
                                    "--appkey", APPKEY], log_dir)
        time.sleep(0.5)
    STATE["sim"] = Proc("sim", [str(Path(ARGS.exe).resolve()), f"--flash={flash}"], log_dir)
    STATE["sim"].expect(r"main: Alive", boot_timeout_s)
    if provision:
        if provision not in ("lorawan", "p2p"):
            raise ValueError("provision must be lorawan, p2p or empty")
        for c in (f"config radio-deveui {DEVEUI}", f"config radio-appkey {APPKEY}",
                  f"config secret-key {SECRET_KEY}", f"config vendor-token {VENDOR_TOKEN}",
                  f"config radio-mode {provision}", "settings save"):
            STATE["sim"].send(c)
    return f"running; DevEUI {DEVEUI}; logs in {log_dir}"


@mcp.tool()
def sim_stop() -> str:
    """Stop the simulator and the air peer (the flash file is kept)."""
    for name in ("sim", "air"):
        if STATE[name] is not None:
            STATE[name].stop()
            STATE[name] = None
    STATE["phone"] = None
    return "stopped"


@mcp.tool()
def sim_status() -> dict:
    """Which processes run, the log directory and the line counts."""
    out = {"log_dir": str(STATE["log_dir"]) if STATE["log_dir"] else None}
    for name in ("sim", "air"):
        p = STATE[name]
        out[name] = None if p is None else {
            "running": p.proc.poll() is None, "lines": len(p.lines)}
    return out


@mcp.tool()
def shell(command: str, settle_s: float = 1.5, wait_for: str = "",
          timeout_s: float = 10) -> str:
    """Run a shell command on the simulated STICKER and return its output.

    The output is everything the simulator printed after the command (log
    lines included) until settle_s seconds without output, or until a line
    matches the regex wait_for (then up to timeout_s).
    Examples: "config show", "clock get", "sim baro 950 18", "settings save".
    """
    sim = _proc("sim")
    at = sim.mark()
    sim.send(command)
    if wait_for:
        sim.expect(wait_for, timeout_s, at)
    else:
        last, n = time.monotonic(), sim.mark()
        deadline = time.monotonic() + timeout_s
        while time.monotonic() - last < settle_s and time.monotonic() < deadline:
            time.sleep(0.1)
            if sim.mark() != n:
                last, n = time.monotonic(), sim.mark()
    return "\n".join(sim.lines[at:])


@mcp.tool()
def log(source: str = "sim", lines: int = 50, grep: str = "") -> str:
    """Last lines of the simulator ("sim") or air peer ("air") log, optionally
    only those matching the regex grep."""
    p = STATE[source]
    if p is None:
        return f"{source} not started"
    rows = p.lines
    if grep:
        rx = re.compile(grep)
        rows = [r for r in rows if rx.search(r)]
    return "\n".join(rows[-lines:])


@mcp.tool()
def mark() -> dict:
    """Current line positions of both logs; pass them as since_* to wait_*."""
    return {name: (STATE[name].mark() if STATE[name] else 0) for name in ("sim", "air")}


@mcp.tool()
def wait_log(pattern: str, source: str = "sim", timeout_s: float = 60,
             since: int = -1) -> str:
    """Wait for a log line matching the regex pattern and return it.
    since: line index from mark(); -1 = only new lines."""
    p = _proc(source)
    at = p.mark() if since < 0 else since
    p.expect(pattern, timeout_s, at)
    rx = re.compile(pattern)
    return next(line for line in p.lines[at:] if rx.search(line))


@mcp.tool()
def downlink(command: str | dict = "", hex_payload: str = "", fport: int = 85,
             deveui: str = "*", confirmed: bool = False, send_now: bool = True) -> str:
    """Queue a downlink in sim_air.py; it goes out after the device's next uplink
    (LoRaWAN class A) or with the next P2P ack.

    command: a Command as a JSON object or string (app_config.proto field names), encoded here
      without the version byte, e.g. {"seq": 33, "clock_sync": {"unix_time":
      1767225600}} or {"seq": 5, "get_info": {}}.
    hex_payload: raw payload instead of command (for other fPorts or bad frames).
    send_now: run the shell `send` so an uplink carries the downlink at once
      instead of waiting for interval_report.
    """
    air = _proc("air")
    if command:
        from google.protobuf import json_format

        cmd = _pb().Command()
        json_format.ParseDict(json.loads(command) if isinstance(command, str) else command,
                              cmd)
        hex_payload = cmd.SerializeToString().hex()
    if not hex_payload:
        raise ValueError("give command or hex_payload")
    air.send(f"down {deveui} {fport} {hex_payload}{' c' if confirmed else ''}")
    if send_now:
        _proc("sim").send("send")
    return f"queued FPort {fport} {hex_payload}"


@mcp.tool()
def wait_uplink(port: int = -1, seq: int = -1, timeout_s: float = 180,
                since: int = -1) -> dict:
    """Wait for the next uplink (LoRaWAN or P2P) seen by sim_air.py.

    port: only this fPort (-1 any). seq: only an fPort 85 answer to the
      Command with this seq. since: air line index from mark(); -1 = new only.
    Returns transport, port, fcnt, payload hex and the decoded JSON
    (TTN decoder) or, for fPort 85, the decoded Response.
    """
    air = _proc("air")
    i = air.mark() if since < 0 else since
    deadline = time.monotonic() + timeout_s
    while True:
        while i < len(air.lines):
            up = _uplink_at(air, i)
            i += 1
            if up is None or (port >= 0 and up["port"] != port):
                continue
            if seq >= 0:
                r = up.get("response") or _decode_response(up["payload"]) or {}
                if up["port"] != 85 or int(r.get("seq", 0)) != seq:
                    continue
                up["response"] = r
            # The decoded line may land just after the uplink line.
            time.sleep(0.3)
            return _uplink_at(air, i - 1) | ({"response": up["response"]}
                                             if "response" in up else {})
        if time.monotonic() > deadline:
            raise TimeoutError(f"no matching uplink in {timeout_s} s")
        time.sleep(0.2)


@mcp.tool()
def nfc(command: str | dict = '{"get_basic_info": {}}', channel: str = "plain") -> list:
    """Send a Command (JSON object or JSON string) over the simulated NFC (sim_nfc.py phone) and return the
    Response(s) as JSON.

    channel: "plain" (0x03, get_basic_info etc.), "owner" (secret_key
      000102...0f) or "vendor" (vendor_token 101112...1f), as set by
      sim_start(provision=...); owner/vendor fetch every page of a paged answer.
    """
    from google.protobuf import json_format

    from sim_nfc import Phone

    _proc("sim")
    if STATE["phone"] is None:
        STATE["phone"] = Phone(f"127.0.0.1:{ARGS.nfc_port}",
                               bytes.fromhex(SECRET_KEY), bytes.fromhex(VENDOR_TOKEN), 5.0)
    phone = STATE["phone"]
    body = json.loads(command) if isinstance(command, str) else command
    if channel == "plain":
        resps = [phone.plain(body)]
    elif channel in ("owner", "vendor"):
        resps = phone.secure_all_pages(body, vendor=channel == "vendor")
    else:
        raise ValueError("channel must be plain, owner or vendor")
    return [json_format.MessageToDict(r, preserving_proto_field_name=True) for r in resps]


def main():
    global ARGS
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", default="app/build-sim/zephyr/zephyr.exe",
                    help="simulator executable")
    ap.add_argument("--log-dir", help="logs and flash.bin here (default: a temporary directory)")
    ap.add_argument("--nfc-port", type=int, default=47801, help="simulator NFC UDP port")
    ARGS = ap.parse_args()
    try:
        mcp.run()
    finally:
        sim_stop()


if __name__ == "__main__":
    main()
