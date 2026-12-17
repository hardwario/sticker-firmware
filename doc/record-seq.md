# Telemetry `record_seq` and `req_history` by sequence (#554)

Exact detection of lost telemetry reports and re-request of the missing
history records over LoRaWAN.

## Wire format

| Message | Field | Meaning |
|---|---|---|
| `Telemetry` (fPort 2) | `record_seq = 32` | Low 7 bits (0..127) of the absolute ordinal of the history record the report's measurement was stored as. Consecutive reports count up by 1 mod 128; a jump = number of lost reports. Absent when the report stored no record (history off, forced / triggered report, dropped record) and on compact fPort 11 frames. |
| `Command.ReqHistory` | `ranges = 3` (packed) | Up to 8 pairs (`seq_from`, `count`), count 1..128. |
| `Command.ReqHistory` | `seqs = 4` (packed) | Up to 20 single record seqs. |
| `Command.ReqHistory` | `priority = 5` | #592: absent / `0` = the periodic report keeps its interval (#569), a replay frame goes only if it ends, with its duty-cycle pause, before the next report. `1` (values above act as 1) = stream ahead of the report schedule; alarms and the bulk-cap reserve (#572) still come first. A priority request also lifts a replay already streaming. |
| `Response.HistoryFrame` | `first_ord = 12` | Absolute ordinal of the frame's first record (record j = `first_ord + j`). |
| `Response.HistoryFrame` | `oldest_ord = 13` | Oldest record still stored. On the empty answer (nothing asked is stored) and on the first frame of a replay by sequence when it fits. |

A seq resolves to the newest stored record with those low 7 bits. One selector
per request (`BAD_REQUEST` for an odd `ranges` or both selectors,
`OUT_OF_RANGE` for seq > 127 or count 0 / > 128).

Decoder JSON (fPort 85), same shape as `req_events`:

```json
{ "seq": 41, "command": "req_history", "req_history": { "ranges": [[105, 3], [111, 2]] } }
{ "seq": 42, "command": "req_history", "req_history": { "seqs": [109, 110] } }
{ "seq": 43, "command": "req_history", "req_history": { "from_unix": 1796290000, "to_unix": 1796293600 } }
{ "seq": 44, "command": "req_history", "req_history": { "ranges": [[105, 3]], "priority": 1 } }
```

The encoder still accepts a flat `ranges` list (`[105, 3, 111, 2]`) and
produces the same bytes; the decoder returns pairs.

Host side: extend the 7-bit seq with `full = prev + ((seq - prev_seq) & 0x7F)`.

## Compatibility with FW v2.0

Checked field by field against `v2.0.0:app/src/app_config.proto`: none of
the 335 v2.0 fields / enum values changed number, type or label; #554 only adds
fields. Event log fields (`Telemetry.event_seq = 33`, `event_lost = 34`)
leave 32 for `record_seq`.

- **New host, v2.0 device:** v2.0 never sends `record_seq`, `first_ord`,
  `oldest_ord`; the decoder leaves them out and the host keeps time-based loss
  detection.
- **v2.0 host / decoder, new device:** unknown fields 32 (Telemetry) and 12/13
  (HistoryFrame) are skipped by protobuf, all v2.0 fields decode as before.
- **`req_history` with only `from_unix` / `to_unix`:** unchanged behaviour.
- **Caution:** a v2.0 device ignores `ranges` / `seqs` and treats such a
  `req_history` as "no window" = **full history replay** (long airtime). The
  host must request by sequence only from a device that sends `record_seq`
  (which it has to, to know any seq at all).
- #554 adds no setting and does not change the history record layout in
  flash; the ordinal it reports already existed in v2.0.

Note: `record_seq` names the history record captured at the report's slot.
The telemetry values are composed at send time (after the fleet jitter) from
the newest sample, so with a short `interval_sample` they can differ slightly
from the stored record (HW: 23.92 °C in the report vs 23.84 °C in record 109).

## HW verification (2026-12-03)

STICKER SN 2162165146, release image (main with #561 merged + #556), EU868,
lab ChirpStack v4, interval 60 s, event log on.

| Test | Result |
|---|---|
| Telemetry after join | first report (boot) without `record_seq`, then 109, 110, 111, 112 … consecutive, together with `event_seq` |
| `req_history` `seqs:[109,110]` | one HistoryFrame, `first_ord` 109, records 109, 110 |
| `ranges:[105,3, 111,2]` | two frames: `first_ord` 105 (records 105–107, `oldest_ord` 0), `first_ord` 111 (111–112) |
| `seqs:[120]` (not stored) | empty HistoryFrame, `oldest_ord` 0 |
| `ranges:[1,2,3]` (odd) | Error `BAD_REQUEST` |
| v2.0 style `from_unix`/`to_unix` | 4 records, `first_ord` 113, 60 s apart |
| `req_events` `seqs:[10,11]` (#561) | fPort 4 replay, events 10, 11 |
