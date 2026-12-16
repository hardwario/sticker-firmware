#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: Apache-2.0
#
"""Drive one simulated STICKER for the pytest scenarios (doc/simulator.md).

Wraps smoke_test.Proc (zephyr.exe and sim_air.py as child processes) and the
sim_nfc.py phone: shell commands, downlinks built from a Command dict,
uplinks parsed from the sim_air.py log, NFC commands.
"""

import ast
import json
import re
import sys
import time
from pathlib import Path

SIM_DIR = Path(__file__).resolve().parents[2] / "scripts" / "sim"
sys.path.insert(0, str(SIM_DIR))

from smoke_test import APPKEY, DEVEUI, Proc  # noqa: E402

SECRET_KEY = "000102030405060708090a0b0c0d0e0f"
VENDOR_TOKEN = "101112131415161718191a1b1c1d1e1f"

# sim_air.py uplink lines: LoRaWAN "<deveui> FCnt N FPort P ... payload <hex>",
# P2P "p2p <deveui>: up N [C] port P <hex>"; a "decoded {...}" line follows.
RX_LRW = re.compile(r"(?P<deveui>[0-9a-f]{16}) FCnt (?P<fcnt>\d+) FPort (?P<port>\d+) .*"
                    r"payload (?P<hex>[0-9a-f]*)")
RX_P2P = re.compile(r"p2p (?P<deveui>[0-9a-f]{16}): up (?P<fcnt>\d+) (?:C )?port (?P<port>\d+) "
                    r"(?P<hex>[0-9a-f]*)")

_PB = None


def pb():
    """app_config_pb2, compiled from app/src/app_config.proto once."""
    global _PB
    if _PB is None:
        from sim_nfc import load_proto

        _PB = load_proto()
    return _PB


def encode_command(cmd: dict) -> bytes:
    from google.protobuf import json_format

    msg = pb().Command()
    json_format.ParseDict(cmd, msg)
    return msg.SerializeToString()


def decode_response(payload: bytes):
    """Version byte + Response (fPort 85 / P2P port 85 / NFC) as a dict, or None."""
    from google.protobuf import json_format

    if not payload or payload[0] != 0x01:
        return None
    resp = pb().Response()
    try:
        resp.ParseFromString(payload[1:])
    except Exception:  # noqa: BLE001 - not a Response
        return None
    return json_format.MessageToDict(resp, preserving_proto_field_name=True)


class Sim:
    def __init__(self, exe: str, log_dir: Path, name: str):
        self.exe = str(Path(exe).resolve())
        self.log_dir = log_dir / name
        self.log_dir.mkdir(parents=True, exist_ok=True)
        self.flash = self.log_dir / "flash.bin"
        self.flash.unlink(missing_ok=True)
        self.sim = None
        self.air = None
        self.phone = None

    # --- lifecycle ---------------------------------------------------------

    def start(self, radio_mode: str = "", extra: tuple = (), boot_timeout: float = 30):
        self.air = Proc("air", [sys.executable, "-u", str(SIM_DIR / "sim_air.py"),
                                "--appkey", APPKEY], self.log_dir)
        time.sleep(0.5)
        self.sim = Proc("sim", [self.exe, f"--flash={self.flash}"], self.log_dir)
        self.sim.expect(r"main: Alive", boot_timeout)
        if radio_mode:
            self.configure((f"config radio-deveui {DEVEUI}", f"config radio-appkey {APPKEY}",
                            f"config secret-key {SECRET_KEY}",
                            f"config vendor-token {VENDOR_TOKEN}",
                            f"config radio-mode {radio_mode}") + tuple(extra))
        return self

    def configure(self, commands, timeout: float = 30):
        """Shell commands, then `settings save` and wait for the reboot."""
        for c in commands:
            self.sim.send(c)
        at = self.sim.mark()
        self.sim.send("settings save")
        self.sim.expect(r"main: Alive", timeout, at)

    def stop(self):
        for p in (self.sim, self.air):
            if p is not None:
                p.stop()

    # --- shell / logs ------------------------------------------------------

    def shell(self, command: str, settle: float = 1.0, timeout: float = 10) -> str:
        at = self.sim.mark()
        self.sim.send(command)
        last, n = time.monotonic(), self.sim.mark()
        deadline = time.monotonic() + timeout
        while time.monotonic() - last < settle and time.monotonic() < deadline:
            time.sleep(0.1)
            if self.sim.mark() != n:
                last, n = time.monotonic(), self.sim.mark()
        return "\n".join(self.sim.lines[at:])

    def clock(self) -> int | None:
        """RTC as unix seconds (`clock get`), None when unset."""
        m = re.search(r"unix=(\d+) ", self.shell("clock get"))
        return int(m[1]) if m else None

    # --- radio -------------------------------------------------------------

    def downlink(self, cmd: dict | None = None, hex_payload: str = "", port: int = 85,
                 send_now: bool = True) -> int:
        """Queue a downlink; returns the air log mark to wait from. send_now
        triggers an uplink (`send`) so the downlink goes out at once."""
        if cmd is not None:
            hex_payload = encode_command(cmd).hex()
        at = self.air.mark()
        self.air.send(f"down * {port} {hex_payload}")
        if send_now:
            self.sim.send("send")
        return at

    def _uplink_at(self, i: int):
        line = self.air.lines[i]
        m, transport = RX_LRW.search(line), "lorawan"
        if not m:
            m, transport = RX_P2P.search(line), "p2p"
        if not m:
            return None
        up = {"transport": transport, "port": int(m["port"]), "fcnt": int(m["fcnt"]),
              "payload": bytes.fromhex(m["hex"])}
        for nxt in self.air.lines[i + 1:i + 4]:
            d = re.search(r"decoded:? (\{.*\})\s*$", nxt)
            if d:
                try:
                    up["decoded"] = json.loads(d[1])
                except json.JSONDecodeError:
                    # P2P hub prints a Python dict repr with the data nested
                    up["decoded"] = ast.literal_eval(d[1]).get("data", {})
                break
        if up["port"] == 85:
            up["response"] = decode_response(up["payload"])
        return up

    def wait_uplink(self, port: int | None = None, seq: int | None = None,
                    timeout: float = 180, since: int | None = None) -> dict:
        """Next uplink on `port`, or the fPort 85 answer carrying `seq`."""
        i = self.air.mark() if since is None else since
        deadline = time.monotonic() + timeout
        while True:
            while i < len(self.air.lines):
                up = self._uplink_at(i)
                i += 1
                if up is None:
                    continue
                if port is not None and up["port"] != port:
                    continue
                if seq is not None and (up["port"] != 85 or not up["response"]
                                        or int(up["response"].get("seq", 0)) != seq):
                    continue
                time.sleep(0.3)  # let the decoded line land
                return self._uplink_at(i - 1)
            if time.monotonic() > deadline:
                raise TimeoutError(f"no uplink port={port} seq={seq} in {timeout} s")
            time.sleep(0.2)

    def command(self, cmd: dict, timeout: float = 240) -> dict:
        """Downlink a Command and return the decoded Response answering its seq."""
        at = self.downlink(cmd)
        return self.wait_uplink(seq=cmd["seq"], timeout=timeout, since=at)["response"]

    # --- NFC ---------------------------------------------------------------

    def nfc(self, cmd: dict, channel: str = "owner") -> list[dict]:
        from google.protobuf import json_format

        from sim_nfc import Phone

        if self.phone is None:
            self.phone = Phone("127.0.0.1:47801", bytes.fromhex(SECRET_KEY),
                               bytes.fromhex(VENDOR_TOKEN), 5.0)
        if channel == "plain":
            resps = [self.phone.plain(cmd)]
        else:
            resps = self.phone.secure_all_pages(cmd, vendor=channel == "vendor")
        return [json_format.MessageToDict(r, preserving_proto_field_name=True) for r in resps]
