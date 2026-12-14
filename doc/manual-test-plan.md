# Manual Test Plan — STICKER firmware

> Written for **v1.4.0**: the scenarios below cover the v1.4.0 feature set
> (remote control protocol, protobuf telemetry/alarms, RTC sync, history store-and-forward).
> For **v2.0.0** the per-feature HIL procedures and results are in each section of
> [`version 2.0.md`](<version 2.0.md>); where they differ (NFC mailbox, alarm table, P2P),
> those win over the scenarios here.

A canonical, versioned checklist of manual / hardware test scenarios for release
verification. Each task carries a ready-to-use **prompt for Claude**: copy it into a
Claude Code session that has the sticker attached over `rttt` and access to TTN
(TTS MCP) and ChirpStack, and Claude will drive the scenario autonomously and report
pass/fail. The tester only watches.

> Agent-driven automated/HIL execution of these scenarios (bench intake, tooling, coverage
> matrix, adversarial & power extensions): see [`automated-test-playbook.md`](automated-test-playbook.md).

---

## How to use

1. Flash a **debug build** (RTT log + shell) onto the device — see `CLAUDE.md` build variants.
2. Attach the device over `rttt`. The repo ships `.rttt.yaml` (`STM32WLE5CC` @ `0x20000800`),
   so a bare `rttt` connects. Keep `rttt` running in your own terminal — it is reliable only
   in the user's TTY.
3. For each task: copy the **Prompt for Claude** block into a Claude session, let Claude run
   the scenario, then tick the checkbox based on Claude's verdict.
4. Record the firmware version under test and the date at the top of your run.

## Prerequisites & setup

- **Build**: debug variant. Some shell commands used below (`ats cmd lrw <hex>`,
  `ats cmd nfc <hex>`) exist only when `CONFIG_APP_CMD_DEBUG_SHELL=y` (debug builds).
- **RTT shell**: available commands are `ats`, `config`, `clock`, `history`, `settings`,
  `join`, `send`. `ats device info` prints local device info too (see G4), but GetInfo over
  the downlink command (fPort 85) is the cross-check that matters for a real join/network path.
- **Networks**: the device must be provisioned on **both** TTN and ChirpStack. Claude sends
  downlinks / reads uplinks through the TTS MCP tools (`send_downlink`, `send_downlink_json`,
  `get_uplinks`, `get_device`, …) for TTN, and through the ChirpStack API for ChirpStack.
- **Safety rules**: never `pkill -9 JLink`; `rttt --reset` is broken (reboot via shell/downlink
  instead); flash without `--erase` to preserve NVS keys/config unless a clean state is required.
- **RTT shell timing gotchas**: (1) `ats sensors sample` with a 1-Wire machine probe attached can
  take well over 15–20 s (multiple sequential 1-Wire/I²C reads) — the RTT tooling may return an
  empty result before the real output lands even with a generous timeout; prefer `ats cmd lrw
  08032200` (local `GetInfo`) when only battery/alarm/status fields are needed, since it responds
  fast. (2) Commands that persist to NVS or reboot (`reboot`, `settings save`,
  `device_reset`/`factory_reset`/`vendor_reset`, `w1 enroll`) are **deferred actions** when
  injected via `ats cmd lrw <hex>` / `ats cmd nfc <hex>` — the debug-shell injection path
  deliberately does not execute them (only real transport-delivered commands do), so use the
  native shell command (`settings save`, etc.) or a real downlink to actually exercise the
  persist/reboot behavior; the local injection path is for protocol/response-shape checks only.
- **History backend**: check `history info`'s `backend:` field before planning any multi-step
  history scenario (H6/H8/H9/K5/K5b/C1-style checks) — a **RAM** backend means any `settings
  save`-triggered reboot wipes accumulated records, so sequence config changes that need a reboot
  *before* starting to accumulate records, not in the middle.

### fPort map (quick reference)

| fPort | Direction | Payload |
|-------|-----------|---------|
| 2  | uplink   | Periodic / event Telemetry (protobuf) |
| 3  | uplink   | AlarmReport (protobuf, rate-limited) |
| 10 | uplink   | Calibration data (24 B, fixed ABP keys) |
| 85 | both     | Command / Response (protobuf), history replay |

### Ready-to-use hex downlinks (fPort 85)

From `doc/version 1.4.md` §1 — paste straight into a downlink or `ats cmd lrw <hex>`. The leading
byte is the `seq` and is echoed in the reply.

| Command | Hex |
|---|---|
| `get_info` | `08032200` |
| `settings_save` | `08043200` |
| `clock_sync` | `08056200` |
| `force_send` | `08064a00` |
| `sample` | `0805aa0100` |
| `get_settings` (boot settings-info on request) | `0807fa0100` |
| `reboot` | `08083a00` |
| `reset_counters` (hall-left + input-a) | `0807520408011801` |
| `set_param`: ADR on, `interval_report`=120 s, `alarm_0`=onboard temp 5–30 °C (hyst 1) | `0801121d0a022001120218782a131a1100000100000000a0400000f0410000803f` |
| `lrw_reset` | `0801820100` |
| `lrw_join` | `08018a0100` |

### Legend

- **Goal** — what the task verifies.
- **Observable** — the concrete signal a tester (and Claude) looks for.
- **Prompt for Claude** — paste verbatim.

---

## General

### G1 — Firmware version & build type

**Goal:** Boot reports the correct version and build type.
**Observable:** RTT boot line `Firmware version: X.Y.Z (MAIN, release)` and `Build time: ...`.

**Prompt for Claude:**
> Over the `rttt` RTT shell, reboot the sticker (`ats radio reset`, or power-cycle if you can't),
> then read the boot log. Confirm a line matching `Firmware version: <major>.<minor>.<patch>
> (<build_type>, <release|debug>)` appears, followed by `Build time:`. Report the exact version
> string and whether the build type and debug/release flag are what we expect for this build.

- [ ] Pass

### G2 — Boot LED carousel

**Goal:** Visual boot indicator runs.
**Observable:** Red (≈0.5 s) → Yellow (≈0.5 s) → Green (≈1.5 s), 3 s total, starting ~0.7 s
after reset. The init chain runs meanwhile, and the first heartbeat follows only after the green.

**Prompt for Claude:**
> Trigger a reboot over the RTT shell (`ats radio reset`). I (the tester) will watch the LEDs.
> Tell me exactly what sequence to expect (colors, order, approximate timing) and at what point
> in the boot log it starts, so I can confirm the carousel visually. Collect the boot log to
> correlate timing.

- [x] Pass — #467, 2026-09-28 (release + debug)

> **HW-verified 2026-09-28** (#467, `ffd1002`):
> - the full carousel plays at boot, and the first heartbeat follows it (visual, release + debug);
> - boot log (debug P2P bench, SN 2162190413): no `app_led` WRN / ERR, NFC ready at 1.236 s;
>   the init chain no longer waits for the carousel.

### G3 — Shell reachable over RTT

**Goal:** Interactive shell works over RTT.
**Observable:** `help` lists `ats`, `config`, `clock`, `history`, `settings`, `join`, `send`.

**Prompt for Claude:**
> Connect to the RTT shell and run `help`. Confirm the root commands `ats`, `config`, `clock`,
> `history`, `settings`, `join`, `send` are all present. Then run `ats` with no args and confirm
> the `led`, `sensors`, `radio` (and in debug builds `cmd`) subcommands are listed. Report anything
> missing.

- [ ] Pass

### G4 — GetInfo command (device info)

**Goal:** Device answers GetInfo with version, serial, uptime, clock, build type, battery.
**Observable:** `Response.Info` on fPort 85 with `fw_major/minor/patch`, `build_type`,
`serial_number`, `uptime_s`, `unix_time`, `debug`, `battery` (mV).

**Prompt for Claude:**
> Send a GetInfo command to the joined device. In a debug build you may inject it locally with
> `ats cmd lrw <hex>` over the RTT shell (the device queues the Response on fPort 85), or send it
> as a real downlink via the TTS MCP `send_downlink` on fPort 85. Then read the fPort 85 uplink
> via `get_uplinks` and decode the `Response.Info`. Confirm `fw_*` matches the boot version,
> `serial_number` is non-zero, `uptime_s` is plausible, `build_type`/`debug` are correct, and
> `battery` is a plausible supply voltage in mV (e.g. ~3000 on a 3 V bench supply). `ats device
> info` prints the same `Battery:` line locally.

- [ ] Pass

### G4b — Sample command (fresh reading on demand)

**Goal:** `sample` takes a fresh reading, sends it as fPort-2 telemetry **and** (over NFC) returns
the readings synchronously; over LoRaWAN it emits no fPort-85 body.
**Observable:** NFC → `Response.sample` (a `Telemetry`) with the current readings. LoRaWAN → a
fPort-2 `Telemetry` frame and **no** fPort-85 response.

**Prompt for Claude:**
> In a debug build, inject `ats cmd nfc 0805aa0100` over the RTT shell and confirm the printed
> `RESP` decodes to `Response.sample` (`Telemetry`) whose values match `ats sensors sample`.
> Then inject `ats cmd lrw 0805aa0100`: confirm the `RESP` body is **empty** (no fPort-85 reply)
> and a fPort-2 telemetry frame is sent (when joined). Note: with `cap-w1-sensors` /
> `cap-accelerometer` enabled but no hardware attached, `app_sensor_sample()` is slow — disable
> those caps for a quick bench check.

- [ ] Pass

### G5 — Reboot command

**Goal:** Remote reboot works and is acknowledged.
**Observable:** `Response.Ack` on fPort 85, then the boot log repeats (`Firmware version: ...`).

**Prompt for Claude:**
> Send a Reboot command as a real downlink on fPort 85 (TTS MCP `send_downlink`). While watching
> the RTT log, confirm the device sends a `Response.Ack`, then reboots — i.e. the `Firmware
> version:` boot line reappears. Report the time between the downlink and the reboot.

- [ ] Pass

### G6 — Reset keeps identity (`settings device-reset` / DeviceReset)

**Goal:** `settings device-reset` (renamed from `settings reset`, #299) and the DeviceReset command
(same wire id as the old, single FactoryReset; nfc/shell-only) restore application config + alarm
rules to defaults but **keep** the device identity (`serial-number`, `secret-key`, `nonce-counter`,
claim token + window state, `vendor-token`) and LoRaWAN provisioning (`radio-deveui`, keys, region,
…), so the unit stays provisioned and on the network (issue #108).
**Observable:** changed app/alarm values back to defaults; DevEUI/keys/serial unchanged; device
stays joined / rejoins with the same credentials.

**Prompt for Claude:**
> First capture the identity + a couple of app values via `config` (e.g. `config radio-deveui`,
> `config serial-number`, `config interval-report`) and change `interval-report` to a non-default.
> Then run `settings device-reset` over the RTT shell. After reboot confirm: `interval-report` is
> back to default, but `config radio-deveui` / `config serial-number` are **unchanged**, and the device
> rejoins with the same DevEUI. Then send a DeviceReset as a fPort-85 downlink (`08094200`) and
> confirm it is **refused** with `Error{NOT_READY}` and nothing is reset (it is nfc/shell-only like
> `factory_reset`; a phone runs it over the mailbox, N9).

- [ ] Pass

### G6a — Reset ladder's narrower tiers (`factory_reset` / `vendor_reset` / `set_secret_key`, #299)

**Goal:** `factory_reset` (new, narrower than device_reset above) keeps the identity (serial,
`secret-key`, `nonce-counter`, claim token, `vendor-token`) plus DevEUI / JoinEUI, and resets the
LoRaWAN keys, session and radio settings to defaults — the unit must be re-keyed before it can join
again. Since #471 it also clears the pulse counters and the history. `vendor_reset` keeps only
`serial-number` + `vendor-token` (goes through the live settings API, not a raw storage erase — only
`history` is raw-erased), and is refused unless the caller supplies a replacement `secret-key` in the
same call, or if `vendor-reset-allow` is false. `set_secret_key` rotates `secret-key` over the
already-encrypted nfc/shell channel, then reboots so the new key is live (#322); an all-zero
replacement is refused.
**Observable:** `factory_reset` — identity and DevEUI / JoinEUI survive. AppKey / NwkKey, the ABP
keys, region / sub-band / network / ADR / datarate and the radio mode go back to defaults, and the
LoRaWAN NVM is wiped (X8), the counters read 0 and the history is empty (#471). Once re-keyed, the
device joins afresh. `vendor_reset` without a key, or with `vendor-reset-allow false`, is refused (no reboot,
nothing erased). `vendor_reset` with a key — only serial+vendor-token survive, new secret_key is
live after reboot, the claim token is blank and the claim window is `done` (#471). `set_secret_key` — the device saves and cold-reboots, and the new key is in
effect once it comes back (old key no longer decrypts); an all-zero key is rejected with
`BAD_REQUEST` and nothing is saved or rebooted (#322).

**Prompt for Claude:**
> `settings factory-reset` over the RTT shell. Confirm:
> - `config serial-number` / `secret-key` / `radio-deveui` / `lrw-joineui` survive;
> - `config radio-appkey` and the other LoRaWAN keys and settings are back to defaults;
> - `ats sensors sample` shows the hall / input counters at 0 and `history info` an empty ring (#471).
>
> Re-provision the keys (`config radio-appkey …` + `settings save`, or NFC `set_param`, N1) and
> confirm the device joins afresh. Then `config vendor-reset-allow false` + `settings save`, and confirm
> `settings vendor-reset <32-hex-key>` is refused (shell reports failure, no reboot). Set
> `config vendor-reset-allow true` + `settings save`, then `settings vendor-reset` with **no**
> argument — confirm it's rejected (missing key) — then with a key: confirm after reboot
> `config serial-number`/`config vendor-token` are unchanged but everything else (incl.
> `config secret-key`, which should now read the supplied key) is back to defaults/blank, and
> `ats claim status` → `done` (#471).

> **HW-verified (2026-10-09, debug `418e24ad`, SN 2162190413, J-Link 801053710, PPK2 3000 mV, ChirpStack EU868):**
> - `settings factory-reset`: serial / `secret-key` / DevEUI / JoinEUI kept, LoRaWAN keys zero,
>   hall-left count 5 → 0, `history info` 1 → 0 segments, claim window unchanged. After re-keying
>   (`radio-mode lorawan` + AppKey + ChirpStack `FlushDevNonces`) the unit joined afresh.
> - `settings vendor-reset <key>` with `vendor-reset-allow false` → refused (-13), nothing erased;
>   no argument → refused; with a key → serial / `vendor-token` kept, `secret-key` = supplied key,
>   claim token blank, `ats claim status` → `done`.

- [x] Pass — 2026-10-09

### G6a-NFC — vendor_reset over the vendor mailbox channel `0x02` (#299, #316, v1.5.0 #414)

**Rewritten for v1.5.0 (#414).** The vendor channel is now the mailbox channel `0x02`: the same
AES-CCM envelope as the owner channel `0x01`, sealed with `vendor_token` instead of `secret_key`,
with no response cache. The `hio.stck:vnd` record and the `hio.stck:ack` handshake are gone.

**Goal:** the same `vendor_reset` operation as G6a above, driven over NFC through the vendor
channel instead of the shell. `vendor_reset` (id 26, `SetSecretKey{key}` body) is
`transports: [vendor]`. On `0x01` or as a LoRaWAN downlink it is refused with
`Error{NOT_READY "transport not allowed"}`.
**Observable:**
- A valid request → `ack`. Then the session ends (deferred action), green + yellow 2 s, and the
  reset + reboot run. Afterwards only `serial_number`, `vendor_token` and `nonce_counter` survive,
  and the supplied `secret_key` is live (the owner channel works with the new key). The claim
  token is wiped with everything else and the claim window is closed (`done`, #471), so
  `get_claim_info` → `NOT_READY "claimed"` until the owner sends `claim_active`, which
  generates a new token (N10). The LoRaWAN identity is wiped too (X8).
- `vendor-reset-allow = false` → `Error{NOT_READY "vendor_reset disabled"}`, no reboot. Recovery:
  `set_param{application{vendor_reset_allow = true}}` over `0x02`. It is always accepted there: the
  field is `writable: [vendor]` and its write is not gated on the current value. Then re-send
  `vendor_reset`.
- A missing key → `Error{BAD_REQUEST "missing key"}`; an all-zero key → `Error{BAD_REQUEST "zero
  key"}` (#385). No reboot in either case.
- A stale or reused counter on `0x02` gets no reply (no cache on the vendor channel, X12).

**Prompt for Claude (phone bench as in N6; seal with `vendor_token` — the vector construction is in
the Manager-App guide §4.4 and `tests/nfc_crypto` `test_vendor_channel_vector`):**
> 1. With `vendor-reset-allow = false`, send `[0x02] vendor_reset{key = <new 16 B>}` →
>    `NOT_READY "vendor_reset disabled"`, no reboot.
> 2. Send `set_param{application{vendor_reset_allow = true}}` over `0x02` → `ack`.
> 3. Send `vendor_reset` with no key → `BAD_REQUEST "missing key"`; with an all-zero key →
>    `BAD_REQUEST "zero key"`.
> 4. Send it with a valid key → `ack`, green + yellow 2 s, then the reboot. After the reboot (phone
>    kept on the tag), confirm:
>    - `get_basic_info` reports the same serial and a `nonce_counter` that is not reset;
>    - the owner channel answers under the new `secret_key` (the old one gets no reply);
>    - `ats claim status` → `done` and `get_claim_info` → `NOT_READY "claimed"` (#471);
>    - `config serial-number` / `vendor-token` are unchanged and everything else is back to
>      defaults.
> 5. Send `vendor_reset` over `0x01` → `NOT_READY "transport not allowed"`.
>
> Restore the bench identity (secret key, claim token, LoRaWAN keys via N1) afterwards. Report results.

> **HW-verified (2026-10-09, debug `418e24ad`, SN 2162190413, J-Link 801053710, PPK2 3000 mV, ChirpStack EU868, Pixel + nfc-proxy-app):** in one tap —
> `vendor_reset` on `0x01` → `NOT_READY "transport not allowed"`; on `0x02` with
> `vendor-reset-allow false` → `NOT_READY "vendor_reset disabled"`; 
> `set_param{application{vendor_reset_allow = true}}` on `0x02` → `ack`; no key → `BAD_REQUEST "missing key"`; zero key →
> `BAD_REQUEST "zero key"`; valid key → `ack`, RTT `session end (deferred action), 7 reply(ies)`,
> reboot. Afterwards serial / `vendor-token` kept, `secret-key` = supplied key, `nonce_counter` not
> reset (`get_basic_info` 301), claim token wiped, window `done`, DevEUI zero.
> `vendor_reset` injected as a LoRaWAN Command (`ats cmd lrw …`) → `Error{NOT_READY}`, nothing
> erased. Not checked: the LED pattern, and old-key rejection (the supplied key equalled the bench
> key). Caveat: `ats claim status` read within ~1.5 s after boot shows the compile-time default
> `active` until `app_nfc` loads `clm/state` — re-read after init.

- [x] Pass — v1.5.0 mailbox, 2026-10-09

> **Earlier runs (for reference):** 2026-07-13, HIL with a hand-crafted frame on the removed
> `hio.stck:rst` magic-byte channel. After #316 the `hio.stck:vnd` protobuf channel was verified
> with hand-crafted AES-CCM frames through X2 / X12 (2026-08-17). The command logic is covered by
> `tests/cmd` (`test_vendor_reset_command`, `test_vendor_reset_rejects_zero_key`,
> `test_vendor_reset_gated_by_allow`, `test_vendor_reset_rejected_off_vendor`,
> `test_vendor_reset_allow_write_gate`).

### G6b — Full erase un-provisions (`settings erase`)

**Goal:** `settings erase` is the only path that wipes the whole NVS partition (identity + LoRaWAN
credentials included). It is **shell-only** — no LoRaWAN or NFC command can reach it (issue #108).
**Observable:** after `settings erase` the DevEUI/keys/serial are gone (back to all-zero/defaults);
the device no longer joins until re-provisioned.

**Prompt for Claude:**
> ⚠️ Destructive — confirm it's acceptable to un-provision this bench unit first (you'll need to
> re-flash provisioning afterwards). Run `settings erase` over the RTT shell. After reboot confirm
> `config radio-deveui` and `config serial-number` are wiped and the device fails to join. Then
> re-provision and confirm join works again.

- [ ] Pass

### G6c — Re-flash preserves provisioning (J-Link regression)

**Goal:** A normal `west flash` (no `--erase`) never touches the `storage` NVS partition, so
re-flashing firmware keeps the device provisioned (issue #108 partition-map contract).
**Observable:** identity + LoRaWAN credentials survive a firmware re-flash.

**Prompt for Claude:**
> Capture `config radio-deveui` / `config serial-number` / `config interval-report` (set the latter
> to a non-default and `settings save`). Re-flash the firmware with a plain `west flash` (no
> `--erase`). After reboot confirm all three values are **unchanged** and the device rejoins with
> the same DevEUI — i.e. the flash preserved the `storage` partition at `0x3C000`.

- [ ] Pass

### G7 — Heartbeat log

**Goal:** Main loop is alive.
**Observable:** `Alive` logged roughly every 3 s.

**Prompt for Claude:**
> Watch the RTT log for ~15 s and confirm an `Alive` line appears at roughly 3 s intervals.
> Report the observed interval and whether it is steady.

- [ ] Pass

### G8 — Watchdog recovery (optional)

**Goal:** A fatal fault leads to a controlled reboot.
**Observable:** `Rebooting in 60 seconds due to fatal error` then reboot (if `CONFIG_WATCHDOG`).

**Prompt for Claude:**
> This is an optional/destructive check. Tell me whether the current build has the watchdog
> enabled (look for the relevant Kconfig/log evidence). If a safe way exists to provoke a fatal
> error on the bench, describe it; otherwise mark this task as not-applicable for this build and
> explain why.

- [ ] Pass / N/A

---

## LoRaWAN

### L1 — OTAA join on TTN

**Goal:** Device joins via OTAA on TTN and reaches HEALTHY.
**Observable:** RTT `Using OTAA activation`; `ats radio status` → state HEALTHY; join event visible
on TTN.

**Prompt for Claude:**
> Ensure the device is configured for OTAA against TTN. Trigger a join (`join` over the RTT shell,
> or reboot). Confirm the RTT log shows `Using OTAA activation` and the join completes. Run
> `ats radio status` and confirm the state is HEALTHY. Cross-check on TTN via the TTS MCP that a
> join-accept / first uplink was received for this device. Report DR/RSSI/SNR from the status.

- [ ] Pass

### L2 — OTAA join on ChirpStack

**Goal:** Same join succeeds against ChirpStack.
**Observable:** `Using OTAA activation`; HEALTHY; join visible in ChirpStack.

**Prompt for Claude:**
> Repeat the OTAA join but pointed at ChirpStack (switch the device's network keys/config if
> needed and note what you changed). Confirm `Using OTAA activation`, HEALTHY state via
> `ats radio status`, and that ChirpStack shows the join and a first uplink (use the ChirpStack
> API). Report any differences from the TTN run.

- [ ] Pass

### L2b — Public / private network × LNS (#545)

**Goal:** `lrw-network public|private` works for the join and the data, on every LNS.
**Observable:** join + uplinks + a downlink for each cell; a gateway set to the other
network type logs no JoinRequest from the device.

| | ChirpStack v3 | ChirpStack v4 | TTS |
|---|---|---|---|
| EU868 public | ☐ | ☐ | ☐ |
| EU868 private | ☐ | ☐ | ☐ |
| US915 public / private | n/a (EU868 LNS) | n/a (EU868 LNS) | ☐ / ☐ |

**Prompt for Claude:**
> For each cell set `lrw-network`, the region and the keys of that LNS's test device, then
> `settings save` and `join`. Switch the bench gateway to the same network type (MikroTik
> `/iot lora`, only while `disabled=true`). Confirm the JoinRequest on the gateway and on the
> LNS, then uplinks and one downlink. Check the join itself, not only the data: before #545
> the join always went out on the public sync word. Put the gateways back to public.

- [ ] Pass

### L3 — ABP join

**Goal:** ABP activation works.
**Observable:** RTT `Using ABP activation`; uplinks accepted.

**Prompt for Claude:**
> Configure the device for ABP (set DevAddr / NwkSKey / AppSKey via `config`, note the values).
> Reboot and confirm the RTT log shows `Using ABP activation` (and not OTAA). Send an uplink
> (`send`) and confirm it is received on the network server with the matching DevAddr.

- [ ] Pass

### L4 — GetInfo-on-join

**Goal:** Device autonomously sends its Info right after joining.
**Observable:** A `Response.Info` on fPort 85 appears before the first periodic Telemetry.

**Prompt for Claude:**
> Force a fresh join (reboot or `join`). Watching the network server uplinks (TTS MCP
> `get_uplinks`), confirm the device sends a fPort 85 `Response.Info` autonomously before the
> first fPort 2 Telemetry. Decode it and confirm the version/serial match the device.

- [ ] Pass

### L4b — Settings-info ConfigDump after boot (v1.5.0, #412)

**Goal:** Right after the boot `Info`, the device autonomously pushes its key operating
settings as a one-page `ConfigDump`, so the network learns the effective config without polling.
**Observable:** A second fPort-85 uplink directly after the boot `Info` and before the first
fPort-2 Telemetry. It decodes to `config_dump` with `page_count: 1`, `application`
(`interval_sample`, `interval_report`, `history_enable`), every `sensors.cap_*` flag (since #465
incl. `cap_buzzer` and `cap_sht`) and,
on a 1-Wire build, `w1_slot_type` (4 entries).

**Prompt for Claude:**
> Note the current `config show` values. Change at least one reported setting (e.g.
> `config interval-sample 60`, `config cap-w1-sensors true`) and run `settings save`, which reboots
> and re-joins. Watching the network server / gateway uplinks, confirm that the uplink after the
> fPort-85 `Info` is a fPort-85 `ConfigDump` (page 0/1), sent before the first fPort-2 Telemetry.
> Decode it with `app/decoder/decoder.js` and confirm every field matches `config show`, including
> the change just made. On a `CONFIG_W1=y` image, confirm `w1_slot_type` has 4 entries matching the
> attached 1-Wire sensors (`empty` / `dallas` / `machine-probe`). Report the frame size and DR.

> **HW-verified (2026-09-22, debug build @ `4848a09`, EU868, local ChirpStack v4 + RAK5146 GW):**
> on a factory-blank unit provisioned with an OTAA test identity, each join was followed by
> FCnt 1 `Info` (21/24 B), FCnt 2 `ConfigDump` page 0/1, and FCnt 3 telemetry, all at DR0
> (SF12). The dumped values matched `config show` exactly (`interval_sample 60`,
> `interval_report 900`, `history_enable 0`, `cap_w1_sensors 1`, all other caps `0`). With plain
> `debug.conf` (`CONFIG_W1=n`) the frame was 34 B and field 7 was absent, as expected. With
> `-DCONFIG_W1=y` it was 40 B, ending in `3a 04 00 00 00 00`, which decodes as
> `w1_slot_type: ["empty","empty","empty","empty"]`. **Not covered on HW:** the `dallas` /
> `machine-probe` values, because the unit has no DS2484 (`ds2484: Device reset failed: -5`);
> they are covered by `tests/cmd` + `decoder.test.js` only. Low DR on US915/AU915 was also not
> covered: both boot frames are dropped whole there, see #418.

> **Re-verified with #465 (2026-10-09, debug `e91362ce`, SN 2162190413, J-Link 801053710, PPK2 3000 mV, ChirpStack EU868):** join → Info (fCnt 1, DR0) → `ConfigDump`
> (fCnt 2, 37 B, DR5) → telemetry (fCnt 3); a changed `history_enable` is reflected, and the new
> `sensors.cap_sht` (1) / `sensors.cap_buzzer` (0) decode with this branch's `decoder.js`.

- [x] Pass (EU868; `w1_slot_type` verified as all-`empty` only)
- [x] Pass — `cap_sht` / `cap_buzzer` fields, 2026-10-09

### L4c — GetSettings: settings-info on request (v1.5.0, #428)

**Goal:** A host can read the L4b settings-info content at any time with one small command,
instead of a full multi-page `GetConfig`, and tell the answer apart from the boot dump.
**Observable:** After the `get_settings` downlink (fPort 85, `0807fa0100` = seq 7), one fPort-85
`ConfigDump` uplink with `seq: 7` and the same fields as the L4b boot dump (`application`
interval_sample / interval_report / history_enable, nine `sensors.cap_*`, `w1_slot_type` on a
1-Wire build). No `pages` at EU868 DR0 and up; the boot dump keeps seq 0.

**Prompt for Claude:**
> Queue `0807fa0100` on fPort 85 and force an uplink (`send`) so it is delivered. Decode the
> fPort-85 answer with `app/decoder/decoder.js`: confirm `seq` 7, `config_dump` with the same values
> as the boot settings-info (L4b) and `config show`, and no `pages` (one frame). Change one
> setting over the shell **without** `settings save` and send `get_settings` again: the answer
> shows the staged value, like `GetConfig`. Report the frame size and DR.

> **HW-verified (2026-09-23, debug build @ `215808c` = #425 `5503d54` + #429, EU868, ProXimos Hub
> combined10 / ChirpStack v4):** `0807fa0100` queued through the Hub CLI (`node-send --hex --fport 85`)
> went out in the RX of a telemetry uplink; the answer followed 1 s later as one fPort-85 frame at
> DR5, 34 B: `01 0807 221d2207103c18840720002a12080010001800200028003000380040014800`. The
> `config_dump` part is byte-identical to that boot's settings-info (`221d…4800`); `decoder.js` decodes
> `seq: 7` with `interval_sample 60`, `interval_report 900`, `history_enable 0`, `cap_w1_sensors 1`,
> the other caps `0` (= `config show`), no `pages`. `CONFIG_W1=n`, so no `w1_slot_type`. **Not
> covered on HW:** the paged form (below the EU868 DR0 budget, `tests/cmd` only) and the staged-value
> step.

- [x] Pass (EU868 one-frame answer)

### L4d — Periodic Info + settings-info announce (v1.5.0, #445)

**Goal:** A node that runs without a reboot re-announces its Info + settings-info every
`interval_announce` hours, so the network's retained identity/config heals by itself. LoRaWAN and
P2P behave the same.
**Observable:** RTT `Periodic announce`, then `Info announced` and `Settings-info announced`, and
on the network side a fPort-85 (P2P: `0x55`) `Info` seq 0 followed by the settings-info
`ConfigDump` seq 0, between 0.9 and 1.0 × `interval_announce` after the previous announce. No
reboot, no re-join, no counter / history reset; telemetry keeps its cadence.

**Prompt for Claude:**
> On a joined (LoRaWAN) or paired (P2P) bench node set `config interval-announce 1` and
> `settings save`; note the time of the boot/join announce. Leave RTT attached (debug: keep the
> 20 min keepalive). Within 54–60 min confirm `Periodic announce` and the two frames on the network
> side, decoded with `app/decoder/decoder.js`, and that the next one follows 54–60 min after it. Change
> a setting over the shell **without** a reboot (`config interval-sample 30`, no save) and confirm
> the next periodic settings-info carries the staged value. Then (a) set `interval-announce 0` +
> save: after the boot announce no periodic one for > 1 h; (b) with `interval-announce 1`, take the
> link down at the 50 min mark (LoRaWAN: gateway off; P2P: Hub off) so the period ends while the
> link is down: RTT `Periodic announce deferred to the next link-up`, nothing sent; after the
> re-join the join announce goes and the next periodic one comes ~1 h after it. Run on both radios.
> Restore `interval-announce 24`.

- [ ] Pass


**Goal:** Telemetry is sent on the configured interval.
**Observable:** fPort 2 uplinks every `interval_report` seconds; RTT `Snapshot complete; next
report in <N> s`.

**Prompt for Claude:**
> Read the current `interval_report` via `config interval-report`. Optionally set it low (e.g.
> 60 s) for a faster test and note the change. Confirm via the RTT log (`Snapshot complete; next
> report in <N> s`) and via fPort 2 uplinks on the network server that telemetry is emitted at
> that cadence. Report the measured interval vs configured.

- [ ] Pass

### L6 — Multi-frame telemetry

**Goal:** A snapshot larger than one payload is split across frames.
**Observable:** Multiple fPort 2 uplinks back-to-back with ~3 s gap for one report.

**Prompt for Claude:**
> Enable enough sensors/fields (via the `cap_*` config flags) that one telemetry snapshot exceeds
> the single-frame payload budget for the current DR. Trigger a report (`send` or ForceSend) and
> confirm on the network server that the snapshot arrives as multiple fPort 2 frames spaced by
> ~3 s. Report how many frames and the spacing.

- [ ] Pass

### L7 — Link check

**Goal:** LinkCheckReq is sent periodically and answered.
**Observable:** Every 5th message carries a LinkCheckReq (every message while `WARNING`, v1.5.0 #424);
LinkCheckAns within 10 s of the uplink's RX windows closing; visible in RTT LC logs.

**Prompt for Claude:**
> With the device HEALTHY and a gateway in range, send several uplinks (or wait through several
> periodic reports). Confirm from the RTT log that roughly every 5th message includes a link
> check and that a LinkCheckAns is received (look for the `LC OK` log lines). Report the observed
> margin/gateway count if logged.

- [ ] Pass

### L8 — LC state machine (HEALTHY → WARNING → RECONNECT)

**Goal:** Link-check failures escalate state correctly.
**Observable:** RTT `LC FAIL in HEALTHY (streak: n/3)` → `State: HEALTHY -> WARNING` after 3
consecutive fails; `LC FAIL in WARNING (total: n/5[, ladder step])` → `State: WARNING -> RECONNECT` once
`radio-link-check-fail-rejoin` fails are reached **and** the recovery ladder is at its floor (v1.5.0 #424,
see L18 — a device on a DR above the region minimum takes extra rungs first); `ats radio status` mirrors
the counters.

**Prompt for Claude:**
> On a debug build, drive the failures deterministically with `ats radio lc fail` (space them ~2 s
> apart — the hook reuses one work item, rapid injects coalesce); set
> `config radio-link-check-interval 0` + `settings save` first so real link-checks don't reset the
> streak. Watching the RTT log / `ats radio status`, confirm HEALTHY → WARNING (3 consecutive) →
> RECONNECT (after `radio-link-check-fail-rejoin` more, counted until the L18 ladder reaches its floor —
> note the start DR). Then `ats radio lc ok` and confirm one success returns WARNING → HEALTHY. (Alternatively provoke real failures by taking the gateway out of
> range — note the method.) Report the observed thresholds.

- [ ] Pass

### L9 — Rejoin with exponential backoff (OTAA)

**Goal:** In RECONNECT the device retries join with growing backoff.
**Observable:** RTT `Rejoin in <s> s (attempt <N>)` with increasing delay (60 → ×2 → capped
3600 s); a successful rejoin returns to HEALTHY with counters reset. ABP logs
`ABP mode - cannot rejoin, staying in WARNING`.

**Prompt for Claude:**
> Drive an OTAA device into RECONNECT (L8). Confirm from the RTT log the rejoin timer arms with
> exponential backoff — `Rejoin in 60 s (attempt 1)`, then 120/240/… on repeated failures (base
> 60 s, ×2, capped 3600 s). With the gateway reachable, confirm the rejoin succeeds (real
> JoinRequest/JoinAccept) and returns to HEALTHY — cross-check the LNS shows a fresh session (TTN:
> f_cnt resets to 1; ChirpStack: a new `dev_addr` via `GetActivation`). On an ABP device, confirm
> rejoin is skipped with `ABP mode - cannot rejoin, staying in WARNING`.

- [ ] Pass

### L9b — Recovery after a rapid rejoin storm (bench congestion / duty-cycle stress)

**Goal:** A short burst of back-to-back reboot/rejoin-triggering events (e.g. several `reboot` /
`device_reset` / `settings save` cycles fired minutes apart while iterating on other tests)
should not leave the device stuck outside HEALTHY indefinitely — it must keep retrying with
backoff and eventually recover once a clear TX/RX window is available, bounded by the L9 backoff
schedule (base 60 s, ×2, capped 3600 s).
**Observable:** After the storm, `ats radio status` cycles through `RECONNECT`/join attempts and
returns to `HEALTHY` within the expected backoff-schedule bound — it should not sit at
`devaddr=00000000`/`fcnt up` frozen far beyond one full backoff cap (3600 s) with zero visible
join attempts. A filtered RTT log (`lorawan|Join|MlmeConfirm`) taken on a **freshly-booted**
session (so it can't be stale) should show periodic `JoinReq`/`MlmeConfirm` activity, not silence.
**Prompt for Claude:**
> Deliberately trigger 4–5 reboot/rejoin events within a short window (a mix of `reboot`,
> `device_reset`, and `settings save`, spaced ~1–2 min apart — e.g. while exercising G5/G6/S-caps
> in the same session). Afterward, check `ats radio status` repeatedly over several minutes. If it
> stays in `RECONNECT` well past the point a single 60 s (or even a few escalated) backoff cycle
> should have resolved it: (a) confirm the device is otherwise alive (GetInfo/config keep working
> locally — this is NOT a crash), (b) pull a **fresh** (post-reboot) filtered log for
> `lorawan|Join|MlmeConfirm` and report exactly what it shows (e.g. `MlmeConfirm failed: Rx 2
> timeout` indicates a JoinReq WAS sent but no JoinAccept arrived — check whether this is
> gateway/RF congestion — e.g. a shared bench gateway busy with other devices' traffic, visible via
> the LNS's raw gateway-frame log — rather than the device failing to transmit at all). Note
> whether a genuine PPK2 power-cycle (not just a soft reboot) changes anything. If the device
> never recovers on a bench with an otherwise-idle/dedicated gateway, this is a candidate real
> defect in the rejoin/backoff logic or the EU868 join-channel duty-cycle accounting under rapid
> repeated join attempts — worth its own issue with the captured log evidence.

- [ ] Pass

### L10 — Downlink reception

**Goal:** Device receives and logs downlinks.
**Observable:** RTT `Port <p>, Flags 0x.., RSSI <r> dB, SNR <s> dBm` on each downlink.

**Prompt for Claude:**
> Send a downlink on a known fPort via the TTS MCP `send_downlink` (e.g. a GetInfo on fPort 85).
> Confirm the RTT log shows the `Port <p>, Flags ..., RSSI ..., SNR ...` line and the port matches.
> In a debug build, also verify the local inject path with `ats cmd lrw <hex>`. Report RSSI/SNR.

- [ ] Pass

### L11 — `ats radio` shell commands

**Goal:** LoRaWAN shell utilities work.
**Observable:** `ats radio status` prints state/FCnt/DR/RSSI/SNR; `ats radio check` sends with link
check; `ats radio reset` resets counters + DevNonce and reboots.

**Prompt for Claude:**
> Run `ats radio status` and report the fields. Run `ats radio check` and confirm an uplink with a
> link check is sent (verify on the server). Finally run `ats radio reset` and confirm the frame
> counters / DevNonce reset and the device reboots. (Reset is destructive to FCnt — confirm it's
> OK on this bench.)

- [ ] Pass

### L12 — No legacy bitmap on fPort 1

**Goal:** The legacy v1.3.x bitmap is no longer emitted; the device transmits only the new ports.
**Observable:** A report produces a protobuf uplink on **fPort 2** only — no fPort 1 frame
(`doc/version 1.4.md` §2). The decoder retains a legacy fPort-1 branch for old captures only.

**Prompt for Claude:**
> Trigger a telemetry report (`send` or ForceSend) and inspect the network-server uplinks. Confirm
> the report arrives on **fPort 2** and that **no fPort 1** frame is emitted. Report the ports seen.

- [ ] Pass

### L13 — Configurable link-check cadence & rejoin threshold

**Goal:** `radio-link-check-interval` and `radio-link-check-fail-rejoin` drive the state machine.
**Observable:** `ats radio status` reports `healthy->warning: n/3` and `warning->reconnect: n/M`
where M = `radio-link-check-fail-rejoin`; a LinkCheckReq is sent every Nth uplink (0 = none).

**Prompt for Claude:**
> Set e.g. `config radio-link-check-interval 1`, `config radio-link-check-fail-rejoin 3`,
> `settings save`. Confirm `ats radio status` shows `warning->reconnect: n/3`. With interval 1,
> confirm a link check rides every uplink; with interval 0, confirm none are requested. Then drive
> failures (L8) and confirm RECONNECT now triggers after 3 (not 5) WARNING fails — start from the
> region minimum DR (e.g. just after a join, before the NS raised it), otherwise the L18 ladder adds
> one failure per DR step first.

- [ ] Pass

### L14 — Late link-check in RECONNECT does not wedge (HIGH-1 regression)

**Goal:** A link-check result arriving while in RECONNECT is ignored and never cancels the rejoin
(the root cause of the old "TX stops" bug).
**Observable:** In RECONNECT, `ats radio lc ok`/`fail` is logged as ignored; state stays RECONNECT,
the rejoin timer keeps running and the device rejoins.

**Prompt for Claude:**
> Drive the device into RECONNECT (L8). While it waits for the rejoin timer, inject `ats radio lc ok`
> and `ats radio lc fail`. Confirm via `ats radio status` the state stays RECONNECT (not back to
> HEALTHY/WARNING) and the rejoin still fires on schedule → HEALTHY. This must NOT wedge or stop TX.

- [ ] Pass

### L15 — Radio-silent on zero DevEUI (#98, #175)

**Goal:** An un-provisioned device (DevEUI all-zero) does not burn power on impossible joins, and
(#175) does not even bring up the radio.
**Observable:** RTT `DevEUI is all-zero: skipping LoRaWAN bring-up (radio-silent, #98/#175)`;
`ats radio status` state **DISABLED**; **no** `lorawan_start`/region/JoinRequest activity at all, no
rejoin timer; on a power trace (PPK2, J-Link detached) **no boot radio burst** in the first second.

**Prompt for Claude:**
> Set `config radio-deveui 0000000000000000`, `settings save`. After reboot confirm the boot RTT log
> shows `skipping LoRaWAN bring-up (radio-silent, #98/#175)` (debug build) and **no** region /
> `lorawan_start` / join lines follow — `app_radio_lrw_init` takes the radio-silent path. Confirm
> `ats radio status` = `DISABLED`. Restore a real DevEUI + `settings save` and confirm it joins again.

- [ ] Pass

> **HW-verified (2026-06-23, #175):** debug build on Base Compact, `lrw-deveui = 00…00` — RTT showed
> `skipping LoRaWAN bring-up (radio-silent, #98/#175)`, no radio/region/join logs, `ats radio status`
> = DISABLED. The `DIAG_NO_RADIO` build (skips the whole `app_radio_lrw_init` call) confirmed via a
> sentinel log that `app_radio_lrw_init` is never even entered.

### L16 — Release-FW sustained TX (TX-stop regression, decisive)

**Goal:** The original *"TX stops after 4–5 messages"* bug stays fixed under its exact repro
conditions (release build masks-off: no `CONFIG_LOG`, `PM=y`).
**Observable:** On the LNS, f_cnt climbs continuously well past 5 (≥10–15) with link-check active
(`radio-link-check-interval 5`), no stall — including across the msg-5/10 link-checks.

**Prompt for Claude:**
> Provision OTAA, `config radio-link-check-interval 5`, `settings save`. Flash the **plain release**
> build (no debug overlay) and let it run. Watch the LNS uplinks (TTS/ChirpStack) and confirm f_cnt
> climbs continuously past ~13 with no stop. (Release has PM=y → SWD sleeps; reflash via a
> `west flash` retry loop or power-cycle.) Report the highest f_cnt reached.

- [ ] Pass

### L17 — LoRaWAN glue: real join result, bounded confirm, MAC lock (v1.5.0, #421)

**Goal:** A (re)join reports the result of *its own* JoinRequest (not a stale link-check / device-time
confirm). A lost MAC confirm ends in `-ETIMEDOUT` instead of wedging `m_work_q`. Concurrent LoRaMac access
from shell/NFC and the radio/timer handlers never deadlocks.
**Observable:** After a join plus its DeviceTime/LinkCheck exchange, a shell `join` blocks until the RX
windows (≈ 6–9 s at SF12) instead of returning at once. After a network outage, the first rejoin once the NS
answers again succeeds. No watchdog reset in any of the steps.

**Prompt for Claude:**
> On a joined debug image, wait for the first telemetry with its LinkCheckAns, then run `join` and note how
> long it takes to end in `HEALTHY` versus when the NS saw the JoinRequest/JoinAccept. Disable the device on
> the NS (e.g. ChirpStack `isDisabled`), run `join` and confirm the failure is reported only after the RX windows.
> Re-enable it and confirm the automatic rejoin succeeds on its first attempt. With `interval-report 60` +
> `radio-link-check-interval 1`, disable the device for ~10 min: expect WARNING → RECONNECT → failing rejoins,
> then success on the first attempt after re-enabling. Optionally (temporary, uncommitted hooks) drop one
> McpsConfirm / join confirm and confirm `-ETIMEDOUT` after `CONFIG_LORAWAN_CONFIRM_TIMEOUT_MS` with no
> wedge. Restore the config afterwards.

> **HW-verified (2026-09-23, debug + release @ `545b679`, EU868, ChirpStack v4 + RAK5146 on the ProXimos Hub):**
> - **T1 / T8:** first-attempt joins on debug and release, with Info, settings-info ConfigDump (release: `w1_slot_type` 4× `empty`) and telemetry.
> - **T2:** a disabled-NS join failed only after RX2 (8.4 s), and the first rejoin after re-enabling succeeded.
> - **T2b A/B** (temporary WRN timing log): `lorawan_join()` after the link-check / device-time confirms
>   took **26 ms / 25 ms on v1.5.0** (stale result) versus **8305 ms with #421**.
> - **T3:** 8 min at 1 uplink/min, 8/8 LinkCheckAns, no FCnt gaps.
> - **T4:** GetConfig page 0, SetParam without save → Ack + staged, `settings_save` → boot ConfigDump 600, CLI `set-config` with commit → 900.
> - **T5** (temporary hooks): a dropped McpsConfirm → `-ETIMEDOUT` exactly 20 s after the request, and the retry went out. A dropped join confirm → `ret=-116 after 20025 ms`, then MAC polling → `HEALTHY`. No watchdog reset in either case.
> - **T6:** 3 × 25 s at ~900 locked `get_info`/MIB reads per second ran concurrently with 4 chained GetConfig downlinks; all were answered and nothing hung.
> - **T7:** ~8.8 min of NS outage → WARNING → RECONNECT → rejoin 1 refused → rejoin 2 (the first after re-enabling) succeeded.

- [x] Pass

### L18 — Link-recovery ladder: TX power / DR step-down before rejoin (v1.5.0, #424)

**Goal:** In WARNING the device checks the link on every report and, per failed check, restores the default
TX power and drops the DR one step; it rejoins only at the floor. A check that succeeds on a lower DR returns to
HEALTHY with the same session.
**Observable:** RTT `Link recovery: TX power <a> -> <b>, DR<x> -> DR<y> (payload <n> B)` on the transition
into WARNING and on every later `LC FAIL in WARNING (total: n/m, ladder step)`; `ats radio status` `datarate` /
`tx power` follow; the LNS sees each later uplink on the lower DR (higher SF). At the region minimum DR the next
failure(s) complete the budget → `State: WARNING -> RECONNECT`. EU868 from DR5: WARNING entry + 4 rungs, rejoin
on the 5th WARNING failure.

**Prompt for Claude:**
> On a joined EU868 debug image with ADR on, wait until the NS has raised the DR (`ats radio status` shows e.g.
> DR5 and a tx power index > 0; ChirpStack can pin it via the device-profile ADR/DR settings). Set
> `config interval-report 60`, `config radio-link-check-interval 0` + `settings save` (no real link checks, so
> the injects are deterministic). Inject `ats radio lc fail` ~2 s apart: after the 3rd, confirm WARNING + the
> first `Link recovery` rung (tx power → 0, DR5 → DR4); on each further inject one more DR step; let a periodic
> uplink go out between steps and confirm its DR/SF on the LNS. At DR0 confirm the next inject reaches the
> budget and ends in RECONNECT → rejoin (new DevAddr). Repeat, but inject `ats radio lc ok` mid-ladder (e.g. at
> DR3): confirm WARNING → HEALTHY with the **same** DevAddr and the uplinks staying on DR3 until the NS raises
> the DR. Real-outage variant: `radio-link-check-interval 1`, disable the device on the NS, confirm a link check
> on every report in WARNING and one rung per report; re-enable it mid-ladder and confirm recovery on the lower
> DR without a rejoin. Restore the config afterwards.

> **HW-verified (2026-09-23, EU868, ChirpStack v4 on the ProXimos Hub, STICKER `5876070000000413`):**
> - B-2/B-3 inject runs (ADR off, temporary `ats radio setdr` hook to start from DR5): one rung per uplink
>   DR5 → DR0 on air, with the TX-power rung visible as +8–9 dB RSSI.
>   - Floor → rejoin (new DevAddr).
>   - `lc ok` at DR1 → HEALTHY with the same DevAddr.
> - B-4 real outage (ADR on, LC every report, device disabled on the NS, no injects): WARNING + rungs DR5 → DR2,
>   then the NS was re-enabled and the device recovered on DR2 with the same DevAddr and no JoinRequest.
> - C-2 on the image combined with #409: `lrw-datarate dr5` + ADR off, the ladder steps through
>   `lorawan_set_datarate()`, and after the rejoin the pinned DR5 is back.
> - Bench caveat: the Hub's ChirpStack has an effective `network.max_dr = 0`, so with ADR on it pulls every node to DR0.
>   Start the ladder from a raised DR via the hook, or run with the NS disabled as in B-4.

- [x] Pass

### L19 — US915/AU915: sub-band survives repeated failed joins (v1.5.0, #424)

**Goal:** With `lrw-sub-band` set, every JoinRequest stays on the configured sub-band even after the
sub-band's 8 channels have all been used by failed joins and after each rejoin's MAC re-init.
**Observable:** Gateway / NS raw frame log: all JoinRequests on the sub-band's 125 kHz channels (sub-band 2:
903.9–905.3 MHz) or its 500 kHz channel (904.6 MHz); none elsewhere. RTT `Applied sub-band <n>` after each
`MAC reinitialized`.

**Prompt for Claude:**
> On a US915 bench with an 8-channel (e.g. FSB2) gateway, set `config lrw-region us915`,
> `config lrw-sub-band 2` + `settings save`. Make joins fail (device disabled on the NS or not registered)
> and trigger ≥ 10 join attempts (shell `join` repeatedly, ~15 s apart for the duty cycle, or wait for the
> backoff). From the gateway's frame log confirm every JoinRequest frequency lies in sub-band 2. Then
> re-enable the device and confirm the next join succeeds. (On v1.5.0 before #424 the attempts after the 8th
> spread over all eight sub-bands.)

> **Not run yet (2026-09-23):** no US915 gateway, and no 902–928 MHz TX on the EU868 bench. Covered by code review only.

- [ ] Pass

---

## Sensors

### S1 — Temperature & humidity (SHT4x)

**Goal:** Internal T/RH are sampled and reported.
**Observable:** `ats sensors sample` prints temperature/humidity; telemetry fields `temperature`
(°C×100) and `humidity` (%RH×2).

**Prompt for Claude:**
> Run `ats sensors sample` over the RTT shell and report the temperature and humidity readings;
> sanity-check they're plausible for room conditions. Then trigger a telemetry uplink (`send`)
> and confirm the decoded fPort 2 payload carries `temperature` and `humidity` consistent with
> the shell sample (remember the ×100 / ×2 scaling).

- [ ] Pass

### S2 — Accelerometer orientation

**Goal:** Orientation (1–6) is detected.
**Observable:** Telemetry field `orientation` in 1–6; changes when the device is reoriented.

**Prompt for Claude:**
> Tell me to place the device in a couple of known orientations. For each, run `ats sensors
> sample` and read `orientation`, and confirm it lands in 1–6 and changes between orientations.
> Confirm the same value appears in a fPort 2 uplink. Report the mapping you observed.

- [ ] Pass

### S3 — Accelerometer any-motion count

**Goal:** Any-motion events increment a counter.
**Observable:** Telemetry field `accel_motion_count` increases when the device is moved.

**Prompt for Claude:**
> Read `accel_motion_count` via `ats sensors sample`. Ask me to gently shake/move the device,
> then re-read and confirm the count increased. Confirm the new value also appears in a fPort 2
> telemetry uplink.

- [ ] Pass

### S4 — Free-fall → alarm

**Goal:** Free-fall raises an `accel-motion` alarm.
**Observable:** AlarmReport on fPort 3 with slot `mb`, channel `accel-motion`, edge ACTIVATE; orange LED blink.

**Prompt for Claude:**
> Ask me to perform a short, safe free-fall (drop onto a cushion). Confirm an AlarmReport arrives
> on fPort 3 with an event whose channel decodes to `accel-motion` and edge ACTIVATE, and that the
> RTT log / orange LED reflect the alarm. Decode and report the event fields.

- [ ] Pass

### S5 — PIR motion

**Goal:** PIR detects motion and counts it.
**Observable:** Telemetry `motion_count` increments (requires `cap-gpio-mode pir`, #498).

**Prompt for Claude:**
> Confirm `cap-gpio-mode` is `pir` in config (set and save it if needed, noting the
> change). Read `motion_count`, ask me to wave in front of the PIR, then re-read and confirm the
> count increased. Confirm it propagates to fPort 2 telemetry.

- [ ] Pass

### S6 — 1-Wire thermometers EXT1/EXT2

**Goal:** External DS18B20 probes are read.
**Observable:** Telemetry `ext1_temperature` / `ext2_temperature` (°C×100); requires
`cap_w1_sensors`.

**Prompt for Claude:**
> Confirm `cap_w1_sensors` is enabled and the probes are wired. Run `ats sensors sample` and
> report `ext1`/`ext2` temperatures; sanity-check them. Ask me to warm one probe (e.g. by hand)
> and confirm that channel's reading rises. Confirm the values reach fPort 2 telemetry.

- [ ] Pass

### S6b — First-ever 1-Wire sensor enrollment on an untaught unit (regression guard, #M7)

**Goal:** A fresh unit with `cap_w1_sensors` on but **no slot taught yet** can still discover and
enroll its first sensor — the sensor driver devices must be initialised whenever the capability
is on, not only after a slot is already taught (that was a chicken-and-egg bug: the scan callback
needs the sensor device ready, but the device was only made ready once a slot was taught).
**Observable:** On a unit with all four `sensorN-rom` still all-zero, `w1 scan` finds the
connected sensor and `w1 enroll <slot>` successfully binds it (not "0 slot(s) bound" / `-EAGAIN`
forever); `ats sensors serial` shows a non-zero DS18B20/Machine Probe count.
**Prompt for Claude:**
> Start from (or force via `settings device-reset`/`factory-reset`) a state where
> `cap_w1_sensors` is on but all `sensorN-rom` are zero. With a DS18B20 or machine probe
> connected, run `w1 scan` and `w1 enroll <slot>`. Confirm the sensor is found and bound (not "no
> devices found" / "0 slot(s) bound"), `config sensorN-rom` shows the new ROM, and after
> `settings save` the sensor's readings reach fPort 2 telemetry.

- [ ] Pass

### S7 — 1-Wire machine probe MP1/MP2

**Goal:** Machine-probe temp/humidity and tilt flag work.
**Observable:** Telemetry `mp1_temperature`/`mp1_humidity` (+`mp1_flags` tilt bit), same for MP2;
requires `cap_w1_sensors`.

**Prompt for Claude:**
> Confirm `cap_w1_sensors` is enabled and the probe(s) connected. Read MP1/MP2 temp and
> humidity via `ats sensors sample` and sanity-check. Ask me to tilt the probe and confirm the
> tilt-alert bit in the probe flags sets. Confirm the fields and flags reach fPort 2 telemetry.

- [ ] Pass

### S8 — Hall sensors (left/right)

**Goal:** Hall counters and flags track magnet events.
**Observable:** Telemetry `hall_left_count`/`hall_right_count` and `*_flags` (bit0 act, bit1
deact, bit2 active); requires `cap_hall_left`/`cap_hall_right`.

**Prompt for Claude:**
> Confirm the hall capabilities are enabled. Read the current `hall_left_count`/`hall_right_count`,
> ask me to pass a magnet over each hall sensor, then confirm the respective counter increments
> and the active/notify flag bits behave on activate/deactivate. Confirm via fPort 2 telemetry.

- [ ] Pass

### S9 — Input A/B

**Goal:** GPIO inputs count edges.
**Observable:** Telemetry `input_a_count`/`input_b_count` and flags; requires
`cap-gpio-mode inputs` and `cap-gpio-input-a`/`-b` `digital` (#498: one owner of the GP pins,
so PIR and inputs can no longer be enabled together).

**Prompt for Claude:**
> Confirm `cap-gpio-mode inputs` and `cap-gpio-input-a`/`-b` `digital` (set and save if
> needed, noting the change). Read the input counters, ask me to toggle each input, and
> confirm the counters and flags update. Confirm via fPort 2 telemetry. For an S0 meter use
> `pulse` instead of `digital` (count only, no state flag; see AT-SEN-03b).

- [ ] Pass

### S10 — Barometer & light sensor

**Goal:** Pressure/altitude and illuminance are read.
**Observable:** Telemetry `pressure` (hPa×1000), `altitude` (m×10), `illuminance` (lux/2);
requires `cap_barometer` / `cap_light_sensor`.

**Prompt for Claude:**
> Confirm `cap_barometer` and `cap_light_sensor` are enabled. Run `ats sensors sample` and report
> pressure, altitude and illuminance; sanity-check against ambient. Ask me to cover/uncover the
> light sensor and confirm illuminance changes. Confirm all three reach fPort 2 telemetry.

- [ ] Pass

### S10b — Onboard SHT4x switched off: `cap_sht` (v1.5.0, #465)

**Goal:** With `cap_sht` off the onboard SHT4x is not read and leaves no trace on the wire,
in the alarms or in the history; the settings-info reports the flag.
**Observable:** fPort 2 telemetry without `temperature` / `humidity`; no `no_data` alarm for
the onboard sensor; the boot `ConfigDump` carries `sensors.cap_sht` and `sensors.cap_buzzer`.

**Prompt for Claude:**
> On a joined unit with `history-enable true` and `history-channels` incl. temperature/humidity,
> confirm the boot `ConfigDump` shows `cap_sht: 1` and `cap_buzzer`. Run `config cap-sht false`
> and `settings save` (reboots). Confirm the new boot `ConfigDump` shows `cap_sht: 0`, and that
> the next fPort 2 telemetry frames decode without `temperature` / `humidity` (other groups
> unchanged). Wait > 5 s past a sample and confirm no fPort 3 `no_data` alarm for
> `onboard` temperature/humidity. Run `history info` and confirm the `sensors:` line no longer
> lists temperature/humidity. Restore `config cap-sht true` + `settings save` and confirm the fields return.

> **HW-verified (2026-10-09, debug `e91362ce`, SN 2162190413, J-Link 801053710, PPK2 3000 mV, ChirpStack EU868):** boot `ConfigDump` `cap_sht: 1`, `cap_buzzer: 0`.
> `cap-sht false` + save → `ConfigDump` `cap_sht: 0`; the next two fPort 2 frames are 9 B with no
> `temperature` / `humidity` (voltage / accel unchanged); no fPort 3 within two cycles;
> `history info` lists no sensors. `cap-sht true` + save → 14 B telemetry with T 23.27 °C / H 50.5 %.

- [x] Pass — 2026-10-09

### S11 — Battery voltage

**Goal:** Voltage field is reported.
**Observable:** Telemetry `voltage` (V×50) present every uplink.

**Prompt for Claude:**
> Confirm every fPort 2 uplink includes a `voltage` field and that it decodes to a plausible
> battery voltage (note: on some builds the battery callback is stubbed to 255/unknown — if so,
> report that rather than failing).

- [ ] Pass

### S12 — Calibration mode

**Goal:** Both magnets at boot enters calibration mode and sends calibration uplinks.
**Precondition (#252):** magnet entry is off by default; set `config calibration-magnets true` + `settings save` first (with the default `false`, both magnets must be ignored). The debug image has `CONFIG_APP_CALIBRATION=n`: use release/provisioning or `-DCONFIG_APP_CALIBRATION=y`.
**Observable:** RTT `Both magnets detected at boot — entering calibration mode`; 24 B uplinks on
fPort 10 every 30 s using fixed ABP keys.

**Prompt for Claude:**
> Ask me to hold magnets on both hall sensors, then trigger a reboot. Confirm the RTT log shows
> `Both magnets detected at boot — entering calibration mode` and that the device emits 24-byte
> uplinks on fPort 10 roughly every 30 s (verify on the network server; note the fixed ABP keys).
> Confirm normal telemetry is suppressed while in calibration mode. Also verify the
> config-flag path: `config calibration on` + reboot logs `Calibration flag set in config`.

**Regression note (#352):** this path reads the hall pins via `app_calibration.c`'s own
`read_hall_gpio()`, which never had the double-`GPIO_ACTIVE_LOW`-negation bug that `app_hall.c`
had — so dual-magnet detection should be unaffected by the #352 fix. Re-run this scenario once
after the fix regardless, since it's the one boot-time path that reads raw hall GPIOs outside
`app_hall.c` and is cheap to confirm didn't regress alongside it.

- [ ] Pass

### S12b — `enter_calibration` command (remote)

**Goal:** The `enter_calibration` command (#141) drops the device into calibration mode over
LoRaWAN and NFC, with the same end state as the magnet/flag path.
**Observable:** `Response.Ack` on fPort 85; after the deferred action (≈8 s) the device cold-reboots
and the boot log shows `Calibration flag set in config — entering calibration mode`, then fPort-10
calibration uplinks. The flag is one-shot, so the next reboot returns to normal.

**Prompt for Claude:**
> Send the `enter_calibration` command (downlink hex `0801920100` on fPort 85 via the TTS MCP, or
> over NFC). Confirm the Ack, then that the device reboots into calibration mode (boot log
> `Calibration flag set in config — entering calibration mode`, fPort-10 uplinks). Reboot once more
> and confirm it returns to normal telemetry (the flag self-clears). Note: a shell `ats cmd lrw
> 0801920100` only acks and reports the deferred action without executing it — drive the real entry
> via an actual downlink or the NFC tag.

- [ ] Pass

### S13 — `ats sensors` utilities

**Goal:** Sensor shell helpers work.
**Observable:** `ats sensors reset` zeroes counters; `serial` prints sensor serials; `check
<sensor> [timeout]` monitors for changes.

**Prompt for Claude:**
> Run `ats sensors serial` and report the serial numbers. Run `ats sensors reset` and confirm the
> counters (hall/input/motion/accel) zero out on the next `ats sensors sample`. Then run
> `ats sensors check <sensor> [timeout]` for one sensor, stimulate it, and confirm the monitor
> reports the change.

- [ ] Pass

---

## History

### H1 — Enable / disable

**Goal:** Master history switch works.
**Observable:** `history enable on|off`; reflected in `history info`; config `history_enable`.

**Prompt for Claude:**
> Run `history info` and note the enabled state. Toggle with `history enable off` then
> `history enable on`, confirming `history info` reflects each change. Confirm the `history_enable`
> config value matches.

- [ ] Pass

### H2 — Channel selection (#430)

**Goal:** any registry channel can be recorded; the selection persists as `history_channels`.
**Observable:** `history sensors` lists every motherboard channel (and every channel of a typed
1-Wire slot as `sN-<channel>`) with its selection and capability state; `history sensors <name>
on|off` toggles it and stages `config history-channels` (`slot << 5 | ch` per byte, `ff` unused).

**Prompt for Claude:**
> Run `history sensors` and report the list with current selection. Toggle one channel off then on
> (e.g. `history sensors temperature off` / `... on`) and confirm the listing and
> `config history-channels` update accordingly. Enable a channel that was not recordable before
> #430 (e.g. `battery-voltage`), `settings save` (reboots), and confirm `history info` still lists
> it after the reboot. Note which channels are gated by capability flags or by an untyped slot.

- [ ] Pass

### H3 — Record & read

**Goal:** Records accumulate and can be read back.
**Observable:** `history count` grows over time; `history read [N]` lists records with timestamps
and values; `history info` summary.

**Prompt for Claude:**
> With history enabled and at least one sensor selected, note `history count`, wait through a
> couple of sampling intervals, and confirm the count increased. Run `history read 5` and confirm
> records list timestamps and sensor values that look consistent with recent samples. Report the
> `history info` summary (backend, count, oldest/newest).

- [ ] Pass

### H4 — Statistics

**Goal:** Per-sensor min/max/avg are computed.
**Observable:** `history stats` table with min/max/avg/n per sensor.

**Prompt for Claude:**
> Run `history stats` and confirm it prints a per-sensor table with min/max/avg and a sample
> count, and that the values are consistent with the records seen in `history read`. Report the
> table.

- [ ] Pass

### H5 — Clear

**Goal:** Buffer can be erased.
**Observable:** `history clear` → `history count` returns 0.

**Prompt for Claude:**
> Run `history clear`, then confirm `history count` reports 0 and `history info` shows an empty
> buffer. (Destructive to stored history — confirm it's OK on this bench.)

- [ ] Pass

### H6 — ReqHistory replay

**Goal:** Stored records replay over the air on demand.
**Observable:** ReqHistory downlink (fPort 85) → multiple `Response.HistoryFrame` uplinks on
fPort 85 with `frame_index/frame_count/t0_unix/interval_s/present/samples`.

**Prompt for Claude:**
> Ensure several records are stored (let it sample for a bit, or check `history count`). Send a
> ReqHistory command on fPort 85 (real downlink via TTS MCP, or local `ats cmd lrw <hex>` in a
> debug build). Confirm the device streams the records back as one or more fPort 85
> `Response.HistoryFrame` uplinks. Decode at least one frame and confirm `frame_count`,
> `t0_unix`, `interval_s`, the `present` mask and the packed samples reconstruct the records seen
> via `history read`.

- [ ] Pass

### H6b — ReqHistory replay at a high data rate (large-payload regression guard, #C1)

**Goal:** The replay's per-frame staging buffer is sized to the DR payload budget, not a stale
fixed bound — a prior bug (`HISTORY_SAMPLES_MAX` fixed at 48 B while the real per-frame budget at
higher DRs is 150–220+ B) overran a stack buffer and could hard-fault the device. This scenario
pins that class of regression.
**Observable:** With ADR converged to a high DR (EU868 DR3+, ideally DR5) and ≥15–20 stored
records, `ReqHistory` returns one or more `HistoryFrame`s with **no reset/hard-fault** and the
device stays fully responsive (RTT shell/GetInfo keep working) throughout and immediately after.
**Prompt for Claude:**
> Enable ADR (`config lrw-adr true`, `settings save`) and let it converge to DR3 or higher (check
> `ats radio status`). Accumulate ≥15–20 history records (raise `interval_report` beforehand if
> needed for speed — note this is a **RAM-backend debug build**, so any `settings save` reboot
> wipes accumulated records; do config changes needing a reboot *before* starting the count).
> Send `req_history` covering the whole stored range (`to_unix` must be a valid `uint32` — use
> `4294967295` for "no upper bound", not a JS-native huge number, or the device correctly rejects
> it with `Error{BAD_REQUEST,"integer too large"}` rather than crashing). Confirm: (a) the device
> does not reset (RTT `status`/a shell command still responds immediately before and after), (b)
> the returned frame(s) decode correctly and byte-match `history read`'s records one-for-one
> (temperature/humidity/timestamps). Report the DR used, record count, and frame count.

- [ ] Pass

### H7 — ReqHistory empty window

**Goal:** Requesting an empty range returns a clean error.
**Observable:** `Response.Error` with code `HISTORY_UNAVAILABLE` on fPort 85.

**Prompt for Claude:**
> Clear history (`history clear`) or request a time window with no records, then send ReqHistory.
> Confirm the device replies with a single `Response.Error` whose code decodes to
> `HISTORY_UNAVAILABLE`, and that it does **not** emit empty HistoryFrames.

- [ ] Pass

### H8 — Backend persistence (RAM vs Flash)

**Goal:** Flash/NVS backend survives reboot; RAM backend does not.
**Observable:** With flash backend, `history count` is non-zero after a reboot; with RAM backend
it resets to 0.

**Prompt for Claude:**
> Determine the active history backend (RAM vs flash/NVS) from `history info` and the build
> config. Store some records, note `history count`, reboot (`ats radio reset`), and confirm the
> count behaves as the backend implies — preserved on flash, reset to 0 on RAM. Report which
> backend is active and the observed behavior.

- [ ] Pass

### H9 — Pressure / illuminance / orientation / accel channels (#311, #430)

**Goal:** the barometer pressure, light-sensor illuminance, accelerometer orientation and
accelerometer motion channels record and read back correctly, gated on their own capability flags
(`cap_barometer`, `cap_light_sensor`, `cap_accelerometer` — the last one gates `accel-orientation`,
`accel-motion` and `accel-count`), and are skipped (not recorded) when the capability is off.
`accel-motion` is momentary: `1` when the accel event counter moved since the previous record.
**Observable:** `history sensors` lists the channels; enabling them + capturing records values
consistent with a live sensor read; disabling the capability drops the channel from the recorded
columns (it stays in `history-channels`).

**Prompt for Claude:**
> Use a build with `CONFIG_LIS2DH=y` (the debug variant drops the accelerometer, #395). Confirm the
> board's `cap_barometer`/`cap_light_sensor`/`cap_accelerometer` are on (`config` shell or
> `get_config`). Run `history sensors` and confirm `pressure`, `illuminance`, `accel-orientation`,
> `accel-motion`, `accel-count` are listed and available. Enable them (`history sensors pressure
> on`, etc.), `history capture` twice (move the board in between), then `history read` and confirm
> the printed values are plausible (pressure ~950–1050 hPa, illuminance a small non-negative
> number, orientation 1–6, `accel-motion` absent in the first record then 0/1, `accel-count` a
> non-negative count) and roughly match `ats sensors sample`. Then flip `cap_accelerometer` off via
> `config` + `settings save`, and confirm the accel columns are gone from `history info` (buffer
> restarted, no crash, no stale values) while `config history-channels` still lists them.
> Report all observations.

- [ ] Pass

---

## Alarms

> **Alarms are dynamic rules** in 16 fixed rule entries (`0…15`). Each rule targets a **channel**
> of a sensor **slot** (#430): `mb` = motherboard, `s1`…`s4` = 1-Wire slots; `sensor types [<type>]`
> lists every type's channels with their kind (threshold / state / rate). Arm/change/clear rules
> locally with the `alarm` shell command (`alarm set <rule> <slot> <channel> <key> <value>...`,
> `alarm new <slot> <channel> ...`, `alarm clear <rule>|all`, `alarm list`), or over the air with
> **SetParam** writing the config parameter `alarm_<rule>` (a packed 18-byte rule as hex: flags,
> slot, channel, sensor_type, from, to, then float32 LE lo, hi, dwell) — the same message works on
> **fPort 85 (LoRaWAN)** and **NFC**. There are no per-source `*-notify-*` flags or `*_alarm_*`
> config keys any more, and no separate `AlarmRule`/`ReqAlarmRules` commands. See
> `doc/version 2.0.md` (sensor channel model) for the channel registry, the kinds and the rule
> layout. A rule written for another sensor type than the slot now holds is **stale**: kept,
> listed as `STALE`, never evaluated. `alarm-limit` (rate-limit) still applies globally.
>
> **#348: `dwell` is a per-rule dwell/hold duration in seconds** (THRESHOLD rules: a hysteresis in
> the channel's units since v2.0.0, see A1) —
> `alarm-notif-time` and the illuminance-only `alarm-light-confirm-delay` config keys are gone.
> `dwell` behaves differently per kind (see `doc/version 1.4.md` §7 for the full per-kind
> description); the scenarios below (A1, A3, A5, A6) each call out what `dwell` does for that kind
> and give a concrete recipe to observe it, including the "canceled by an early revert" case that a
> naive check-once-at-expiry implementation would get wrong.
>
> **Shell syntax:** `alarm new <slot> <channel> <key> <value>...` / `alarm set <rule> <slot>
> <channel> <key> <value>...` — `<slot>` is `mb` or `s1`…`s4`, `<channel>` a channel name of the
> slot's type (e.g. `temperature`, `hall-left-state`) or its number. The kind comes from the
> channel; the keys are `lo`/`hi`/`dwell` (threshold), `from`/`to`/`dwell` (state) and `hi`/`dwell`
> (rate), e.g. `alarm new mb temperature lo 0 hi 20 dwell 1`. A 1-Wire slot needs its
> `sensorN-type` set first (the rule records that type).
>
> **Bench tip — testing alarms without a network join:** the alarm-poll loop in the main
> application only runs while the LoRaWAN state is HEALTHY, so on a device that hasn't joined (or
> has dropped to RECONNECT) `alarm new`/`alarm set` + the local **`alarm poll`** command (force a
> sample + one evaluation pass now) still fully exercises rule activation — check the result via
> `alarm list` (shows `active=0/1`) or a local `GetInfo` (`ats cmd lrw 08032200`, works without a
> radio session) and read its `active_alarms`/`device_status_flags`. This decouples alarm-engine
> correctness from LoRaWAN connectivity entirely — useful when the bench gateway is congested or
> the device is mid-rejoin.

### A1 — Threshold alarm (onboard temperature): band + hysteresis

**Goal:** Leaving the `[lo, hi]` band raises an alarm immediately (no time delay). `dwell` is a
hysteresis in °C (v2.0.0, `version 2.0.md` §56): a HIGH alarm clears only below `hi - dwell`, a LOW
alarm only above `lo + dwell`; a value hovering at the limit gives one alarm, not one per sample.
**Observable:** AlarmReport on fPort 3, slot `mb`, channel `temperature`, edge + side
(LO/HI); RTT alarm log; red LED while active.

**Prompt for Claude:**
> Set `interval-sample` short (e.g. 5 s, note the old value). Arm `alarm set 0 mb temperature lo <lo>
> hi <hi> dwell <d>` with bounds near the current room temperature and `d` around 1 °C; confirm with
> `alarm list`. Then, in order: (1) push the sensor past `hi` — confirm the AlarmReport fires on the
> first sample above it, with slot `mb`/channel `temperature` and side HI; (2) let it cool to between
> `hi - d` and `hi` — confirm the alarm **stays active** and no deactivate is sent; (3) cool below
> `hi - d` — confirm the deactivate AlarmReport. Also confirm `dwell` larger than `hi - lo` is
> rejected. Decode and report the events with the values; restore `interval-sample`.

- [ ] Pass

### A2 — Threshold alarms: humidity / pressure / 1-Wire slots

**Goal:** The other analog channels behave like temperature (immediate activation, clear past the
hysteresis).
**Observable:** AlarmReport fPort 3 with the matching slot/channel and side.

**Prompt for Claude:**
> For each present analog channel (`mb` humidity/pressure, and the 1-Wire slots s1…s4 per their
> type — dallas `temperature`, machine-probe `temperature`/`temperature-aux`/`humidity`), arm
> `alarm set <i> <slot> <channel> lo <lo> hi <hi> [dwell <hysteresis>]`, stimulate a crossing and
> its return past the hysteresis, and confirm an AlarmReport on fPort 3 with the correct slot/channel (and `sensor_type`
> for a 1-Wire slot) and LO/HI side Summarize per channel; mark any sensor not
> fitted as N/A.

- [ ] Pass

### A3 — Binary alarm: Hall (state edge & level, with confirm + hold)

**Goal:** A `state` rule with `dwell > 0` requires the transition (edge) or the target state (level)
to persist for `dwell` seconds before it fires; an edge that fires then also **holds** the alarm
active (and blocks re-arming) for that same `dwell`. `dwell = 0` reproduces the old immediate
behavior. Level deactivation is always immediate.
**Observable:** AlarmReport fPort 3, slot `mb`, channel `hall-left-state`/`hall-right-state`.

**Polarity (#352):** `state 1` = magnet **present**, `state 0` = magnet **absent** —
`ats sensors sample`/`alarm poll` reading `hall_left=1` while no magnet is applied (or `=0` while
one is) is a regression of the double-inverted-`GPIO_ACTIVE_LOW` bug this issue fixed.

**Prompt for Claude:**
> First confirm the raw polarity: `ats sensors sample` with no magnet must show `hall_left=0`, and
> `=1` only while a magnet is held against it. Then arm an **edge** rule with a confirm+hold
> window, `alarm set 0 mb hall-left-state from 0 to 1 dwell 5` (fires on 0→1, 5 s confirm+hold) and confirm with
> `alarm list` it reads `0->1 (edge) dwell=5.00`. Ask me to briefly tap the magnet on and off within
> less than 5 s — confirm **no** AlarmReport fires (the confirm was interrupted). Then ask me to
> apply the magnet and hold it past 5 s — confirm one AlarmReport fires roughly 5 s after the raw
> transition, i.e. when the magnet is **applied**, not removed, and that reapplying the magnet
> within the next 5 s produces **no** second report (holding/re-arm-blocked). Then arm a **level**
> rule `alarm set 0 mb hall-left-state from 1 to 1 dwell 5` (`1->1 (level) dwell=5.00`) and confirm it only activates
> after the magnet has been present continuously for ~5 s, and clears immediately on removal.
> Report all four checks with timing.

**Reverse direction (edge on removal, `alarm set 0 mb hall-left-state from 1 to 0 dwell 5`):** symmetric to the
`0→1` case above — confirmed to fire ~5 s after the magnet is removed (not reapplied), with the
same early-revert-cancel on a quick remove+reapply within 5 s. Worth testing explicitly at least
once, not just assuming symmetry: a bounce-prone reed switch has different release vs. close
mechanical characteristics, and a **falling** edge gives no counter-increment tell (the hall
counter only counts rises), so `ats sensors sample`'s `active` field, not the counter, is the only
way to confirm the physical transition actually settled before timing the dwell.

- [ ] Pass

### A4 — Binary alarm: Input A/B (state)

**Goal:** Input edges/levels raise `state` alarms (same confirm/hold model as A3).
**Observable:** AlarmReport fPort 3, slot `mb`, channel `input-a-state`/`input-b-state`.

**Polarity (#352):** `state 1` = input **asserted** (shorted to GND), `state 0` = input **idle** —
same fix/regression check as A3's hall polarity note.

**Prompt for Claude:**
> With PIR disabled (shared pins), confirm `ats sensors sample` shows `input_a=0`/`input_b=0` idle,
> and `=1` only while shorted to GND. Then arm `alarm set <i> mb input-a-state from 0 to 1 [dwell <s>]`
> (and `input-b-state`). Toggle each input (past `dwell` if set) and confirm AlarmReports on fPort 3
> with channel `input-a-state`/`input-b-state` fire on **assertion**, not release. Report results.

- [ ] Pass

### A5 — Momentary alarm: PIR / accel (state one-shot, #150) — dwell as hold/re-arm only

**Goal:** PIR and accel `state` alarms fire **immediately** on each pulse (nothing to debounce —
the sensor already reports a discrete event, not a raw level) and then use `dwell` purely as the
hold/re-arm window: a further pulse within `dwell` seconds of the last is suppressed. `dwell = 0` re-
arms on the very next poll.
**Observable:** AlarmReport fPort 3, slot `mb`, channel `pir-motion`/`accel-motion`, edge ACTIVATE; one
report per pulse, suppressed for `dwell` seconds, then re-armed; a motion burst is flood-suppressed
(no permanent latch).

**Gotcha (accel):** `cap-accelerometer true` alone is not enough — `accel-motion-sensitivity`
defaults to `off` and must also be set (`low`/`medium`/`high`) for the LIS2DH12 any-motion
interrupt to fire at all; both need `settings save` + reboot (deferred init). A real shake
produces many rapid any-motion interrupts (the `accel-motion` counter jumps by dozens per shake) —
only the first activates, confirming the rest are correctly hold-suppressed, not each attempting
its own fire.

**Prompt for Claude:**
> Enable the sensor (`config cap-gpio-mode pir` / `cap-accelerometer true` **and**
> `accel-motion-sensitivity medium`, save). Arm
> `alarm set 0 mb pir-motion from 0 to 1 dwell <dwell>` (or `accel-motion`, note the value) — an
> edge rule here is a one-shot with a dwell hold (`from 1 to 1` is the motion state, AT-ALM-12). Ask me to trigger motion repeatedly; confirm the FIRST
> pulse fires an AlarmReport immediately (no confirm delay, unlike A1/A3), that reports within
> `dwell` seconds of it are suppressed, that it re-arms and fires again once `dwell` has elapsed, and
> that a sustained burst produces only periodic reports (not a flood, not a stuck `active`). Report
> the cadence against the configured `dwell`.

- [ ] Pass

### A6 — Count / rate alarm (hall / input) — dwell as hold/re-arm

**Goal:** A rate rule on a counter channel fires when it exceeds the per-interval rate, then holds/re-arm-
blocks for `dwell` seconds (same role as A5). `dwell = 0` re-arms on the next report interval.
**Observable:** AlarmReport fPort 3, slot `mb`, channel `hall-left-count`/`hall-right-count`/
`input-a-count`/`input-b-count`.

**Gotcha:** `interval_report` has a hard shell-enforced minimum of 60 s (`config interval-report`,
`cmd_int` min=60) — it cannot be shrunk for a faster manual test cycle, so each rate-window
iteration costs a real 60+ s wait. Also: re-arming a rule via `alarm clear all` immediately
followed by `alarm new <same slot+channel>` does **not** reset the runtime dwell/window
state — `rt_sync()` only resets on a rule change, and nothing re-syncs while the
rule is briefly absent — so a "fresh" rule can silently inherit a stale window baseline from the
previous test run. Insert an `alarm poll` **between** `alarm clear all` and `alarm new` to force a
true reset before timing a fresh window.

**Prompt for Claude:**
> Arm `alarm new mb hall-left-count hi <N> dwell <dwell>` (small N, note both values; `alarm list` shows
> `rate>=N/interval dwell=…`) — if re-arming an existing rate rule, `alarm clear all` then
> `alarm poll` then `alarm new` (not `clear` immediately followed by `new`, see gotcha above).
> Ask me to pulse the hall sensor more than N times within a report interval and confirm an
> AlarmReport on fPort 3 for that slot/channel, then confirm a second over-rate interval
> within `dwell` seconds of the first does **not** produce a second report while one after `dwell`
> has elapsed does. Report the result.

- [ ] Pass

### A7 — Set & read alarms over LoRaWAN & NFC (SetParam / GetParam)

**Goal:** Alarm rules are written/read as `alarm_<i>` config parameters over both transports
(native protobuf bytes, not hex strings on the wire).
**Observable:** `set_param.alarms.alarm_<i>` arms a rule (Ack); `get_param.alarms_field=[54+i]`
returns the packed rule in `config_dump`; `alarm list` matches; identical behaviour on fPort 85
and NFC.

**Prompt for Claude:**
> Author a SetParam with `decoder.js encodeDownlink` setting e.g. `alarm_0` to a packed 18-byte `mb`
> temperature rule (hex, e.g. `0300000100000000a0400000f0410000803f` = lo 5, hi 30, dwell 1), send it over LoRaWAN (fPort 85), and confirm an Ack and that `alarm list`
> shows the rule. Then GetParam `alarms_field:[54]` and confirm the returned hex matches what was
> set. Repeat the SetParam over NFC and confirm the same result. Report both transports.

- [ ] Pass

### A8 — Change / delete / deactivate a rule

**Goal:** A rule can be overwritten, cleared, and disabled-without-losing-its-definition.
**Observable:** Overwriting `alarm_<i>` changes the rule; `alarm clear <i>` (or `alarm_<i>` = 36
zero hex chars) removes it; a packed rule with flags = present-only (enabled bit clear, e.g.
`01…`) keeps the rule listed with `en=0` and is **not** evaluated. Since the 2026-08-18
final-review fix, clearing/disabling/editing a rule whose latch is currently ACTIVE also emits
the matching fPort-3 deactivate edge on the next poll (previously the activate was left
dangling for edge-pairing backends).

**Prompt for Claude:**
> Using rule 0: (1) **change** it — `alarm set 0 mb temperature lo 0 hi 10 dwell 5` then re-set to
> `lo 5 hi 30 dwell 5`, confirm `alarm list` reflects each. (2) **deactivate** it over SetParam by writing
> `alarm_0` with the same rule but flags `01` (present, not enabled); confirm `alarm list` shows
> `en=0` and that crossing the bound raises **no** alarm. (3) **delete** it (`alarm clear 0`, or
> SetParam `alarm_0` = all zeros); confirm the rule disappears from `alarm list`. Report all three.

- [ ] Pass

### A9 — Multi-level (two rules, same slot + channel)

**Goal:** Several rules may target the same `(slot, channel)` independently (e.g. a warning
band and a critical band), each latching/reporting on its own.

**Prompt for Claude:**
> Arm two `mb temperature` rules — rule 0 a wide "warning" band and rule 1 a tighter "critical"
> band (note both). Stimulate crossings into each band and confirm each rule raises its own
> AlarmReport independently (the `rule` field distinguishes them) and clears independently.
> Report.

- [ ] Pass

### A10 — AlarmReport structure

**Goal:** AlarmReport fields are well-formed.
**Observable:** `base_time`, `total`, `events[]` with `rule`, `slot`, `channel` (+ `sensor_type`
for a 1-Wire slot), `edge`, `type`, `rel_s`, and optional `value` scaled by the channel's wire
scale (×100 temperature, ×2 humidity, ×10 pressure, ×1000 voltage; see `sensor types`).

**Prompt for Claude:**
> Capture any AlarmReport on fPort 3 and fully decode it. Confirm `base_time` and `total` are
> sensible, each event has a valid `rule`/`slot`/`channel`/`edge`/`type`/`rel_s`, threshold events
> carry `value` scaled by the channel's wire scale, and that no more
> than 8 events appear per frame. Report the decoded structure.

- [ ] Pass

### A11 — Alarm rate-limiting

**Goal:** `alarm_limit` throttles uplinks while still latching events.
**Observable:** First alarm sends immediately; subsequent within the window are batched/suppressed
on the air (LED + counters still update); RTT `Alarm uplink rate-limited; next batch in <N> s`.

**Prompt for Claude:**
> Set `alarm_limit` to a small non-zero window (note the value). Trigger several alarms in quick
> succession. Confirm the first produces an immediate fPort 3 uplink, further ones within the
> window are batched (RTT shows `Alarm uplink rate-limited; next batch in <N> s`) and arrive
> together when the window closes, and that the LED/counters still reflect every event. Report the
> observed batching.

- [ ] Pass

### A12 — Event LED (orange, commissioning-only diagnostic)

**Goal:** The orange event LED is a **separate, commissioning-only** indicator, distinct from the
red alarm-active blink (see A14) — it fires on every discrete input activation/release regardless
of whether any alarm rule is armed for that source, and only during the first hour after boot. It
is driven by fixed firmware constants, not by any config parameter (in particular, **not** by
`dwell` or the removed `alarm-notif-time`).
**Observable:** A short green→orange (activation) or orange→green (release) two-colour sequence
(orange = red+green together, ~50 ms per phase) on any discrete source event (hall/input/pir/accel,
independent of whether an alarm rule exists for it); rate-limited to at most one sequence per
~500 ms; stops firing entirely once uptime exceeds 60 minutes.

**Prompt for Claude:**
> Within the first few minutes after a fresh boot, toggle a hall or input line (no alarm rule
> needs to be armed) and confirm a brief green-then-orange blink on activation and orange-then-
> green on release, each phase ~50 ms. Toggle it rapidly a few times and confirm bursts faster than
> ~500 ms apart are rate-limited to one sequence. Then — this part takes time, only if asked — wait
> past 60 minutes of uptime and confirm the same toggle produces **no** blink anymore. Report all
> three observations, and confirm this sequence is independent of any `dwell` value on an alarm rule
> for that source (see A14 for the *other*, alarm-driven red blink).

- [ ] Pass

### A14 — Red alarm-active LED tracks the latch, not a separate timer

**Goal:** Unlike A12, the **red** alarm LED has no timer of its own — the main loop blinks it red
on every ~3 s poll for as long as `app_alarm_poll()` reports any rule `active`. Post-#348, "how
long the red blink appears to hold" for a given rule is now entirely a function of that rule's own
`dwell` (via the dwell-before-activate delaying the start, and the hold/re-arm delaying the end for
edge/momentary/count kinds) — there is no independent LED hold duration to configure.
**Observable:** Red blink starts only once a rule's `active` latches (after any configured dwell)
and stops the poll cycle after `active` clears (after any configured hold), tracking `alarm list`'s
`active=` column throughout.

**Prompt for Claude:**
> Arm a momentary rule with a several-second `dwell`, e.g. `alarm set 0 pir state 0 1 8`. Trigger one
> pulse and, in parallel, watch both the red LED and repeated `alarm list` output. Confirm the red
> blink starts immediately (momentary sources have no dwell) and `alarm list` shows `active=1`,
> then confirm both the blink and `active=1` persist for ~8 s and clear together (not
> independently) once the hold elapses. Repeat with a threshold rule that has a hysteresis (e.g. A1's
> slot 0) and confirm the red blink starts with the first sample past the bound and keeps going
> until the value is back past the hysteresis. Report the correlation between the
> LED, `alarm list active=`, and the configured `dwell` in each case.

- [ ] Pass

### A13 — Dual uplink per edge & `alarm-limit = 0`

**Goal:** An alarm edge produces an immediate fPort 2 telemetry **and** a delayed fPort 3 batch;
`alarm-limit = 0` disables windowing.
**Observable:** With `alarm-limit > 0`: first edge → immediate fPort 2, then fPort 3 AlarmReport at
window end; `truncated`/`total` correct when events exceed the carried list. With `alarm-limit = 0`:
each edge sent immediately as its own one-event fPort 3 frame, fPort 2 not rate-limited
(`doc/version 1.4.md` §3, §7).

**Prompt for Claude:**
> With `alarm-limit` set to e.g. 20 s, trigger one alarm edge and confirm the network server shows
> an **immediate fPort 2** telemetry on the first edge, followed by the **fPort 3** AlarmReport
> ~20 s later. Fire many edges in the window and confirm `total` counts them all and `truncated`
> is set if more than ~8 are carried. Then set `alarm-limit = 0`, trigger edges, and confirm each
> edge is sent immediately as its own single-event fPort 3 frame with no fPort 2 rate-limiting.
> Report both modes.

- [ ] Pass

---

## Config / Remote control

### C1 — SetParam

**Goal:** A parameter set over the air is acknowledged and staged.
**Observable:** `Response.Ack` on fPort 85; staged value readable via `config`.

**Prompt for Claude:**
> Send a SetParam command (fPort 85) changing one parameter (e.g. `interval_report`) — real
> downlink via TTS MCP, or `ats cmd lrw <hex>` in a debug build. Confirm a `Response.Ack` and that
> the staged value is reflected by the corresponding `config` shell read. Report old vs new.

- [ ] Pass

### C2 — Staged config + commit

**Goal:** Changes commit only on `save=true` / SettingsSave.
**Observable:** Staged changes survive only after commit + reboot; `Response.Ack`.

**Prompt for Claude:**
> Send SetParam **without** save and confirm the change is staged but not yet persisted. Then send
> SetParam with `save=true` (or a SettingsSave command). Confirm a `Response.Ack`, that the device
> persists and reboots, and that the new value survives the reboot (read back via `config`). Report
> the before/after across the reboot.
>
> **Negative check:** stage a SetParam **without** `save=true`, then trigger a **plain `reboot`**
> command (not SettingsSave, not a save-triggering command like `device_reset`). Confirm the
> staged value has **reverted** to the last genuinely-saved value after the reboot — a plain
> reboot must not accidentally commit an unsaved stage.

- [ ] Pass

### C3 — GetParam

**Goal:** Specific fields can be queried.
**Observable:** `Response.ConfigDump` on fPort 85 containing the requested fields.

**Prompt for Claude:**
> Send a GetParam for one or two specific config fields (fPort 85). Confirm the device replies with
> a `Response.ConfigDump` containing exactly those fields and that the values match the shell
> `config` reads. Report the decoded dump.

- [ ] Pass

### C4 — GetConfig (paginated)

**Goal:** Full config dumps across pages.
**Observable:** Multiple `Response.ConfigDump` frames, page N of M.

**Prompt for Claude:**
> Send a GetConfig command (fPort 85). Confirm the device returns the full config as one or more
> paginated `Response.ConfigDump` frames (page index/count present and consistent) and that the
> pages reassemble into a complete config. Report the number of pages.

- [ ] Pass

### C5 — Config validation

**Goal:** Bad commands are rejected with a useful error.
**Observable:** `Response.Error` with a code (1 BAD_REQUEST, 2 OUT_OF_RANGE, 3 NOT_READY,
4 HISTORY_UNAVAILABLE, 5 UNSUPPORTED_FIELD, 6 PERSIST_FAILED), an optional `fault_field`, and a
`detail` string (`doc/version 1.4.md` §1).

**Prompt for Claude:**
> Send a SetParam with a deliberately invalid value (out of range) for a known-bounded field.
> Confirm the device replies with a `Response.Error` whose code decodes to `OUT_OF_RANGE` (2), whose
> `fault_field` points at the offending field, with a `detail` string, and that the config is
> **not** changed. If easy, also provoke an `UNSUPPORTED_FIELD` (5) by addressing an unknown field
> and a `BAD_REQUEST` (1) with a malformed payload, and report each code/`fault_field`/`detail`.

- [ ] Pass

### C6 — ForceSend

**Goal:** ForceSend triggers an immediate telemetry uplink.
**Observable:** `Response.Ack` then an fPort 2 Telemetry shortly after.

**Prompt for Claude:**
> Send a ForceSend command (fPort 85). Confirm a `Response.Ack` and that an fPort 2 Telemetry
> uplink follows promptly (outside the normal interval). Report the latency from command to uplink.

- [ ] Pass

### C7 — ResetCounters

**Goal:** Counters can be zeroed remotely.
**Observable:** `Response.Ack`; selected hall/input counters reset to 0 in next telemetry.

**Prompt for Claude:**
> Note current hall/input counters via `ats sensors sample`. Send a ResetCounters command (fPort
> 85), optionally selecting specific counters. Confirm a `Response.Ack` and that the selected
> counters read 0 afterward (shell and next fPort 2 telemetry), while unselected ones are
> untouched. Report which reset.

- [ ] Pass

### C8 — Config shell round-trip

**Goal:** `config` get/set works for the parameter set.
**Observable:** `config <param>` reads; `config <param> <value>` sets; value persists after
`settings save`.

**Prompt for Claude:**
> Pick a few representative `config` parameters across categories (lrw-*, interval-*, alarm-*).
> For each: read it, set a new value, read it back to confirm the change, then `settings save` and
> reboot and confirm it persisted. Report each round-trip. Restore original values at the end.

- [ ] Pass

### C9 — Counter persistence across power loss (#49)

**Goal:** Hall/input pulse totalizers survive a reboot/power loss, are backed up at the
`interval_sample` cadence, and do so independently of the LoRaWAN join state.
**Observable:** After a reboot **without** `settings save`, the counters resume from their last
periodically-saved value (not zero).

**Prompt for Claude:**
> Enable a hall (or input) counter. Set `interval-sample` short (e.g. 30 s) and `interval-report`
> long (e.g. 900 s), then `settings save`. Note the baseline counts. Ask me to generate some pulses,
> then read the new RAM counts. Wait one `interval_sample` for the periodic backup, then reboot the
> device **without** `settings save` (`ats device reset`) to simulate a power loss. Confirm the
> counts persisted (≈ the pre-reboot value, not reset to ~1) — this proves the backup ran at the
> sample cadence, decoupled from the long report interval. On a device with DevEUI all-zero
> (LoRaWAN disabled) this also proves join-independence. Then `ats sensors reset`, wait one
> `interval_sample`, reboot without save again, and confirm the zeroed value persisted (the dirty
> flag handles decrements too). Restore `interval-sample`/`interval-report` at the end.

- [ ] Pass

### C10 — Read LoRaWAN keys back over NFC only (#162)

**Goal:** The LoRaWAN crypto keys (`nwkkey`/`appkey`/`nwkskey`/`appskey`) are readable over the
encrypted NFC channel but never over LoRaWAN.
**Observable:** A `GetParam`/`GetConfig` selecting a key returns it when sent over NFC; the same
request over a LoRaWAN downlink comes back with the key **omitted**. `secret_key` is never returned.

**Prompt for Claude:**
> Provision known LoRaWAN keys. Over a **LoRaWAN downlink**, send a `GetParam` selecting `nwkkey`
> (and `appkey`) and confirm the `config_dump` response does **not** contain them (and `GetConfig`
> never includes them on any page). Then over **NFC** (Manager-App, encrypted) send the same
> `GetParam` and confirm the keys come back with the provisioned values. Confirm `secret_key` is
> never returned on either transport. (LRW omission is also covered by the native_sim unit test
> `test_get_param_keys_nfc_only`; this is the on-air / NFC confirmation.)

- [ ] Pass

---

## Clock / RTC

### K1 — `clock get` before sync

**Goal:** Unset RTC reports clearly.
**Observable:** `clock get` indicates the RTC is not set yet.

**Prompt for Claude:**
> On a freshly booted device that hasn't synced time, run `clock get` and confirm it reports the
> RTC as not set (rather than a bogus time). Report the exact output.

- [ ] Pass

### K2 — `clock set`

**Goal:** Manual time set works.
**Observable:** `clock set <unix>` then `clock get` returns the set time (advancing).

**Prompt for Claude:**
> Run `clock set <unix>` with a current UNIX timestamp, then `clock get` a few seconds later and
> confirm it returns approximately that time and is advancing. Report the values.

- [ ] Pass

### K3 — Network time sync (DeviceTimeReq)

**Goal:** Time syncs automatically on join, and on demand via `clock sync` / ClockSync.
**Observable:** RTT `DeviceTimeReq queued`; after DeviceTimeAns downlink, `RTC synced from
network: unix=<...>`. Per `doc/version 1.4.md` §5 the sync is **requested automatically on join**.

**Prompt for Claude:**
> First verify the automatic path: trigger a fresh join and confirm the device requests time on its
> own (`DeviceTimeReq queued` in the RTT log without any manual command) and eventually logs
> `RTC synced from network: unix=<value>`. Then verify the on-demand path: run `clock sync` over
> the RTT shell (or send a ClockSync command on fPort 85) and confirm the same sync sequence. Then
> `clock get` and confirm it matches real UTC. Report the synced time and which path(s) worked.

- [ ] Pass

### K3b — Network time sync over P2P (`TIME_REQ`)

**Goal:** On P2P the node asks for the time the same way as on LoRaWAN: at a link-up without a
time, by `clock sync`, by a `clock_sync` command and by the weekly re-sync (v1.5 §34).
**Observable:**
- RTT `Network time requested (TIME_REQ)`.
- Then a `TX type … confirmed time-req` uplink and an `Ack (counter …) … [time]`.
- Then `RTC synced from network: unix=<...>`.
- The next fresh confirmed uplinks drop `time-req`.

**Prompt for Claude:**
> On a paired P2P node, reboot with RTT attached (`ats device reboot`). Confirm the first
> confirmed uplink carries `time-req` and the Ack's `[time]` sets the RTC, with no command. Wait for
> the next confirmed frames and confirm they have no `time-req`.
>
> Run `clock sync` and confirm the next report goes `confirmed time-req` even though no link
> check is due, and that the time lands. `clock get` must match real UTC.
>
> For the weekly path, flash a HIL-only build with `RESYNC_PERIOD_SEC` shortened. Confirm
> `Periodic time re-sync` repeats the same sequence at that period.

- [ ] Pass

### K4 — `unix_time` in GetInfo

**Goal:** Synced time surfaces in GetInfo.
**Observable:** `Response.Info.unix_time` is non-zero and matches real time after sync.

**Prompt for Claude:**
> After a successful time sync, send GetInfo (fPort 85) and confirm the decoded `Response.Info`
> has a non-zero `unix_time` matching real UTC (before sync it should be 0). Report both states if
> you can capture them.

- [ ] Pass

### K5 — History timestamps

**Goal:** Records carry real wall-clock time after sync.
**Observable:** `history read` timestamps are real UNIX times (not uptime) once RTC is synced.

**Prompt for Claude:**
> After syncing the clock, let a few records accumulate, then `history read` and confirm the
> record timestamps are real UNIX times consistent with the synced clock (not boot-relative
> uptime). Report a couple of timestamps.

- [ ] Pass

### K5b — Off-cadence triggers never disturb the history interval (regression guard, #H1)

**Goal:** History captures only on the fixed `interval_report` cadence — an ad-hoc trigger
(alarm uplink, `force_send`, `sample`) must sample and send but must **not** append an extra
history record or shift the cadence timer, since replay reconstructs each record's time as
`base + ordinal * interval_report` with no per-record timestamp on the wire.
**Observable:** `history count` is unchanged immediately after firing several off-cadence
triggers mid-interval, and the next periodic record still lands exactly `interval_report` seconds
after the previous one (no skip, no extra entry, no skew) — checked over several consecutive
intervals, not just once.
**Prompt for Claude:**
> Let 2–3 records accumulate on a known cadence and note `history read`'s timestamps. Mid-way
> through the next interval, fire `force_send` and `sample` two or three times in quick
> succession (`ats cmd lrw <hex>` locally, or real downlinks). Immediately re-check `history
> count` — it must be unchanged. Wait for the next periodic tick and confirm it lands exactly
> `interval_report` seconds after the prior record (not early, not skewed). Repeat once more to
> confirm the cadence holds over multiple intervals despite the interleaved triggers. Report the
> full timestamp sequence.

- [ ] Pass

### K6 — Set RTC over NFC (`clock_sync` with `unix_time`)

**Goal:** A phone can bootstrap the wall-clock over NFC before/without a network (#107).
**Observable:** A `clock_sync` command carrying `unix_time` sets the RTC and answers with an `info`
response whose `unix_time` matches; `clock get` then returns that time. An out-of-range epoch is
rejected with `error` `BAD_REQUEST` "bad epoch".

**Prompt for Claude:**
> On a freshly booted device that has **not** synced time (so `clock get` reports unset), inject a
> `clock_sync` command with a `unix_time` over the NFC transport. On a debug build use the debug
> shell: `ats cmd nfc 0801620608808bd2bb06` (ClockSync `unix_time = 1735689600`, i.e.
> 2025-01-01T00:00:00Z) — or present an NFC command record from the manager app. Confirm the
> decoded response is an `Info` with `unix_time = 1735689600` (not an `ack`), then `clock get`
> returns ~that time and is advancing. Finally inject an out-of-range epoch (e.g. `unix_time = 1`)
> and confirm the response is `error` code 1 (BAD_REQUEST) with detail "bad epoch", and the RTC is
> left unchanged. Report all three results.

- [x] Pass — HW-verified 2026-06-16 (debug build, RTT shell). Fresh boot `RTC not set yet`; NFC
  `clock_sync{unix_time}` set the RTC and `clock get` returned/advanced it (3×); out-of-range
  `unix_time=1` was rejected, RTC left at ~2026 (no jump to 1970).

---

## NFC

### N1 — NFC configuration over the mailbox: `set_param` + save (v1.5.0 #414)

**Rewritten for v1.5.0 (#414).** The v1.4.0 NDEF config tag (`application/vnd.hardwario.sticker-config.v1`,
"SAVE" action, ~10 yellow blinks) is gone: a phone configures the unit with encrypted `set_param`
commands over the mailbox (N6), one tap for the whole batch.

**Goal:** one tap applies and persists a configuration: one or more `set_param` batches, the last
one with `save = true`.
**Observable:**
- Each `set_param` → `ack`. A field not writable over NFC → `Error{NOT_WRITABLE}` with
  `fault_field` (group × 100 + field); an invalid value → `Error{OUT_OF_RANGE}` / `BAD_REQUEST`.
  A rejected batch is rolled back as a whole.
- Without `save` the batch is only staged. Application values and alarm rules are live at once;
  LoRaWAN values need save + reboot (`lrw_join` / `lrw_reset` before that →
  `NOT_READY "unsaved lrw config; save first"`, N5).
- The batch with `save = true` → `ack`, the session ends (deferred action), green + yellow 2 s,
  then save + reboot (~5 s). After the reboot `get_config` over NFC (or `config` on the shell)
  shows the new values.

**Prompt for Claude (phone bench as in N6):**
> Read `interval_report` with `get_config` (or `config interval-report`). Send
> `set_param{application{interval_report = <new>}}` without save (`sticker_mailbox_test.py setparam
> --interval <new>`) → `ack`, and `get_config` already shows the new value. Send it again with
> `save = true` (`--save`) and confirm the `ack`, green + yellow 2 s, then the reboot. After the
> reboot (phone kept on the tag) confirm the value persisted. Negative checks:
> - `set_param{application{vendor_reset_allow = true}}` on the owner channel `0x01` →
>   `Error{NOT_WRITABLE}` (the field is vendor-only, FR-4 / G6a-NFC);
> - an out-of-range value → an error, with the config unchanged.
>
> Restore the original value with save. Report results.

- [ ] Pass

### N4 — NFC channel encryption (`CONFIG_APP_NFC_ENCRYPTION`)

**Rewritten for v1.5.0 (#414).**
**Goal:** by default the mailbox channels `0x01` (owner, `secret_key`) and `0x02` (vendor,
`vendor_token`) are AES-CCM. Only the allow-listed plaintext channel `0x03` works without a key
(`get_basic_info`, `get_claim_info`; #415, N10). A validation build (`=n`) accepts a raw `Command`
on `0x01` (#135). It is debug-only: a release build with it off does not compile. It has no
vendor channel.
**Observable:**
- Default build:
  - a raw (unencrypted) `Command` on `0x01` gets **no reply** (RTT `mb: request rejected`, red LED);
  - the same command sealed with `secret_key` (serial + counter = `nonce_counter` + 1) is answered
    with an encrypted reply;
  - `[0x03] get_basic_info` is answered without a key; any other command on `0x03` →
    `NOT_READY "transport not allowed"`.
- `=n` build:
  - the boot banner `NFC ENCRYPTION DISABLED - VALIDATION BUILD ONLY` appears;
  - a raw `Command` on `0x01` (e.g. `08 03 22 00`, `get_info`) returns a plaintext `Response` on
    `0x01`;
  - any `0x02` frame gets no reply.

**Prompt for Claude:**
> Validation build (`-DCONFIG_APP_NFC_ENCRYPTION=n`, debug):
> - confirm the boot banner;
> - `ats cmd nfc 08032200` → a plaintext `Response.Info`;
> - over the mailbox, send `[0x01] 08 03 22 00` → a plaintext `Response` on `0x01`;
> - a `[0x02]` frame → no reply.
>
> Default build:
> - the same raw `[0x01] 08 03 22 00` → no reply (RTT `mb: request rejected`);
> - the command sealed (`sticker_mailbox_test.py getinfo`) → an encrypted reply that decrypts;
> - `[0x03] get_basic_info` (`basicinfo`) → answered without a key.
>
> Report all results.

> Note: the nonce construction and anti-replay are covered by **N8**, the plaintext allow-list by
> **N10**.

- [ ] Pass

### N5 — LoRaWAN reset & forced join over NFC (#109, v1.5.0 mailbox)

**Rewritten for v1.5.0 (#414).**
**Goal:** a phone can finish commissioning without a shell / J-Link: LoRaWAN `set_param` + save
(N1) → `lrw_reset` → `lrw_join`, all over the mailbox.
**Observable:**
- `lrw_join` (id 17, `08 01 8a 01 00`):
  - `ack`, then a fresh join with no reboot (`ats radio status`);
  - the session ends on the deferred action and the firmware resumes the field-present hold, so
    the phone re-enables `MB_EN` (~1 s retry) and carries on in the same tap.
- `lrw_reset` (id 16, `08 01 82 01 00`):
  - `ack`, the session ends, green + yellow 2 s, then the LoRaWAN NVM wipe and a reboot;
  - after it, the frame counter and `DevNonce` restart at 0 and the device joins afresh;
  - a phone kept on the tag carries on after the reboot (N6).
- Either one after an unsaved LoRaWAN `set_param` → `NOT_READY "unsaved lrw config; save first"`,
  with nothing executed.
- Both also work as fPort-85 downlinks (the hex above).

**Prompt for Claude (phone bench as in N6):**
> 1. Seal `lrw_join` over `0x01` and confirm:
>    - the `ack`;
>    - RTT `mb: session end (deferred action)`;
>    - a join attempt with no reboot;
>    - that a `get_info` after re-enabling `MB_EN` in the same tap is answered.
> 2. Send `lrw_reset` and confirm:
>    - the `ack` first;
>    - green + yellow 2 s, then the reboot;
>    - `ats radio status` after the reboot shows the frame counter back at 0 and a fresh join.
> 3. Send `set_param{lorawan{adr = <toggled>}}` without save, then `lrw_join` →
>    `NOT_READY "unsaved lrw config; save first"`. Save the batch (or revert it) and repeat.
> 4. Confirm both commands also work as fPort-85 downlinks.
>
> Report results.

- [ ] Pass

### N6 — Mailbox (Fast-Transfer-Mode) command channel (v1.5.0, #313 / #414)

**Rewritten for v1.5.0 (#414).** The mailbox channel removed in v1.4.0 (together with the NFC
firmware-update path) is back as the **only** NFC command channel: the tag holds no NDEF at all
(`doc/version 2.0.md` §18). Supersedes the NDEF-based parts of N1 / N4 / N5 / N8 for v1.5.0.

**Goal:** every interactive NFC command runs through the ST25DV FTM mailbox in **one tap with the
field on**, on Android and iOS alike. The phone bootstraps with the plaintext `get_basic_info`
(serial, `nonce_counter` high-water, config/FW version), then sends AES-CCM commands on channel
`0x01` (owner, `secret_key`) or `0x02` (vendor, `vendor_token`). The session limits hold.
**Observable:**
- Unit unpowered, or read by a generic NFC app: a **blank tag** (no NDEF record).
- Powered unit: `VCC_ON` within ~50 ms of the tap and the phone's `MB_EN` sticks (`MB_MODE=1`).
  `[0x03] get_basic_info` → `0x03 ‖ 0x01 ‖ Response{basic_info}` — identity only, no
  `device_status`. Any other command on `[0x03]` except `get_claim_info` →
  `Error{NOT_READY "transport not allowed"}` (N10).
- `[0x01]` `get_info` with counter = `nonce_counter` + 1 → encrypted `0x01 ‖ Response{info}`,
  ~0.2 s per exchange, dozens of exchanges per hold without an error. `get_config` pages
  (`Response.page_index` / `page_count`) each fit one 256 B frame. `GetInfo` / `W1Scan` page with
  `page` only when they do not fit.
- `[0x02]` vendor `get_info` sealed with `vendor_token` → answered (no response cache on `0x02`).
  A wrong key, a stale counter or an unknown channel byte → **no reply** (red LED, N11).
- Session limits:
  - the session ends 3 s after the last request, or at once when the phone clears `MB_EN`;
  - a deferred action (e.g. `set_param save=true`) ends it right after its reply (RTT
    `mb: session end (deferred action)`);
  - a phone left on the tag without traffic is released after **120 s** (RTT `NFC: field held 120 s
    without mailbox traffic -> releasing the tag`, `VCC_ON` → 0), and the next tap works.
- Boot: NFC starts last, after the whole init chain (~1.2 s after reset, while the boot carousel
  may still play; a tap cuts the carousel short).
  Until then a phone on the tag reads `VCC_ON = 0` and no command is served.
- Reboot with the phone kept on the tag (save / reboot / resets): `VCC_ON` returns ~1.2 s after reset
  and the phone's first request is answered without a lift. RTT shows no `left enabled at boot`.
- A unit whose `MB_MODE` cannot be set reports `MAILBOX_DOWN` (device_status bit 13) and
  `NFC mailbox: UNAVAILABLE` in `ats device info` (production tester).
- The firmware never writes the user EEPROM: after `nfc clear` (debug) all 512 B stay zero.

**Prompt for Claude (phone bench: Pixel + `nfc-proxy-app` over `adb forward tcp:8730`; RTT log for timestamps):**
> Tools in `~/Documents/claude/Scripts/`: `sticker_mailbox_test.py` (single actions: `probe`,
> `basicinfo`, `getinfo`, `loop`, `getconfig`, `setparam`, `hold`, `wrongkey`, …),
> `sticker_mailbox_seq_b.py` (save + reboot with the phone kept on the tag). Keep nfc-proxy in the
> foreground with the screen on: with a locked screen Android hands the next tap to the Manager-App.
> (1) Unit powered off: read the tag with any NFC app → blank, no NDEF. (2) Powered: `probe` →
> `VCC_ON` ≤ 50 ms, `MB_MODE=1`; `basicinfo` → serial + nonce. (3) `loop --loops 30` → 30/30 OK,
> rtt ~0.2 s; `getconfig` → every page ≤ 256 B and `page_count` consistent. (4) A vendor-channel
> `get_info` sealed with the unit's `vendor_token` → answered; `wrongkey` → no reply, nonce unchanged.
> (5) `hold --hold 130` → RTT shows the 120 s release WRN ~120 s after the last exchange, `probe`
> then reads `VCC_ON=0`, and a re-tap works again. (6) `sticker_mailbox_seq_b.py <current
> interval_report>` (same value, so the config does not change): Ack → session end at once, device
> back ~6 s after the Ack (2 s result + NVS save + reboot + ~1.2 s to NFC-up), and the first
> `get_basic_info` after the reboot answered without lifting the phone. With the phone on the tag
> during the boot, `probe` keeps reading `VCC_ON=0` until the init chain is done.
> (7) Debug build, phone removed: `nfc clear`, then `nfc read 0 512` stays all zero after a reboot
> plus some uptime. Repeat (2)–(6) with an iPhone (Manager-App mailbox transport). Report results.

**HIL-verified 2026-09-23 — Android** (`b4c2ee5` debug, SN 2162190413, Pixel 9a + nfc-proxy, RTT
on the bench):
- tap → `VCC_ON` / `MB_EN` in 10–40 ms; `get_basic_info` 64–84 ms; 30× `get_info` in one session,
  average 195 ms, 0 errors;
- the 120 s release came after 120 s + the 500 ms tick, with its WRN (3×, once on a GDB breakpoint);
- save with the phone kept on the tag: device back +5.6 s after the Ack, first `get_basic_info`
  answered +5.9 s (session at uptime 1.2 s);
- on the earlier `3c537cd`, this step exposed the boot-time race fixed in `e2ce024` (RTT
  `left enabled at boot (MB_CTRL_Dyn=0x85)`);
- these timings predate moving NFC to the end of the init chain (#414, 2026-09-24): from then on
  the device is back ~8 s later — re-run (6);
- the stale v1.4 `inf` record was wiped with `nfc clear`, and the EEPROM was still all zero 11 min
  after a reboot.

- [x] Pass — Android (Pixel 9a), 2026-09-23
- [ ] Pass — iOS

### N7 — Provisioning while powered off — REMOVED in v1.5.0 (#414)

**Rewritten for v1.5.0 (#414).** v1.4.0's boot-staged provisioning (#147 / #250) is gone: a
config / command record written to the tag of an **unpowered** unit used to be applied at the next
boot. The mailbox needs the MCU running, and the firmware no longer reads or writes the user EEPROM
on any path (`doc/version 2.0.md` §18 "What is removed"), so configuration and claiming need a
powered device. What remains is a negative check.

**Goal:** nothing written to the tag while the unit is unpowered is ever executed, and an unpowered
unit reads as a blank tag.
**Observable:**
- Unit unpowered: a generic NFC app sees an empty tag (no NDEF). The Manager-App asks for a
  powered device (apps/manager#129) instead of failing on a config error.
- A v1.4-style NDEF `hio.stck:cmd` record (e.g. `set_param` + `save=true`) written while unpowered
  is **not** applied at the next boot: the config is unchanged, the boot shows only the normal
  carousel (no NFC carousel), and RTT has no NFC line about it.
- The record stays on the tag untouched (the firmware neither reads nor clears it) until
  `nfc clear` (debug) or an RF erase wipes it.

**Prompt for Claude (needs a way to remove device power — battery out, J-Link disconnected so SWD cannot back-power it):**
> With the unit unpowered, read the tag with any NFC app → no NDEF record. Write a v1.4-style NDEF
> message carrying an (encrypted) `hio.stck:cmd` `set_param` that changes `interval_report` with
> `save=true` (v1.4 Manager-App, or NFC Tools with the bytes from `sticker_nfc_frame.py`). Power the
> unit on without touching the phone and confirm:
> - `config` (RTT) shows `interval_report` unchanged;
> - the boot shows only the normal carousel;
> - with the phone removed, `nfc read 0 64` (debug) still shows the record.
>
> Wipe it with `nfc clear` and confirm all-zero. On the unpowered unit, confirm the Manager-App
> shows the "power the device" guidance. Report results.

- [ ] Pass

### N8 — NFC crypto hardening: nonce separation, anti-replay, response cache (#179, #184)

**Rewritten for v1.5.0 (#414).** The AES-CCM envelope is unchanged from v1.4.0; only the transport
moved to the mailbox. The counter high-water that the plaintext `hio.stck:inf` record used to
expose now comes from `get_basic_info`.

**Goal:** the encrypted channel never reuses a `(key, nonce)` pair across a request and its
response (#179). The anti-replay counter survives a power-cycle (#184). The counter high-water is
readable without a key, so a phone can resync. A byte-identical retransmission is idempotent via a
response cache.
**Observable:**
- **Direction-separated nonce:** the CCM nonce is `serial ‖ nonce_counter ‖ direction` (9 bytes),
  with direction `0x00` for the request and `0x01` for the response. Request and response carry
  the *same* counter in the header, which is also the AAD, but use different keystreams.
- **Counter via `get_basic_info`:** `[0x03] get_basic_info` field 2 `nonce_counter` is the last
  accepted counter. It tracks the live value (`config nonce-counter`) and is persisted on every
  accepted decrypt, before the command runs.
- **Idempotent retransmission (channel `0x01` only):** re-sending the **byte-identical** frame
  (e.g. the phone never read the reply) replays the cached encrypted reply **without re-running**
  the command. RTT shows `cmd: in_len=… counter=N (cache=N stored=N)` with no `decrypt ok` /
  `handled` after it. The nonce does not advance, and a `set_param` is not applied twice. The
  vendor channel `0x02` has no cache, so a retransmission there is rejected as a replay.
- **Anti-replay window `(stored, stored + 1024]`:**
  - a counter ≤ stored gets no reply (RTT `Nonce counter is not greater than the last used nonce`);
  - a counter > stored + 1024 gets no reply either (`Nonce counter jumps too far ahead`);
  - after a reboot the cache is empty, so even a same-counter retry is rejected and the phone
    resyncs from `get_basic_info` (+1);
  - `lrw_reset`, which reboots at once, cannot be replayed.

**Prompt for Claude — bench / J-Link parts (FW agent):**
> On the default (encrypted) build, over RTT: `ats cmd plain 0801f20100` (`get_basic_info`) and
> note `nonce_counter`. Set `config nonce-counter <N>` to a recognizable value, repeat the
> `ats cmd plain` and confirm it reports `<N>`, then restore the original value. (The wire-format
> contract — golden request/response vectors, direction separation, AAD binding — is also asserted
> by the `tests/nfc_crypto` native_sim suite; the mailbox session paths by `tests/nfc_hw`.)

**Prompt for Claude — round-trip & replay parts (phone bench as in N6):**
> 1. `basicinfo` → `nonce_counter` = s. `getinfo` → the reply decrypts, and `basicinfo` now
>    reports s + 1.
> 2. Seal one frame and send it **twice** byte-identically (`sticker_mailbox_test.mb_exchange(p,
>    0x01, wire)` with the same `wire`), and confirm:
>    - the second reply is identical;
>    - RTT shows no second `decrypt ok` / `handled`;
>    - a `set_param` sent that way is applied once.
> 3. Reboot the unit and send the same frame a third time → no reply. `basicinfo` → resync with
>    s + 2.
> 4. Send a frame at stored + 1025 → no reply.
> 5. Capture a request and its response and confirm neither decrypts with the other's direction
>    byte.
>
> Report results.

- [ ] Pass

### N9 — Reset ladder over the mailbox: `device_reset` / `factory_reset` / `set_secret_key`, reply-before-reboot (#299, v1.5.0 #414)

**Rewritten for v1.5.0 (#414).** The three commands are ordinary AES-CCM `Command`s on the owner
mailbox channel `0x01`. `vendor_reset` uses the vendor channel `0x02`, see G6a-NFC. The v1.4.0 NDEF
handshake is gone: no `hio.stck:ack` record and no ~10 s quiet-field timeout.

**Goal:** `device_reset` (id 8), `factory_reset` (id 23) and `set_secret_key` (id 24,
`SetSecretKey{key = 1}`) run only **after** the phone has had their encrypted `ack`:
1. the firmware writes the reply and waits ≤ 1 s for the phone to read it (`HOST_PUT` cleared);
2. it ends the session and shows **green + yellow 2 s**;
3. only then it runs the action and reboots, even if the phone keeps its field on. Nothing else is
   served in between.

Transport rules: none of the three is accepted as a LoRaWAN downlink (`Error{NOT_READY}`).
`device_reset` is also refused on the vendor channel; `set_secret_key` is also accepted there
(G6a-NFC). `set_secret_key` makes the new key live through the reboot (#322). An all-zero key is
refused with `Error{BAD_REQUEST "zero key"}` — no save, no reboot.
**Observable:**
- RTT `mb: session end (deferred action), N reply(ies), result ok` right after the `ack`, then the
  reboot: 2 s result LED + the NVS save, ~5 s in total.
- A follow-up command sent in the same hold right after the `ack` gets **no reply**: the session is
  over and the action runs first.
- With the phone kept on the tag, the next `get_basic_info` after the reboot is answered once NFC
  is up (~1.2 s after reset, at the end of the init chain). Its `nonce_counter` is **not** reset: every
  tier keeps it.
- `device_reset`: config and alarm defaults are restored. Kept: identity (serial, `secret_key`,
  nonce, claim token + window state, `vendor_token`) and the full LoRaWAN provisioning and session
  (G6).
- `factory_reset`: kept are identity + DevEUI / JoinEUI. The LoRaWAN keys and session reset, the
  counters and the history are cleared (#471), and the device re-joins (G6a).
- `set_secret_key`: the `ack` decrypts under the **old** key. After the reboot, a frame sealed with
  the old key gets no reply (RTT `cmd: decrypt failed`, red LED) while the new key works. The nonce
  is preserved.
- The claim window is unchanged by all three (N10).

**Prompt for Claude (phone bench as in N6; seal frames with `sticker_mailbox_test.py` `Dev.enc(<id>, <body>)` or `sticker_nfc_frame.py`):**
> Before each step, record `get_basic_info` (nonce) and `ats claim status`, and keep the phone on
> the tag throughout.
> 1. `device_reset` (id 8, empty body):
>    - confirm the `ack`, RTT `session end (deferred action)`, green + yellow 2 s, then the reboot;
>    - right after the `ack`, send one more `get_info` in the same hold and confirm it gets no reply;
>    - after the reboot, confirm `get_basic_info` answers with the nonce not reset, config/alarm
>      defaults are restored, `config serial-number` / `radio-deveui` / `secret-key` are unchanged, and
>      the LoRaWAN session is intact.
> 2. `factory_reset` (id 23):
>    - confirm the same ordering, that the LoRaWAN keys/session reset and the device re-joins, and
>      that identity and claim state are unchanged;
>    - send `factory_reset` as a fPort-85 downlink and confirm `Error{NOT_READY}` (never executed).
> 3. `set_secret_key` with an all-zero key: confirm `Error{BAD_REQUEST "zero key"}`, no reboot, and
>    `config secret-key` unchanged.
> 4. `set_secret_key` with a new 16-byte key:
>    - confirm the `ack` decrypts under the old key and the device reboots;
>    - after the reboot, confirm a frame sealed with the old key gets no reply while one sealed with
>      the new key is answered;
>    - restore the bench key the same way.
>
> Report each outcome.

> **v1.4.0 run over the NDEF channel (2026-07-27, #322, for reference):** the command logic still
> holds, only the transport changed.
> - An all-zero key was refused (`BAD_REQUEST "zero key"`, no reboot).
> - A valid rotation acked **first**, under the old key, then cold-rebooted with the new key live.
> - The old key was rejected afterwards (`command rejected: -5`, nonce not advanced), and
>   `nonce-counter` survived the rotation.
>
> The reply-before-reboot sequencing on the mailbox is HW-proven by the `set_param save=true` and
> `claim_active` runs of N6 / N10 (2026-09-23). The command logic is covered by `tests/cmd`
> (`test_deferred_actions`, `test_device_reset_nfc_shell_only`, `test_factory_reset_nfc_shell_only`,
> `test_set_secret_key`, `test_set_secret_key_over_vendor`) and by `tests/nfc_hw`
> (`test_mb_deferred_action_ends_poll_while_field_held`).

> **HW-verified (2026-10-09, debug `418e24ad`, SN 2162190413, J-Link 801053710, PPK2 3000 mV, ChirpStack EU868) — step 2 only:** `factory_reset` over `0x01` → `ack`, RTT
> `session end (deferred action)`, reboot. Afterwards serial / `secret-key` / claim token kept,
> claim window unchanged, LoRaWAN keys zero, `radio-mode off`, history empty. `factory_reset`
> injected as a LoRaWAN Command (`ats cmd lrw 0801ba0100`) → `Error{NOT_READY}`, nothing erased.
> Steps 1, 3, 4 (`device_reset`, `set_secret_key`) not re-run on the mailbox.

- [ ] Pass — v1.5.0 mailbox: step 2 PASS 2026-10-09, steps 1/3/4 pending

### N10 — Claim window: explicit two-state latch (`active`/`done`) + `get_claim_info` (#247, #415)

**Rewritten for v1.5.0 (#415, #414).** The claim window is an explicit two-state latch with **no
automatic behaviour**. The v1.4.0 auto-arm (`unset → pending` on a provisioned token) and the two
implicit closes (RF delete-detection, and any decrypted command #308) are gone. With #414 there is
no `hio.stck:clm` NDEF record either: the token is read with `get_claim_info` over the plaintext
mailbox channel `0x03`.

**Goal:** a provisioned unit is `active` from the factory (NVS default). While `active` it answers
`get_claim_info` with `ClaimInfo{serial_number, claim_token}` (`device_status` bit 17
`CLAIM_ACTIVE` set). The window closes **only** on an explicit `claim_done` (owner command, id 25)
or `ats claim done`, which gives `done`: `get_claim_info` → `NOT_READY "claimed"` and bit 17 = 0.
`claim_active` (id 27, reboots) / `ats claim active` reopen it; `vendor_reset` closes it and wipes
the token (#471); `device_reset` / `factory_reset` leave it alone. The state persists across reboot
and reflash (NVS `clm/state`). Upgrading a v1.4.x unit migrates `unset` / `pending` → `active` and
`consumed` → `done`; any other stored value closes the window (fail-closed, #471). No token
provisioned → `NOT_READY "no claim token"`. `claim_active` answers `ClaimInfo` with the token that
holds after the reboot: `new_claim_token` if given, else the stored one, else (none stored) a new
CSPRNG token (#471).
**Observable:** `ats claim status` reports the state throughout. `get_claim_info` (over `[0x03]`
or `ats cmd plain 0801ea0100`) returns the token or the `NOT_READY` reason. `device_status` bit 17
in the encrypted `get_info` mirrors the window.

**Prompt for Claude:**
> **Shell part.**
> 1. `settings erase`, then `config claim-token <32-hex>` + `config secret-key <32-hex>` +
>    `settings save`.
> 2. After the reboot, confirm:
>    - `ats claim status` → **`active`** (the factory default, no arm step);
>    - `ats cmd plain 0801ea0100` (`get_claim_info`) → `ClaimInfo` with the serial and the token;
>    - `ats cmd plain 08012200` (`get_info`) → `NOT_READY "transport not allowed"` (plain_text is
>      opt-in).
> 3. Reflash (plain `west flash`, no `--erase`) and confirm the state is still `active`.
> 4. `ats claim done` → `done`, and `get_claim_info` → `NOT_READY "claimed"`. Reboot and confirm
>    `done` survives.
> 5. `vendor_reset` (G6a-NFC) → `done`, token wiped: `get_claim_info` → `NOT_READY "claimed"`
>    (#471).
> 6. Send `claim_active` with no token over the owner channel (phone
>    part step 5) → `ClaimInfo` with a **new, non-zero** token; after the reboot `ats claim status`
>    → `active`, `config claim-token` shows that token and `get_claim_info` returns it.
>
> **Phone part (bench as in N6, `sticker_mailbox_seq_led_claim.py` steps 3–7):**
> 1. `get_claim_info` → token.
> 2. Send many authenticated `get_info` and confirm the window **stays `active`**: a decrypted
>    command must not close it.
> 3. `claim_done` → `ack`, then `get_claim_info` → `NOT_READY "claimed"`, and `get_info` shows
>    bit 17 = 0.
> 4. `claim_active` → `ClaimInfo` with the same token (#471), reboot. With the phone kept on the
>    tag, `get_claim_info` → token again.
> 5. After a `vendor_reset` (G6a-NFC): `claim_active` with no token → `ClaimInfo` with a new token;
>    `claim_active` with `new_claim_token` → `ClaimInfo` with that token. Each time the token
>    returned is the one `get_claim_info` gives after the reboot.
>
> Report each outcome.

**HIL-verified 2026-09-23 — phone part** (`b4c2ee5` debug, SN 2162190413, Pixel 9a + nfc-proxy):
- `get_claim_info` → token `0102…10`, after 31 authenticated exchanges in the same run (so decrypted
  commands did not close the window);
- `claim_done` → `ack`, then `NOT_READY "claimed"`, `device_status` = `0x00000000`;
- `claim_active` → `ack`, reboot, device back +6.15 s, and `get_claim_info` → token again;
- no WRN / ERR in RTT.

The shell part (reflash survival, `vendor_reset` reopen) is still to be re-run on v1.5.0.

- [x] Pass — phone part, 2026-09-23
> **HW-verified (2026-10-09, debug `418e24ad`, SN 2162190413, J-Link 801053710, PPK2 3000 mV, ChirpStack EU868, #471 claim flow):**
> - Shell 4: `ats claim done` → `done`, survived a `settings save` reboot.
> - Shell 5 / G6a-NFC: `vendor_reset` → `done`, token wiped.
> - Phone: `get_claim_info` → `NOT_READY "claimed"`; `claim_active` (no token) → `ClaimInfo` with a
>   new random token, reboot, `active`, `config claim-token` = that token; `get_claim_info` → same
>   token; `claim_done` → `ack`, then `NOT_READY "claimed"`; `claim_active` → `ClaimInfo` with the
>   **same** token; `claim_active{new_claim_token}` → `ClaimInfo` with that token, persisted.
> - Shell 6 via `ats cmd` inject: `ClaimInfo` with a new token. The inject does not run the deferred
>   save/reboot, but the token is staged into config and a later `settings save` persists it.
> - Not re-run: shell 1–3 (erase / reflash survival), phone 2 (many `get_info`).

- [x] Pass — #471 claim flow (shell 4–6, phone 1, 3–5), 2026-10-09
- [ ] Pass — shell part 1–3 (v1.5.0)

> **Superseded v1.4.0 run (2026-07-14, for reference only):** with the old auto-arm + implicit
> close, `config claim-token` + `settings save` armed `pending`; `nfc dump` showed the two-record
> `[inf, clm]` message (byte-exact `hio.stck:clm` + token); a `clm_ack` frame and an unrelated
> `get_info` each latched `consumed (2)`. Under #415 the arm is gone (default is `active`) and only
> `claim_done` closes it; under #414 the `clm` record is gone.

### N11 — NFC LED during a mailbox tap (#315, v1.5.0 #414)

**Goal:** an operator holding the phone can tell a successful tap from a failed one by the LED
alone (`doc/version 2.0.md` §18 "LED during a tap"). The firmware sends **no reply** to a frame it
cannot authenticate (wrong `secret_key` / `vendor_token`, stale or out-of-window `nonce_counter`,
unknown channel), so without the LED a failed tap looks like a slow one.
**Observable:**
- phone on the tag, no mailbox session → **green**, off after ≤ 5 s (even if the phone stays);
- mailbox session running → **green blink**;
- session end (3 s idle / `MB_EN` cleared / field off), last exchange OK → **green + yellow 2 s**, then off;
- last exchange rejected, or its reply never read (phone lifted too early) → **red 2 s**, then off;
- a rejection followed by a successful exchange (app resync) ends **green + yellow** (last decides);
- an authenticated `Response.error` (e.g. `NOT_WRITABLE`) counts as OK;
- a reboot-type command (`set_param save=true`, `reboot`, resets, `set_secret_key`) shows
  **green + yellow 2 s, then reboots** (boot carousel follows; no pre-reboot green ×10);
- never an orange blend (red + green) between states;
- a tap during the boot carousel cuts it short (only the NFC LED, no carousel colour mixed in),
  and no heartbeat, status or alarm blink shows while the NFC LED holds the indicator.

**Prompt for Claude:**
> Release-like build, SWD detached (Q14). Drive the mailbox from the phone bench
> (`nfc-proxy-app` + `sticker_mailbox_test.py`, or the Manager-App mailbox transport) and watch
> the unit (or read the LED GPIOs over J-Link between taps). (1) Hold the phone without enabling the
> mailbox: green, off within 5 s. (2) `getinfo` loop of 5: green blink during, green + yellow 2 s at
> the end. (3) One frame with a wrong key: red 2 s at the end; RTT shows `mb: request rejected`.
> (4) Wrong-key frame, then `get_basic_info` + a correct frame in the same session: green + yellow.
> (5) Send a request and lift before reading the reply: red. (6) `setparam --save`: green + yellow
> 2 s, then reboot + boot carousel. (7) Keep the phone on the tag through that reboot: the
> carousel is cut short as soon as the NFC LED lights. (8) Trigger an alarm (magnet on a hall
> input) during a `getinfo` loop: no alarm blink until the NFC LED is off. Report each outcome.

- [ ] Pass

---

## Payload formatter (`decoder.js`)

The v1.4.0 payload formatter (`app/decoder/decoder.js`) must decode the new ports and encode/decode
downlink commands on the live network servers (`doc/version 1.4.md` §8). Upload it to TTN and
ChirpStack before these tasks.

### F1 — `decodeUplink` on TTN & ChirpStack

**Goal:** The formatter decodes fPort 1/2/3/85 correctly on the live consoles.
**Observable:** Decoded uplinks show legacy bitmap (fPort 1), protobuf telemetry (fPort 2),
`AlarmReport` (fPort 3), and command responses `info`/`ack`/`config_dump`/`history_frame`/`error`
(fPort 85).

**Prompt for Claude:**
> Confirm `app/decoder/decoder.tts.js` (minified `decoder.js`, `npm run build`) is uploaded as the payload formatter on both TTN and ChirpStack.
> Drive uplinks on fPorts 1, 2, 3 and 85 (telemetry via `send`, an alarm, and a `get_info`
> response), then confirm each console's decoded output is well-formed and matches the raw payload
> on **both** servers. Report any decode discrepancy between TTN and ChirpStack.

- [ ] Pass

### F2 — `encodeDownlink`

**Goal:** Commands authored as JSON encode to correct fPort 85 bytes.
**Observable:** `encodeDownlink` returns `{ bytes, fPort: 85, warnings, errors }`; the device acts
on the resulting downlink.

**Prompt for Claude:**
> Using the formatter's `encodeDownlink`, author a few commands as JSON (e.g. `{"command":
> "get_info","seq":1}`, a `force_send`, and a `set_param` changing `interval_report`). Confirm it
> returns `fPort: 85` and bytes matching the known-good hex in the prerequisites table, send them,
> and confirm the device responds/acts correctly. Report bytes vs expected hex.

- [ ] Pass

### F3 — `decodeDownlink`

**Goal:** Queued commands are human-readable on the network server.
**Observable:** `decodeDownlink` renders a queued command back to its JSON/description.

**Prompt for Claude:**
> Queue a downlink command on the network server and confirm `decodeDownlink` renders it back to a
> readable command (matching what was encoded). Report the round-trip (JSON → bytes → JSON).

- [ ] Pass

---

## PR #358 regression scenarios (2026-08-13 critical-analysis campaign)

PR #358 merged into `v1.4.0` on 2026-08-17 (`5d14b24`): 2 CRITICAL, 12 HIGH, and 16 of issue
[#340](https://github.com/hardwario/sticker-firmware/issues/340)'s MEDIUM findings
(M1/M2/M3/M4/M5/M6/M8/M9/M13/M15/M17/M18/M19/M22/M24/M27). **None of these have HIL confirmation
yet** — code-review/native_sim/build-verified only. This section is the checklist for closing that
gap before `v1.4.0 → main`. Test IDs `X1`-`X20`; `[HIL-only]` items have no automated regression
coverage at all (native_sim can't reach them), the rest already have a unit/native_sim test but
still need HW confirmation that the real device behaves the same way.

### X1 — C1: history OOB write on flash write failure

**Goal:** A `flash_area_write()` failure inside `backend_append()`'s streaming loop no longer
leaves `m_stage_len` stuck, so the next capture doesn't index `m_stage[]` out of bounds.
**Observable:** No crash/HardFault after a forced write failure; the device keeps sampling and
capturing normally afterward.

**Prompt for Claude:** Enable `history` (flash backend, release or debug), force a flash write
error (temporarily bad `flash_area_write` return, or an out-of-range history flash offset via
shell if available), capture a few more records, confirm no HardFault/reset and `history stats`
stays sane afterward.

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999)**: temporary debug-only build
> (`debug-history-flash.conf`/`.overlay`, `CONFIG_APP_HISTORY_FLASH=y`) + a temporary
> `history debugfail <n>` fault-injection shell hook wrapping `flash_area_write()` in
> `backend_append()`. Forced ~5 injected write failures across the ordinary (non-rollover)
> append path — every one produced `"history append failed — record dropped"`, count did NOT
> advance, no crash, and the very next capture succeeded normally. `m_stage_len` handling (C1)
> confirmed correct on real hardware. See X5 for the rollover-path finding (#384).

### X2 — C2: SetParam vendor-transport write gate

**Goal:** `vendor`-transport `SetParam` can no longer write fields excluded from `vendor` (e.g. any
`alarm_0..15` slot, `lorawan` identity/session fields), only `nfc`/`lrw`-writable ones.
**Observable:** A vendor-authenticated `SetParam` targeting `alarm_0` (or a LoRaWAN identity field)
is rejected; the same field set via `nfc`/`lrw` succeeds.

**Prompt for Claude:** Using the vendor channel (`hio.stck:vnd`, vendor_token auth — see
[[reference_nfc_inf_record]] framing), attempt `SetParam alarm_0=...`; confirm rejection. Repeat
the identical write over NFC secret_key auth; confirm success.

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999, phone-free hand-crafted AES-CCM frames via
> `nfc write`/`nfc check`)**: vendor-channel `SetParam{alarms.alarm_0=...}` rejected —
> `error{code:NOT_WRITABLE, fault_field:403, detail:"transport not allowed"}`. Identical write
> over NFC `secret_key` auth succeeded (`ack{}`), `alarm list` confirmed slot 0 updated to the new
> rule. Decisive.

> **v1.5.0 (#414):** the vendor channel is the mailbox channel `0x02` (G6a-NFC). To re-run, send a
> `[0x02]` `SetParam{alarms.alarm_0=…}` sealed with `vendor_token` — expected unchanged
> (`NOT_WRITABLE`, `fault_field` 403) — and the same write on `0x01` → `ack`.

### X3 — H: history replay-active flag cleared on RECONNECT abort (M4)

**Goal:** A history replay aborted by a RECONNECT transition clears `app_history_set_replay_active
(false)` too, so `app_history_capture()` doesn't self-skip for the whole rejoin backoff.
**Observable:** After a RECONNECT-triggered replay abort, new samples ARE captured into history
during the backoff window (`history stats` count climbs), not frozen until rejoin.

**Prompt for Claude:** Trigger a history replay (`ReqHistoryPage` or `ats` equivalent), force a
RECONNECT mid-replay (radio-silence / bad gateway), then keep sampling during the backoff and
confirm `history stats` count keeps climbing.

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999, TTN)**: enabled history, captured 3 records, sent a
> raw `ReqHistory` LRW downlink (device-driven streaming replay), then forced WARNING→RECONNECT
> via `ats lrw lc fail` (needs the injections spaced ~3s apart — rapid-fire submits coalesce on
> `m_work_q`'s single debug-injection work item, only the last one before it runs counts).
> Confirmed `state: RECONNECT`, then ran 3 more `history capture` — count went **3 → 6** while
> still in RECONNECT, i.e. capture kept running through the backoff window, not frozen. Decisive.



### X4 — H: `ats radio compose` runs on `m_work_q`, no longer races real TX

**Goal:** The debug `ats radio compose` shell command composes on `m_work_q` instead of the shell
thread, so it can't race a real TX in flight.
**Observable:** Running `ats radio compose` while a real telemetry send is in flight does not corrupt
the frame or crash; both complete cleanly.

**Prompt for Claude:** With a short `interval-report`, fire `ats radio compose` repeatedly while
telemetry is actively sending; confirm no corruption/crash and both the manual and periodic frames
land on the LNS.

- [x] Pass

> **HW-verified (2026-08-17, sticker SN 2162199999, debug build @ `5d14b24`):** fired `ats radio
> compose` three times back-to-back over RTT shell while the periodic 60 s telemetry cadence was
> live; a real periodic uplink landed concurrently (`fcnt up` 10→11 mid-sequence). All composes
> returned clean fPort-2 hex frames, `ats radio status` stayed HEALTHY throughout, no crash/corruption.

### X5 — H `[HIL-only]`: `advance_page()` doesn't commit a ring page on flash erase/write failure

**Goal:** A flash erase/write failure during page eviction no longer commits the (bad) page to the
ring — success-path behavior is unit-tested, only the error path needs HW confirmation.
**Observable:** Forcing a page-evict failure leaves the ring state consistent (`history stats`
doesn't show a phantom committed page); no OOB/corruption on subsequent captures.

**Prompt for Claude:** Fill history to force page eviction, inject a flash erase/write failure at
that exact moment (may need a temporary build hook), confirm no page falsely committed and no
follow-on corruption.

- [x] Pass (partial — found a real, DECISIVE bug, filed as #384)

> **HW-verified (2026-08-17, SN 2162199999)**: `advance_page()`'s own erase/header-write correctly
> propagate failure (no phantom page commit) — that half is confirmed. But injecting one write
> failure exactly at the page-1→page-2 rollover hit **`flush_stage_pad()`** (called from inside
> `advance_page()` to close the outgoing page) — that call's `void` return type silently
> swallows the failure, so `advance_page()` still reported success. Follow-on `history read`
> showed the predicted corruption right at the boundary: records 1164-1168 read back
> implausible temperatures (195-203°C, clearly uninitialized/garbage flash bytes decoded as a
> value), then records 1169-1175 read back as the no-data sentinel (`-0.01`/`--`). Filed/updated
> as **#384** (was static-only, now HIL-decisive) — this is a real release blocker, not a
> theoretical concern.

### X6 — H: deferred NFC actions run after counters/sensor init (boot-staged `reset_counters`, #340 M8)

**Goal:** A boot-staged offline `reset_counters{hall_left:true}` no longer wipes ALL totalizers —
the deferred-action dispatch now runs after `app_counters_init()`/`app_sensor_init()`.
**Observable:** After staging `reset_counters` for hall_left only (NFC while powered off, then
boot), only `hall_left` resets to 0; `hall_right`/input counters keep their pre-boot NVS values.

**Prompt for Claude:** With non-zero counters on ≥2 channels, stage `reset_counters{hall_left}`
over NFC while powered off, reboot, confirm ONLY hall_left is zeroed — the others must survive.

> **Code-verified (2026-08-17)**: confirmed in `main.c` at the `5d14b24` tip that
> `nfc_run_deferred_cmd_actions()` is called at line 548, after `app_sensor_init()`/
> `app_counters_init()` (lines 532/539) and before `app_radio_lrw_join()` (line 555) — the exact ordering
> the fix describes.
>
> **HIL-verified selectivity, decisive (2026-08-18, SN 2162199999)**: with a real magnet, got
> hall-left and hall-right both to nonzero counts (5/1 in one run, 1/1 in a follow-up).
> Hand-crafted an encrypted `reset_counters{hall_right:true}` Command via
> `nfc_helper.py`/`sticker_nfc_frame.py` (owner `hio.stck:cmd` channel, live nonce), wrote it to
> the tag, and forced processing with `nfc check` — RTT log showed
> `staged command action 9 (applied by poll thread)` (action 9 =
> `APP_CMD_ACTION_COUNTERS_SAVE`, confirming the fix's deferred-action dispatch actually ran), and
> `ats sensors sample` afterward showed the TARGETED channel zeroed while the OTHER channel's
> count was untouched — confirms `app_cmd_handle_reset_counters()` only zeros what it's told to,
> and the deferred persist doesn't clobber the sibling channel. Reused nonces/replayed frames
> along the way surfaced the NFC anti-replay cache (`M1`) behaving correctly (a byte-identical
> retransmission just replays the cached response instead of re-executing) — consistent with
> prior N8/N11 findings, not a new issue.
>
> **Genuine boot-staged-while-off race NOT independently reproduced**: writing the command frame
> via `nfc write` (raw I2C, not real RF) and then rebooting did not get picked up automatically —
> the NFC poll thread's own boot-time step unconditionally re-lays the plaintext info record over
> the tag before a manual `nfc check` ever sees the staged command, so this specific repro path
> can't distinguish "processed before `app_counters_init()`" from "never discovered at all"
> without real RF/phone hardware. The ordering fix itself is verified two independent ways
> instead: the code-level call-site ordering above, and (newly found while investigating this)
> the NFC poll thread's `K_THREAD_DEFINE(..., NFC_POLL_START_DELAY_MS)` = **3000 ms** startup
> delay (`main.c`), which structurally guarantees no NFC command can be discovered/dispatched
> before `main()`'s init sequence (well under 3s) reaches `app_counters_init()` — this delay,
> not `nfc_run_deferred_cmd_actions()`'s position, is what actually closes the boot-race window
> #340 M8 describes.
>
> **Bonus finding (not a bug)**: while chasing this, both hall magnets ended up near the board
> during a reboot and the device correctly entered calibration mode (temporary DevEUI
> `02403b84fd451f37`, `Device status: nfc-down`) per `app_calibration_detect_magnets()` —
> confirms that detection path works on real hardware too.

- [x] Pass — code-verified ordering + HIL-verified selective-reset behavior (see above); the
  exact at-boot race timing not independently reproduced without real RF/phone hardware

> **v1.5.0 (#414):** the boot-staged path is gone (N7), but the same class came back through the
> mailbox. The "3 s start delay closes the window" argument above did not hold: the boot LED
> carousel (~7 s) runs **before** `app_counters_init()`, so a phone command could be served during
> it. After `e2ce024` started the poll thread right after `app_nfc_init()`, that was already ~1 s
> after boot. #414 now runs `app_nfc_init()` and starts the poll thread at the **end** of the init
> chain, after `app_counters_init()` and just before `app_radio_lrw_join()`. Until then the chip is
> unpowered (`VCC_ON = 0`), so no command reaches an uninitialised component.
>
> Re-run on v1.5.0 with the phone on the tag during a reboot:
> - `probe` must read `VCC_ON = 0` until ~1.2 s after reset;
> - a `reset_counters{hall_left}` sent as soon as the mailbox comes up must zero only `hall_left`.

### X7 — M24: claim state locked against shell/poll races (was M3/M15/vendor-consume, superseded by #415)

> **Mostly superseded by v1.5.0 (#415).** (a) and (b) below no longer apply: the implicit close is
> gone (NO command — owner or vendor — closes the window any more; only an explicit `claim_done`
> does), and the M3/M15 arm-persist-after-confirmed-write dance is deleted (with #414 there is no
> `clm` record at all — nothing to commit/revert). Only **(c)** survives, in a new form: claim-state
> writes (`claim_state_set()`, from `ats claim active/done` / `claim_active` / `claim_done` /
> `vendor_reset`) are serialised by their own `m_claim_lock`, and reads are lock-free atomics (#414
> review fix), so `app_cmd_get_info()` on `m_work_q` never waits on a phone tap. See the rewritten
> **N10** for the current claim-window test.

**Goal (historical, v1.4.0):** (a) `clm_consume()` no longer fires on a vendor-authenticated decrypt
(only `clm_ack` / successfully-decrypted `hio.stck:cmd`); (b) the arm sequence (M3) and rearm
sequence (M15) persist `CLM_PENDING`/`UNSET` only after the tag write / config-save is confirmed,
reverting instead of latching a bad terminal state on failure; (c) `m_clm_state` is now locked
against the shell `ats claim active/done` commands racing the NFC poll thread (M24).
**Observable:** A vendor-channel decrypt on a claimed device does NOT flip `clm` state; an
inf-write failure during arm reverts to `CLM_UNSET` (retries next poll) instead of latching
`CLM_CONSUMED`; concurrent shell claim commands + NFC poll don't corrupt `clm` state.

**Prompt for Claude:** Reproduce the vendor-decrypt-doesn't-consume path per
[[project_pr362_hil_verify_0814]]'s 3 scenarios (already HW-confirmed once for the PR#362 test
suite itself — this is confirming the same behavior survived the subsequent M24 lock rework
merged in via PR#358). Then race `ats claim active`/`ats claim done` against live NFC field
activity and confirm no corrupted `clm` state (check via `ats claim status` / NVS readback).

- [x] Pass (partial — (a) confirmed, (c) not attempted)

> **HW-verified (2026-08-17, SN 2162199999)**: provisioned `claim-token` (was unset from an
> earlier `vendor_reset` this session) + `ats claim active` + `settings save` (a reboot was
> needed for the re-armed state to actually take — `ats claim active` alone didn't visibly change
> `ats claim status` until after save+reboot) → `clm state: pending (1)`. Sent a vendor-channel
> (`hio.stck:vnd`) `GetInfo` — `clm state` stayed `pending (1)` (not consumed). Immediately after,
> sent the identical `GetInfo` over NFC `secret_key` auth — `clm state: consumed (2)`. Confirms
> (a) decisively: only the owner-authenticated channel consumes the claim window, vendor-channel
> traffic does not. (c) (`ats claim active`/`done` raced against live NFC activity) not attempted
> this round — needs genuinely concurrent execution, not just back-to-back sequential calls.

### X8 — H: reset tiers reboot on mid-sequence failure; LoRaMac NVM wiped on factory/vendor reset

**Goal:** `settings reset`/`factory_reset`/`vendor_reset` now reboot (never return) even on a
mid-sequence failure, and wipe LoRaMac's own NVM (frame counters/DevNonce) alongside the key reset.
**Observable:** After `factory_reset`/`vendor_reset`, a fresh OTAA join uses `DevNonce`/frame
counters starting from 0 (no "already used" rejection from a network server that remembers the
old ones — see [[reference_cs_otaa_devnonce_flush]] for the failure mode this prevents).

**Prompt for Claude:** Join OTAA, exchange a few frames, `factory_reset` (or `vendor_reset`),
rejoin OTAA on the SAME network server without a manual DevNonce flush, confirm the join succeeds
cleanly (proving LoRaMac NVM was actually wiped, not just the app config).

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999, TTN)**: performed both a real `factory_reset` and a
> real `vendor_reset` over NFC this session (see X12). Both correctly zeroed `radio-appkey` (+
> devaddr/nwkskey/appskey) while preserving `radio-deveui`/`lrw-joineui`; after restoring the
> original AppKey via NFC `SetParam{lorawan.appkey}+save=true`, the device rejoined OTAA cleanly
> both times (fresh `devaddr`, `state: HEALTHY`) with no manual DevNonce flush and no "already
> used" rejection. Caveat: TTN is known to be more tolerant of DevNonce reuse than ChirpStack
> (#346) — a clean TTN rejoin is good supporting evidence but not as decisive as a ChirpStack
> repro would be; the underlying `lorawan_send`/NVM-wipe mechanism isn't network-specific though.

### X9 — H: alarm `rt_sync()` resets stale latch on any rule edit; RATE/COUNT holds after firing

**Goal:** Editing an alarm rule (not just slot/channel changes) resets its runtime latch; a
RATE/COUNT alarm holds after firing instead of re-firing every window.
**Observable:** Editing any field of an armed rule clears its latched state cleanly; a RATE/COUNT
alarm fires once per window then stays quiet (no report spam) until the condition genuinely
re-triggers.

**Prompt for Claude:** Arm a RATE or COUNT alarm (hall/input), trigger it, confirm it does NOT
re-fire every subsequent window while the condition persists — only once, then re-arms cleanly
after edit. Regression-tested in `tests/alarm_eval` already; this is HW confirmation only.

> **HW-verified, decisive (2026-08-18, SN 2162199999)**: armed `alarm new hall-left count 1 90`
> (`interval-report` shortened to 60s, its config min, for fast window cycling; `alarm-limit 0`
> for immediate uplink). User swiped a real magnet past hall-left (`hall-left count 0→1`); at the
> next 60s window boundary `alarm list` showed `active=1` — fired. A second swipe
> (`count 1→2`, still within the 90s dwell) produced **no** re-fire — `active` stayed `1`
> throughout the hold, confirming the `!rt->active` one-shot guard holds on real hardware, not
> just in `tests/alarm_eval`. Then `alarm set 0 hall-left count 1 45` (only `dwell` changed,
> 90→45) — `alarm list` immediately showed `active=0`: the stale latch was reset by the edit,
> exactly as `rt_sync()`'s memcmp-any-field-change design intends. A further magnet swipe after
> the edit (`count 4→5`) fired again cleanly (`active=1`) at the next window — confirms the reset
> re-arms properly rather than getting stuck. Full fire→hold→edit-reset→re-fire chain observed on
> real hardware. (Note: `CONFIG_LOG_MAX_LEVEL=2` on this debug build filters out the `LOG_INF`
> "Alarm batch" line — `alarm list`'s `active` field was the load-bearing observable, not the RTT
> log.)

- [x] Pass

### X10 — H: SetParam snapshot/apply/rollback mutex-guarded against cross-transport races

**Goal:** `app_cmd_handle_set_param()`'s snapshot/apply/rollback sequence can't be torn by a
concurrent `SetParam` on a different transport.
**Observable:** No corrupted config after firing `SetParam` on two transports back-to-back/
concurrently (e.g. NFC + LoRaWAN downlink landing close together).

**Prompt for Claude:** Fire a `SetParam` over NFC and a different `SetParam` over a LoRaWAN
downlink as close together as practically achievable; confirm both apply cleanly with no
torn/partial config afterward (`config show`/`GetConfig`).

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999)**: fired `SetParam{application.interval_sample=15}`
> as a raw (unencrypted) fPort-85 downlink via TTN and `SetParam{application.interval_report=90}`
> over NFC secret_key auth close together (downlink queued, NFC write+check issued immediately
> after). Both landed on the LNS/tag with `ack{}` and `config show` afterward showed
> `interval-sample=15` AND `interval-report=90` — both applied cleanly, no torn/partial config.
> LRW delivery took one uplink cycle to actually reach the device (fPort-85 downlinks piggyback on
> the next scheduled/forced uplink, not instantaneous), so the overlap wasn't sub-millisecond, but
> demonstrates the cross-transport race resolves correctly.

### X11 — M1: NFC encrypted-cmd response cache requires byte-exact match

**Goal:** A forged 8-byte `BE32(serial)||BE32(counter)` header frame at the cached counter is
rejected — the cache only serves a retransmission on a byte-exact ciphertext match.
**Observable:** Writing just the 8-byte header (no valid CCM tag) at the last-used counter does
NOT get served a cached reply / does NOT light the success LED.

**Prompt for Claude:** Send one legitimate encrypted command, note the response + counter. Craft
an 8-byte header-only frame `BE32(serial)||BE32(same counter)` (per
[[project_nfc_phone_free_testing_0811]]'s hand-crafted-frame technique) and write it; confirm it's
rejected (red LED / no cached reply), not silently accepted.

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999)**: sent a legit encrypted GetInfo, then wrote a bare
> 8-byte `BE32(serial)||BE32(same counter)` frame (no ciphertext/tag) at that counter —
> `-> command rejected: -22` (EINVAL), not served a cached reply. Decisive.

> **v1.5.0 (#414):** on the mailbox, send the 8-byte header-only frame as `[0x01] BE32(serial)
> BE32(same counter)` → no reply (RTT `mb: request rejected`), red LED. The byte-identical
> retransmission of the real frame is still served from the cache (N8).

### X12 — M2: `nonce_counter` preserved across `vendor_reset`

**Goal:** `vendor_reset` no longer restarts the AES-CCM nonce counter from 0 under the unchanged
`vendor_token` key.
**Observable:** A previously-recorded `hio.stck:vnd` frame does NOT verify/replay after a
`vendor_reset`; `nonce_counter` reads back unchanged (not 0) post-reset.

**Prompt for Claude:** Record a legitimate vendor-channel frame + its nonce counter, perform
`vendor_reset`, replay the recorded frame — confirm rejection (nonce already used / out of window),
and confirm `nonce_counter` in `get_info`/`config show` did NOT drop to 0.

- [x] Pass

> **HW-verified (2026-08-17, SN 2162199999)**: recorded a legit vendor GetInfo at nonce 564,
> executed a real `vendor_reset` (new secret_key, over the vendor channel) — confirmed via reboot
> (DevEUI/claim_token wiped, secret_key changed, `serial_number`/`vendor_token` preserved).
> Post-reset `nonce-counter` read back as **565** (not 0). Replaying the recorded counter-564 frame
> was rejected (`-13`/EACCES, "nonce not greater than last used"). Fully decisive. LoRaWAN identity
> was then restored via NFC SetParam (deveui/joineui/appkey) and the device rejoined TTN cleanly.

> **v1.5.0 (#414):** the replay test now runs on the vendor mailbox channel `0x02` (no response
> cache there), and `get_basic_info` shows the preserved counter right after the reset (G6a-NFC).

### X13 — M5: telemetry trigger coalesced with a queued drain still composes

**Goal:** A telemetry-compose trigger that coalesces with an already-queued alarm/history drain on
`m_send_work` no longer gets silently dropped.
**Observable:** An interval boundary landing during an active drain still produces its fPort-2
telemetry frame on the LNS — no missing report for that interval.

**Prompt for Claude:** Arrange an alarm/history drain to be in flight right as `interval-report`
elapses (e.g. trigger several alarms right before the interval boundary), confirm the periodic
telemetry frame still appears on the LNS for that interval.

- [x] Pass (partial)

> **HW-verified, partial (2026-08-17, SN 2162199999, TTN)**: armed an `onboard temperature`
> threshold rule already violated by the live reading (immediate activation, no physical
> stimulus needed) and left it continuously active across several `interval-report` (60 s)
> cycles. LNS uplinks showed a steady repeating pair each cycle (plain fPort-2 telemetry +
> a second extended-group frame, ~10 s apart) with no missing interval over ~10 cycles. Confirms
> telemetry keeps flowing steadily with a live alarm condition in play; did not isolate the exact
> single-tick coalescing race (would need precise `m_send_work` timing control), so counted as
> supporting evidence rather than a fully isolated repro.

### X14 — M6: compose resets on frame abandon (regression-tested, HW confirmation only)

**Goal:** A frame abandoned after `FRAME_MAX_RETRIES` calls `app_compose_reset()`, so the next
cycle composes from a fresh snapshot instead of shipping the previous cycle's stale one.
**Observable:** After an abandoned frame (e.g. radio-silenced past max retries), the NEXT uplink's
sensor values reflect current readings, not the abandoned cycle's stale snapshot.

**Prompt for Claude:** Force a frame to exhaust `FRAME_MAX_RETRIES` (radio-silence during a
multi-frame send), then change a sensor value and confirm the next cycle's uplink reflects the NEW
value, not the abandoned frame's stale one. Already covered by `tests/compose`'s
`test_reset_after_abandon_forces_fresh_snapshot` — this is HW confirmation only.

- [ ] Pass

### X15 — M9: DevStatusReq reads cached battery voltage (ADC race eliminated)

**Goal:** `DevStatusReq`'s battery answer no longer triggers a live ADC read racing the sensor
thread — it reads the periodic sampler's cached voltage instead.
**Observable:** No hang/IWDG reset when a DevStatusReq lands during an active sensor sample; the
reported battery level in the LinkADRReq/DevStatusAns matches the last `ats sensors sample`
voltage reading (not stale/garbage).

**Prompt for Claude:** With a short `interval-sample`, request `DevStatusReq` from the network
server repeatedly while sampling is active; confirm no hangs/resets over an extended run, and the
reported battery level tracks `ats sensors sample`'s voltage.

- [x] Pass

> **HW-verified (2026-08-18, sticker SN 2162199999, debug build @ `ac9307f`, ChirpStack):**
> device-profile `device_status_req_interval` temporarily 1→96 (restored to 1 afterwards,
> verified by re-Get). `ats sensors sample` read 3.03 V; the FW mapping
> (`battery_level_callback()` reads `app_battery_last_sample()`,
> `raw = 1 + round(clamp((v−2.4)/1.2, 0, 1)·253)`) predicts raw 134 ≈ 52.6 %. Three
> uplink/downlink rounds ~60–90 s apart reported ChirpStack `device_status.battery_level`
> 53.14 % / 52.75 % / 52.75 % — all within one raw battery unit (~0.4 pp) of the prediction,
> rounds 2–3 byte-identical (consistent with a cached value, not per-request ADC noise).
> Uptime strictly increasing, reset cause unchanged, shell responsive throughout — no hang.

### X16 — M13: late `LinkCheckAns` not reprocessed

**Goal:** `lc_response_work_handler()` no longer double-applies a late `LinkCheckAns` that arrives
after the same link-check was already resolved implicitly by an intervening downlink.
**Observable:** In WARNING state, a downlink resolves LC implicitly, then a genuinely late
`LinkCheckAns` for that same request does NOT also count — no unearned WARNING→HEALTHY jump from
a single physical round trip.

**Prompt for Claude:** Drive into WARNING (L8), arrange a downlink to land right as a link-check
is pending (so it resolves LC implicitly), then confirm a late/duplicate `LinkCheckAns` doesn't
also increment `m_consecutive_lc_ok` a second time (`ats radio status` consecutive-ok counter).

- [~] Pass (best-effort — race precondition achieved, magnitude structurally unobservable)

> **HW-attempted, best-effort PASS (2026-08-18, SN 2162199999, ChirpStack):** unlike the
> 2026-08-17 TTN/ChirpStack attempts, the precondition WAS achieved this time: in WARNING
> (3× `ats lrw lc fail`, ≥3 s apart), one enqueued fPort-85 downlink (`1a020801`, harmless
> GetParam) was delivered in the same RX window as the `ats lrw check` LinkCheckAns (queue
> confirmed drained). Result: exactly one clean WARNING→HEALTHY transition, `healthy->warning`
> stayed 0/3 (no spurious failure path), no reset, no bounce. Caveat: with
> `OK_THRESHOLD_HEALTHY = 1` a single LC success transitions immediately and resets
> `m_consecutive_lc_ok`, so +1 vs. a buggy +2 lands on the same visible `0/1` — the counter
> magnitude cannot distinguish the two on this config, and `debug.conf`'s
> `CONFIG_LOG_MAX_LEVEL=2` compiles out the guard's `LOG_DBG` line. The guard itself
> (`app_radio_lrw.c` `lc_response_work_handler()`, `if (!m_link_check_pending) return;`) is
> statically confirmed; no anomaly was observable on hardware with the race forced.

### X17 — M17: `app_report_suspend()` cancels pending report work

**Goal:** `app_power_suspend()`'s call into `app_report_suspend()` now actually cancels
`m_periodic_work`/`m_trigger_work` on `m_work_q`, not just the timer — no radio touch after
suspend.
**Observable:** Triggering a report right before power-off/suspend does NOT cause a send after the
suspend call — no radio activity (TX log lines) following the suspend log line.

**Prompt for Claude:** Queue a report trigger, immediately invoke device suspend/poweroff, confirm
via RTT log that no compose/TX happens after the suspend log line.

- [x] Pass

> **HW-verified (2026-08-17, sticker SN 2162199999, debug build @ `5d14b24`):** `ats radio check`
> (forces a link check + `app_report_trigger()`, queuing `m_trigger_work`) immediately followed by
> `power suspend`. Terminal log shows `Sending data with link check request` → `Suspending (deep
> sleep). Wake via NRST / power-cycle.` with **no** compose/TX line in between or after — the
> queued trigger work never ran. Woke via a full PPK2 power-cycle (OFF→ON), device rebooted cleanly
> (`Reset cause: pin, brownout`), rejoined LRW HEALTHY.

### X18 — M18: SHT4x implausible-but-valid reading no longer triggers a "no data" alarm

**Goal:** An out-of-range-but-CRC-valid SHT4x reading (`-ERANGE`) no longer overwrites the live
temperature/humidity with `NaN`, so it can't spuriously trip `APP_ALARM_NO_DATA_MS`.
**Observable:** Forcing one implausible-but-valid reading does not raise a no-data alarm; the
reported value holds the last known-good reading instead of going `NaN`.

**Prompt for Claude:** If a way exists to force an out-of-plausible-range SHT4x reading (extreme
thermal/humidity stimulus, or a debug hook), do one bad-but-valid sample and confirm no no-data
alarm fires and `ats sensors sample` shows the last good value, not NaN.

- [ ] Pass

### X19 — M19 + M27 `[HIL-only, best-effort]`: `m_i2c_fail_streak` + config reset ops locked (concurrency)

**Goal:** `m_i2c_fail_streak` is now lock-protected against concurrent sensor-WQ/report-timer/
shell/cmd-dispatch access (M19); `app_config_device_reset()`/`factory_reset()`/`vendor_reset()`
share a lock with `SetParam`'s snapshot/apply/rollback so neither can clobber the other (M27).
**Observable:** No missed/spurious I2C-bus-recovery trigger under concurrent shell+timer sampling
with forced I2C failures; no corrupted config from a `SetParam` racing a shell `settings reset`.
True races are inherently hard to force manually — treat this as a soak/stress best-effort, not a
guaranteed repro.

**Prompt for Claude:** Run `ats sensors sample` in a tight loop from the shell while the periodic
report timer also samples, with the I2C bus forced into failure (disconnect a sensor) — confirm
`i2c_recover_bus()` eventually fires (not stuck forever below threshold). Separately, fire
`SetParam` repeatedly while issuing `settings reset` from another channel — confirm no crash/torn
config.

> **Attempted (2026-08-18, SN 2162199999)**: physically disconnected the machine-probe (DS28E17
> bridge, `i2c1`, ROM `0000000553f7`, bound slot 1) mid-session and ran repeated
> `ats sensors sample`. Result: `ds28e17: w1_reset_select failed: -19` /
> `app_machine_probe: ds28e17_write_config failed: -19` every sweep (the bridge chip's own i2c
> address stops responding, as expected), but the onboard SHT4x readings kept succeeding
> throughout — so `i2c_failed != i2c_tried` every sweep and `m_i2c_fail_streak` never reaches
> `I2C_RECOVER_FAIL_THRESHOLD` (3). **This is correct, expected behavior, not a test failure**: a
> clean unplug makes one device stop ACKing, it does not wedge the shared bus (SDA held low),
> which is the specific failure mode `i2c_recover_bus()` targets. Reproducing a genuine bus-wedge
> would need a mid-transaction short/miswire, which carries real connector risk for uncertain
> payoff — not attempted, per the plan's own connector-risk caution for this item. Reconnected the
> probe afterward; `w1 scan` confirmed it re-detected cleanly (slot 1 restored).
>
> **Second half (SetParam vs. config reset race) not attempted**: `device_reset`/`factory_reset`/
> `vendor_reset` all reboot immediately as part of their deferred action, and forcing a genuine
> cross-transport race with hand-timed shell/NFC commands has low confidence of actually
> overlapping the lock window while being destructive to the current LoRaWAN identity/session —
> not a good time/risk trade-off for a best-effort item already covered by native_sim regression
> (per this item's own text). Left for a soak-test session with real concurrent transports
> instead of manual timing.

- [~] Partial — bus-wedge recovery path correctly NOT triggered by a clean single-device
  disconnect (expected); genuine wedge and the SetParam/reset race remain unattempted (soak-test
  material, not manual-timing material)

### X20 — M22: calibration TX decoupled from the blocking main loop

**Goal:** `app_calibration_run()` no longer calls the blocking `lorawan_send()` directly in its
main loop — a MAC-confirm stall can no longer wedge the calibration thread past its own watchdog
feed/deadline reboot.
**Observable:** Calibration mode stays responsive (LED blink continues, watchdog doesn't fire
unexpectedly) even if a send stalls; it self-recovers via its deadline reboot rather than hanging
silently.

**Prompt for Claude:** Enter calibration mode (S12/S12b), force a MAC-confirm stall (radio-silence
during calibration's send), confirm the calibration LED/heartbeat keeps running and the session
ends via its own deadline reboot rather than an unexplained hang/IWDG reset.

- [~] Partial

> **Partially HW-verified (2026-08-17, sticker SN 2162199999, debug build @ `5d14b24`):**
> `config calibration true` + `settings save` rebooted cleanly into calibration mode (temporary
> calibration DevEUI `02403b84fd451f37`, `Device status: nfc-down` as expected, `LRW state:
> healthy`) — the decoupled `app_radio_lrw_run_on_work_q()` send path works with no hang on the normal
> (non-stalled) path, and a plain `ats device reboot` cleanly exited back to normal
> (`app_calibration_init()` auto-clears the flag). **Not yet confirmed:** the actual regression
> target — a forced MAC-confirm stall — needs reproducible radio silence (e.g. detach antenna or
> block the gateway) that wasn't set up this session.

- [ ] Pass (full stall scenario, still owed)

---

## New defects + fixes (2026-08-17 v1.4.0-final campaign follow-up: #383–#386)

Four additional defects found during this campaign, each fixed and (mostly) HIL-verified on the
same worktree/bench used for X1–X20 above (SN 2162199999, J-Link 822005109).

### #383 — `app_input.c` missing boot-time "prime" read (spurious edge on already-active input)

**Fix:** `app_input.c` gets the same `poll_impl(bool prime)` pattern `app_hall.c` already has
(#340 M14) — `app_input_init()` now seeds `m_input_data` from the real GPIO level once before
starting the periodic poll timer, without treating that seed as a rise/fall edge.

> **HW-verified, decisive A/B (2026-08-18, SN 2162199999)**: user physically shorted Input A
> (PB4) to GND (confirmed independent of firmware via direct J-Link `mem32 0x48000410,1` GPIOB
> IDR read = `0x00000000`, bit 4 low = active per `GPIO_ACTIVE_LOW`), then `cap-input-a`/
> `input-a-counter` were enabled and committed via `settings save` (reboots) while the short stayed
> in place across the reboot — the exact #383 scenario.
> - **Fixed build (this branch's actual code)**: post-boot `ats sensors sample` showed
>   `input-a: count=0 active=true` — level correctly read as active, but no rise counted. No
>   `LOG_WRN`/`LOG_DBG` rise event in the RTT log either.
> - **Negative control**: temporarily swapped in the pre-#383 `app_input.c` (parent commit
>   `abe4f4a^`, unfixed `poll()`/`app_input_init()`) with the same reboot conditions (Input A still
>   shorted) — this time the RTT log showed `XTEST: Input A activated (rise), count: 1`
>   immediately at boot, i.e. the bug reproduces exactly as described. (Note: the *final*, steady
>   -state `input-a-count` alone is not a usable observable for this — `app_counters_init()`
>   overwrites it from the persisted NVS totalizer shortly after boot (issue #340 L10) — the
>   transient rise had to be caught via a direct log at the decision point, not the settled count.)
> - Restored the real fix afterward and reconfirmed clean (`count=0 active=true`, no rise) before
>   moving on.
>
> This is a fully decisive fixed-vs-unfixed HIL comparison, not just a code-pattern match to the
> hall fix anymore.

- [x] Pass — HW-verified decisive (see above). Full `run_native.sh` (10 suites, 116 tests) and
  `clang-format --dry-run --Werror` both clean (there's no dedicated `app_input` ztest suite; this
  fix mirrors `app_hall.c`'s already-HIL-proven #340 M14 fix line-for-line, and is now separately
  HIL-confirmed itself, above).

### #384 — `flush_stage_pad()` silently swallows a flash-write failure at page rollover

**Fix:** `flush_stage_pad()` now returns the real `flash_area_write()` status instead of `void`,
and `advance_page()` propagates that failure instead of proceeding as if the outgoing page had
been durably closed.

> **HW-verified, pre-fix repro (2026-08-17, SN 2162199999, debug-history-flash build)**: fault
> injection landing exactly on the page-1→page-2 rollover produced the predicted corruption —
> records 1164-1168 read back as implausible temperatures (195-203°C), 1169-1175 as the no-data
> sentinel. This is the original decisive evidence the issue was filed on (see X5 above).
>
> **Post-fix re-verification, decisive (2026-08-18, SN 2162199999)**: the first re-verify attempt
> (still on the default temperature+humidity sensor set, `sample_size=3`) confirmed the injection
> point is structurally unreachable there — `records_per_page()*sample_size` is an exact multiple
> of `DW_DATA` (7) every rollover (588×3=1764=7×252), so `m_stage_len` is always exactly 0 and
> `flush_stage_pad()`'s early return (`if (m_stage_len == 0) return 0;`) bypasses the padded write
> this fix guards. Reconfigured the history sensor set to temperature+pressure+orientation
> (`sample_size=5`, via `history sensors humidity off`/`pressure on`/`orientation on`, backed by
> live-enabled `cap-barometer`/`cap-accelerometer`) — `records_per_page()=352`,
> `352×5=1760`, `1760 mod 7 = 3`, so `m_stage_len` is nonzero at every rollover in this config.
> Filled to the 3rd page-rollover boundary (record 1056→1057) with one fault armed
> (`history debugfail 1`): the injection fired on an *automatic* periodic capture (not a manual
> shell one) — RTT log showed `XTEST: injecting flush_stage_pad write failure (0 left)` followed
> by `history append failed — record dropped`, and the stored count correctly stayed at 1056 (not
> silently advanced). The very next capture attempt safely retried the identical rollover (fault
> already consumed) and succeeded cleanly, advancing to 1057. `history read` across the boundary
> (records 1043-1057) showed all-plausible temperatures (20.16-20.90°C) with no implausible
> garbage and no unexpected no-data run — a clean pass, in stark contrast to the original pre-fix
> repro's corruption at the same kind of boundary. This is now a fully decisive post-fix HIL
> confirmation, not just repro + review.
>
> Bench restored to its pre-test sensor/capability configuration (temperature+humidity,
> `cap-barometer`/`cap-accelerometer`/`cap-input-a` back to `false`) and the debug-only fault
> -injection hook (`history debugfail`) reverted out of the tree before the final clean reflash.

- [x] Pass — HW-verified decisive post-fix repro (see above), on top of the original pre-fix
  corruption repro + code review + `native_sim` history suites green.

### #385 — `vendor_reset` with an all-zero key returns a false-positive `Ack`

**Fix:** `app_cmd_handle_vendor_reset()` now calls `buffer_is_zero()` on the replacement key and
rejects synchronously with `BAD_REQUEST`, matching the sibling `set_secret_key` handler, instead
of Ack'ing and letting `app_settings_vendor_reset()`'s own `key_is_set()` check silently no-op
the deferred action later with no error surfaced to the caller.

- [x] Pass — new `tests/cmd` ztest `test_vendor_reset_rejects_zero_key` (35/35 `cmd` suite tests
  green): confirms `APP_CMD_ACTION_NONE` (no action staged) and a `BAD_REQUEST` error response for
  an all-zero vendor_reset key, instead of the previous no-op-behind-an-Ack.

### #386 — `clock set`/network time sync missing an upper (year-2100) bound

**Fix:** `app_clock_set_unix()` now rejects `unix_s >= APP_CLOCK_UNIX_MAX` (4102444800,
2100-01-01T00:00:00Z) before ever calling `gmtime_r()`/`rtc_set_time()` — closing the one path
(`clock set` debug shell) that lacked the bound already enforced on the real network-time
(`app_clock_handle_downlink()`) and NFC `clock_sync` Command paths.

> **HW-verified (2026-08-17, SN 2162199999)**: `clock set 4102444800` correctly rejected
> (`app_clock_set_unix failed: -22`), no reset. Caught an off-by-one in the first version of this
> fix via HIL re-test: `unix_s > APP_CLOCK_UNIX_MAX` let the exact boundary value through and it
> still set successfully — fixed to `>=` in a follow-up commit. Also confirmed the real
> `clock_sync` Command path (LoRaWAN/NFC) was **never actually vulnerable** — only the debug
> `clock set` shell command was, since `app_cmd_handle_clock_sync()` already had the same `>`
> bound check the network-time path uses.

- [x] Pass (HW-verified, boundary + off-by-one both confirmed)

---

## Final-review fixes (2026-08-18 pre-merge deep review)

A multi-agent static review of the whole `v1.4.0` surface (8 subsystem finders, each finding
adversarially verified) ran as the last gate before the merge to `main`. Five confirmed defects
were fixed; every fix carries native regression coverage where the logic is host-testable.

### FR-1 — deactivate edge lost when an ACTIVE rule is cleared/disabled/edited (`app_alarm.c`)

`rt_sync()` reset an active latch *before* `eval_threshold()`/`eval_state()` ran, so their
`!rule->enabled` deactivate branches could never see the pre-reset latch — the fPort-3
deactivate edge for that alarm instance was silently skipped (dangling activate for any backend
pairing edges; the LED/status snapshot cleared correctly, only the event was lost).
**Fix:** `rt_sync()` emits the deactivate edge itself when resetting an active latch (clear,
disable, and in-place edit all covered). Covered by 3 new `tests/alarm_eval` cases
(`test_clearing/disabling/editing_active_rule_emits_deactivate_edge*`) via a new event-capture
stub.

> **HW-verified (2026-08-18, SN 2162199999, debug build @ this branch, ChirpStack):**
> `alarm set 0 onboard temperature -50 10 0` with the bench at 22.7 °C + `alarm poll` →
> fPort-3 activate uplink captured live via the gRPC event stream
> (`{"event":"activate","quantity":"temperature","slot":0,...}`); `alarm clear 0` at unix
> 1787036234 → fPort-3 **deactivate** uplink captured with device-side event time 1787036235
> (1 s after the clear, decisively attributable):
> `{"slot":0,"event":"deactivate","quantity":"temperature","source":"onboard","type":"high"}`.
> No reset, uptime monotonic.

### FR-2 — mid-record flash-write failure misaligns the rest of the history page (`app_history.c`)

`backend_append()` streams a record as multiple double words; a write failure past the record's
first byte left the already-flushed DWs (and, on a first-DW failure, the previous record's
staged tail) as an unaccounted gap in the page byte stream — every later record in that page
read back shifted/garbage (sibling of the #384 rollover bug, one layer deeper).
**Fix:** on such a failure the page is closed (`m_head_full = true`), so the next append opens a
fresh page and the stream re-aligns; a no-bytes-lost failure keeps the page open. Blast radius
shrinks from "rest of the page" to "at most the failed record".

### FR-3 — command Ack lost when a duty-cycle backoff outlives the reboot deferral (`app_radio_lrw.c`)

The post-command action (reboot/save/reset over the fPort-85 downlink port) fired at a fixed
8 s, but a failed `lorawan_send()` requeues the Ack with a 15 s retry backoff — the reboot always
won and dropped the RAM-only queued Ack. **Fix:** the action defers in 8 s steps (max 6, ~56 s
cap) while the response queue is non-empty or a TX retry is pending.

### FR-4 — `vendor_reset_allow` silently re-enabled by device/factory reset (`app_config.yml`)

The field had no `persistent:` tier, so `device_reset`/`factory_reset` reset an owner's
deliberate `false` back to the default `true`. **Fix:** `persistent: [device_reset,
factory_reset]` (+ configen regen). `vendor_reset` still restores the default (it only runs when
allow was true anyway). Guarded by the existing generic
`test_reset_ops_preserve_only_their_tier` pytest.

> **HW-verified (2026-08-18, SN 2162199999):** `config vendor-reset-allow false` +
> `settings save` → `settings device-reset` → `vendor-reset-allow` still `false` after the
> reset (other volatile config correctly back at defaults, identity/LoRaWAN keys untouched).
> Restored to `true` afterwards.

### FR-5 — debug `ats lrw compose` could feed the real uplink a stale snapshot (`app_compose.c`)

The debug probe and the real TX path share one snapshot state machine as interleavable per-frame
work items on `m_work_q`; a periodic report landing mid-debug-session drained the *debug*
session's remaining groups as the real over-the-air uplink (milder sibling of #340 M16).
**Fix:** the active session is tagged debug/real — the real path drops a leftover debug snapshot
and composes fresh; the debug probe returns `-EBUSY` during an in-flight real report.

### FR-6 — smaller items in the same batch

- `nfc read <off> <len>` shell: `off + len` integer wraparound bypassed the range check →
  potential 512 B+ read past `m_buf` (dev-shell only). Bounds now checked per-operand.
  HW-verified 2026-08-18: `nfc read 10 4294967286` rejected; boundary `496 16` accepted,
  `496 17` rejected; no crash, uptime monotonic.
- Boot path: extra IWDG feed after the 5 s LED carousel — the init chain below gets the full
  10 s budget instead of the remainder (thin-margin hardening, no observed overrun).
- Dead code removed: `app_history_is_enabled()`, `app_history_sensor_name()`,
  `app_settings_erase()` (the shell command uses the internal `erase()` directly),
  `app_machine_probe_enable/disable_tilt_alert()` (+ the orphaned static
  `lis2dh12_disable_alert()`; tilt alert is armed internally at scan time, `get` stays).
- Noted, deliberately NOT changed: `tx_send_queued()` retries responses/alarms without a cap —
  unlike bulk telemetry/history these are low-volume and precious, and the backoff retry
  eventually succeeds; a cap would only convert late delivery into silent loss.

---

## Run record

| Field | Value |
|-------|-------|
| Firmware version | v1.4.0 |
| Build variant | debug / release |
| Network(s) | TTN / ChirpStack |
| Tester | |
| Date | |
| Result | _N_ / _M_ passed |
