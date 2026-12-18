# Alarms

An alarm is a latched condition (activate / deactivate edge) or a one-shot event
reported on fPort 3 (`AlarmReport`, see [event-log.md](event-log.md)), in
`get_info` → `active_alarms` and in the `device_status` bits. Two kinds exist:

- **User alarms** — the 64 configurable rules (`alarm set …`, `set_param alarms`).
  Their `rule` is the rule index, JSON `"alarm_N"`.
- **Built-in device alarms** (#601) — raised by the firmware itself, no rule to
  configure: a sensor stopped reporting, a 1-Wire slot holds the wrong device,
  low battery, a restart after a crash.

## Rule numbering

`AlarmEvent.rule` / `AlarmStatus.rule` is one byte split into sections. A
built-in type has a fixed rule = section start + its code, so the compact and
raw event formats (which carry only the rule) still name the type.

| Section | Wire rule | JSON `rule` | Content |
|---|---|---|---|
| user | 0x00–0x3F | `alarm_0` … `alarm_63` | configured rules |
| sensor | 0x40–0x5F | `sensor` | `no_data`, `sensor_mismatch` |
| power | 0x60–0x6F | `power` | `battery_low` |
| system | 0x70–0x7F | `system` | `restart` |
| radio | 0x80–0x8F | `radio` | reserved |

0xFA–0xFD are event log markers and never appear as an alarm rule. The raw
event format carries 7 bits: a rule above 0x7E is sent as 0x7F (decoded as
`radio`). An unknown rule decodes as `rule_N`, an unknown type as `type_N`.

Firmware before v2.1 sent built-in alarms with rule 0xFF (0xFE + type `low` for
the battery) and `AlarmStatus` without a rule; the decoder maps them to the
type's section (`battery_low` for the old battery alarm).

## Types

The registry is `app/src/app_alarm_types.yaml`; `west alarmgen
app/src/app_alarm_types.yaml` generates the C header, the proto enum, the
decoder tables, `app/decoder/alarm_types.json` (a CI artefact for backends) and
the table below. Numbering is append-only.

<!-- BEGIN GENERATED ALARM_TYPES -->
| Type (`type`) | id | `rule` | Wire rule | Latched | LED / buzzer | `device_status` bit | Value | Since | Description |
|---|---|---|---|---|---|---|---|---|---|
| `low` | 1 | `alarm_{n}` | 0..63 (rule index) | yes | rule | - | channel | 1.0 | Threshold rule: value below `lo` |
| `high` | 2 | `alarm_{n}` | 0..63 (rule index) | yes | rule | - | channel | 1.0 | Threshold rule: value above `hi` |
| `trigger` | 3 | `alarm_{n}` | 0..63 (rule index) | yes | rule | - | channel | 1.0 | State / rate rule fired |
| `no_data` | 4 | `sensor` | 0x40 | yes | LED + buzzer | 4 | missing_mask | 2.0 | A sensor stopped reporting (motherboard channel, 1-Wire device or one of its chips) |
| `sensor_mismatch` | 5 | `sensor` | 0x41 | yes | LED + buzzer | 6 | sensor_type | 2.0 | A 1-Wire slot holds a device of another type than sensorN_type |
| `battery_low` | 6 | `power` | 0x60 | yes | LED + buzzer | 5 | channel | 2.0 | Battery voltage below battery_level (recovers 0.3 V above it) (`battery_level`) |
| `restart` | 7 | `system` | 0x70 | one-shot | - | 7 (120 s) | reset_cause | 2.1 | The device restarted after a crash (watchdog or fault) |
<!-- END GENERATED ALARM_TYPES -->

## Behaviour

### `no_data` — a sensor stopped reporting

- Motherboard: every channel marked `liveness` in `app_sensor_types.yaml`
  (SHT4x, barometer, OPT3001 illuminance, accelerometer orientation, analog
  inputs) while its capability is on. Turning the capability off clears the
  alarm (deactivate edge). JSON: `channel`.
- 1-Wire device (whole device does not answer): `channel: "device"` (wire
  channel 255). It holds any chip alarm latched before it.
- 1-Wire chip (device answers, one chip does not): JSON `part` (e.g.
  `lis2dh12`) and `missing` — the chip's channels that did not report (the
  wire `value` is a bit mask of channel numbers). A chip that never reported
  since the slot was armed (not fitted) is not watched. The machine probe
  `tilt` latch is not part of the LIS2DH12 health: a chip that still reads its
  latch but delivers no samples is in alarm.
- Fires after the input is missing for 5 s past one sample sweep; clears on the
  first good sample.

### `sensor_mismatch`

A 1-Wire slot holds another device type than `sensorN_type`. `sensor_type` =
expected type, JSON `detected_type` = the type found. Suppresses `no_data` of
that slot.

### `battery_low`

Battery voltage below `battery_level` (mV, 0 = off); clears 0.3 V above it.
`channel: "battery-voltage"`, `value` in V.

### `restart` — one-shot

Sent once after a boot that followed a crash (IWDG reset, fault; brownout code
reserved), not after a normal power-on or a requested reboot. No deactivate
edge. `device_status` bit 7 (`alarm_restart`) stays set for 120 s. JSON:

- `reset_cause`: `iwdg` | `fault` | `brownout`
- `crash_count`: consecutive crash boots (0–7, saturated)
- `boot_guard`: the boot guard is holding the device in safe mode

### After a boot

Events raised in the first `2 × interval_sample + 10 s` after boot carry
`AlarmEvent.boot = true` (decoder: `boot: true` on the alarm and on the
report): the alarm reflects the state found at start-up rather than a new
change.

## JSON examples

```json
{ "slot": "s2", "sensor_type": "machine-probe", "part": "lis2dh12",
  "missing": ["accel-x", "accel-y", "accel-z"],
  "rule": "sensor", "type": "no_data", "event": "activate", "time": 1780000000 }

{ "slot": "s1", "sensor_type": "dallas", "channel": "device",
  "rule": "sensor", "type": "no_data", "event": "deactivate", "time": 1780000060 }

{ "slot": "mb", "channel": "battery-voltage", "value": 2.15,
  "rule": "power", "type": "battery_low", "event": "activate", "time": 1780000000 }

{ "slot": "mb", "reset_cause": "iwdg", "crash_count": 1, "boot_guard": false,
  "rule": "system", "type": "restart", "event": "activate", "boot": true,
  "time": 1780000000 }
```
