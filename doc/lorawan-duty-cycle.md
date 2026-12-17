# LoRaWAN duty cycle

How a STICKER on LoRaWAN keeps the regional duty cycle, and what it means for
the uplink capacity (#526).

## Who enforces it

**LoRaMac alone.** It keeps time credits **per band** (the bands of
`RegionEU868`, ETSI EN 300 220) and, for every frame, picks a channel of a band
that still has credits. Only when every band with an enabled channel is out of
credits does it refuse the frame (`LORAMAC_STATUS_DUTYCYCLE_RESTRICTED`).

The application then holds the frame for exactly the wait the MAC computed
(`lorawan_get_duty_cycle_wait_ms()`, from the sticker-zephyr fork) plus 100 ms,
and notes the hold for the M-2 stale-uplink check, so a node held by the duty
cycle is never forced to rejoin (F29). Nothing is retried blindly.

The app ledger (`app_radio_duty_*`) runs without a limit on LoRaWAN: it only
reports the air of the trailing hour (`airtime_hour` in `get_radio_state`).
On P2P it still enforces the limit (doc/p2p.md §6.6).

Before #526 the ledger enforced **one 1 % allowance over all bands** on EU868,
on top of the MAC. That was half of the legal air with the usual channel plan,
and a full ledger held every uplink, telemetry included, for up to an hour.

## EU868 bands

| Channels | Band | Limit | Source |
|---|---|---|---|
| 868.1 / 868.3 / 868.5 MHz | 868.0–868.6 MHz | 1 % | default channels |
| 867.1, 867.3, 867.5, 867.7, 867.9 MHz | 865.0–868.0 MHz | 1 % | CFList at join |
| 868.7–869.2 MHz | | 0.1 % | not used by the usual plan |
| 869.4–869.65 MHz | | 10 % | RX2 only in the usual plan |

With the usual 8-channel plan (ChirpStack `eu868`, TTN) a STICKER therefore has
**2 × 36 s of air per hour**.

**Network requirements: none.** The 867.x channels come in the standard CFList
and an 8-channel gateway listens on all of them. A network that sends no CFList
leaves only the three default channels, i.e. one band and 1 % (the same as
before #526).

Notes:

- The MAC credits live in RAM. A reboot or a rejoin starts with full credits,
  but before the join LoRaMac applies its own stricter join duty cycle
  (first hour 36 s, then 36 s per 10 h, then 8.7 s per 24 h).
- Other regions: US915/AU915 have no duty cycle (dwell time only), AS923
  follows its band plan in LoRaMac. The ledger has no limit there either.

## Capacity (EU868, DR0 / SF12, bench 2026-11-12)

Event log in `event-format raw`: 10 B header + 3 B per event, i.e. 13 events
in a full 51 B frame (~2.8 s of air at SF12). Burst of 400 alarm edges, fixed
DR0, ChirpStack v4, 8-channel gateway:

| | 1 % ledger (before) | LoRaMac per band (after) |
|---|---|---|
| frames until the duty cycle holds | 13 (10 on fPort 4) | 22 (18 on fPort 4), both bands |
| events in them | 107 | 209 |
| ≈ events per hour at DR0 | ~110–130 | ~220–260 |
| next uplink after the hold | after the oldest air left the hour (> 20 min, telemetry held too) | telemetry 2.5 min later |

At DR5 (SF7) a full frame takes ~0.1–0.3 s of air, so the duty cycle is
rarely the limit there.

## Reserve for telemetry and alarms (#569)

Bulk uplinks (a `req_history` replay on fPort 85, `req_events` alarm-log replays on fPort 3;
regular alarm-log batches are alarms, not bulk, since #597)
may use only part of the hourly air, so a long backlog never takes the air that
the periodic report (fPort 2) and the alarms (fPort 3) need.

- Bulk frames have their own sliding-hour ledger. A bulk frame goes only while
  `bulk air + frame <= cap`, where
  `cap = allowance - report air per hour - 2 × largest frame`.
- `allowance` is the P2P limit, or 36 s (1 % of one sub-band) on LoRaWAN. On
  US915 / AU915, which have no duty cycle, the same cap keeps a backlog within
  the network's fair use.
- `report air per hour` comes from the last whole report, scaled to
  `interval_report`. Before the first report it is one full frame per interval.
- A held bulk frame waits for the time the bulk ledger frees room. This is not
  a failure and does not count as a retry.
- If the report alone fills the allowance, the cap is 0 and the bulk data waits.
  Raise the DR or lengthen `interval_report`.
- A replay also gives way between two frames: a queued alarm goes first, then a
  due report, then the replay continues from its cursor.
- Debug builds: `ats radio bulk_cap <ms>` sets a fixed cap (0 = computed).
- A replay frame goes only if it ends before the next periodic report,
  including the pause the duty cycle imposes after it:
  `air + air × 3600 s / allowance + 3 s (RX windows) <= time to the report`
  (× 100 at 1 %). Otherwise it waits for the report and continues after it.
  "Time to the report" is up to the slot plus this node's uplink phase; while a
  report run is sampling or its pre-send jitter is pending, nothing fits. The
  check uses the same allowance as the cap, so on US915 / AU915 it is equally
  conservative. Event-log pages (fPort 4) are not gated by this.
- `req_history` with `priority: 1` (#592) skips this check: the replay streams
  as the duty cycle and the cap allow, and a report may be delayed by the
  pause after a replay frame.

Worked examples (EU868, allowance 36 s/h, airtimes rounded):

| DR / frame | `interval_report` | report air / h | 2 × frame (alarm reserve) | bulk cap / h | bulk frames / h |
|---|---|---|---|---|---|
| DR5, ~100 ms | 300 s | 12 × 0.1 = 1.2 s | 0.2 s | ≈ 34.6 s | ≈ 150–300 (by frame size) |
| DR5, ~100 ms | 60 s | 60 × 0.1 = 6 s | 0.2 s | ≈ 29.8 s | ≈ 130–250 |
| DR0, 51 B ≈ 2.5 s | 300 s | 12 × 2.5 = 30 s | 5 s | ≈ 1 s | 0 (a frame needs 2.5 s) |
| DR0, 51 B ≈ 2.5 s | 60 s | 60 × 2.5 = 150 s | 5 s | 0 | 0 – report alone exceeds the allowance |

Fit before the next report (EU868, 1 %): DR5 ~100 ms needs ~13 s, so it
rarely matters; DR0 51 B ~2.5 s needs ~253 s, so at `interval_report` 300 s at
most one frame fits per interval, and at 900 s about three.

At DR0 a backfill effectively stops: telemetry and alarms keep priority and the
replay waits. Raise the DR (ADR) or lengthen `interval_report` to make room.

## Checking it on a device

- `ats device info` → `Radio link: … duty hold N s`: how long sends have been
  refused by the duty cycle.
- `get_radio_state` → `airtime_hour`: air of the trailing hour (can exceed
  36 s on EU868, up to ~72 s with two bands).
- ChirpStack device events: consecutive uplinks alternate between 867.x and
  868.x channels while a backlog drains.

## Debug key `lrw-duty-cycle`

The config key `lrw-duty-cycle` (shell only: `config lrw-duty-cycle
true|false`; not on the config proto, so never over NFC/BLE/LoRaWAN) is in
every build, but only debug images (`debug.conf`,
`CONFIG_APP_LRW_DUTY_CYCLE_KEY=y`) act on it. There `false` turns LoRaMac's duty-cycle enforcement off after each `lorawan_start()`,
so a bench test can send a long DR0 event-log upload in one go. It breaks the
EU868 limits: test networks only. Default `true`; it applies after
`settings save` (reboot) and is not kept by a device/factory reset. A release
build stores the value and ignores it.
