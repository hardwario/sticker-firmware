# Alarm log

The alarm log keeps **every alarm edge** (activate / deactivate of any alarm
rule or built-in watchdog) and uploads them in batches as `AlarmReport` on
**fPort 3** (LoRaWAN and P2P, #597). It replaced both the per-window fPort-3
alarm detail and the separate fPort-3 event log: there is one alarm uplink,
and every event carries a **sequence number (seq)**, so a receiver sees gaps
and can ask the device to send missing events again (`req_events`). The same
log can be read on site over **NFC** (`req_events_page`).

The alarm state in the fPort-2 report is unchanged.

## Configuration

All parameters are in the `alarms` group (shell `config <name>`, NFC, downlink
`set_param`).

| id | name | default | meaning |
|---|---|---|---|
| 25 | `alarm_send_count` | 1 | Upload when this many new events wait (1–64) |
| 26 | `alarm_send_interval` | 0 | Upload at latest N s after the first waiting event (0 = off, max 86400) |
| 27 | `log_split` | 13 | Percent of the history partition given to the alarm log (0–100) |
| 28 | `event_format` | full | fPort-3 format: `full`, `compact`, `raw` |

Upload happens on whichever trigger fires first (count or interval). With the
default `alarm_send_count 1` every edge goes out at once, as the old fPort-3
detail did. Edges of the built-in alarm types marked `immediate` in
`app/src/app_alarm_types.yaml` (`no_data`, `sensor_mismatch`, `restart`) always
upload at once, whatever the triggers say. Built-in alarms and their rule
numbers: [alarms.md](alarms.md).

Removed in #597: `alarm_limit` (id 1), `event_log_enable` (22),
`alarm_send_detail` (23), `alarm_send_report` (24), `event_flush_count` /
`event_flush_interval` (old meaning of 25 / 26). The log is always on.

Uploads respect the radio data hold (after a downlink burst or a duty-cycle
hold) and wait for a free alarm TX slot; a batch that does not fit the current
DR budget at all is retried after 60 s.

`log_split` gives `max(2, round(14 × pct / 100))` flash pages; **0 keeps the
log in RAM only** (see below). Changing the page count **erases the whole
partition** (history and alarm log) on the next boot, and the **seq restarts
at 1**: a receiver that sees a seq lower than the last one received treats it
as a new log (compare `oldest_seq`). A pct change that keeps the page count
(e.g. 13 → 10) erases nothing.

Upgrade from v2.0 (no alarm log, history on 16 pages) erases the history once:
the partition shrank to 14 pages with the data partition (#596). Downgrade is not supported.

### Capacity

The history partition has 28 KB = 14 flash pages of 2 KB (32 KB / 16 pages
before #596). One page holds
**126 records** (16 B record; events plus a few SENT / GAP / boot markers).

| `log_split` | alarm log | history |
|---|---|---|
| 0 % | RAM: 2 × 24 = 48 events, lost on reset | 14 pages |
| 1–17 % (default 13) | 2 pages = 252 events | 12 pages |
| 25 % | 4 pages = 504 events | 10 pages |
| 50 % | 7 pages = 882 events | 7 pages |
| 75 % | 11 pages = 1386 events | 3 pages |
| 100 % | 14 pages = 1764 events | none |

History holds `1757 B / sample size` records per page (for example 439 records
of 4 B).

**RAM mode (`log_split 0`)** uses the same ring in a 2-page RAM buffer. Nothing
is written to flash; a reset loses the unsent events and the seq starts again
at 1 (persistent seq is #596).

### Boot segments (#593)

A boot no longer opens a new page. A page holds up to **4 segments**; each
boot that cannot continue the head page's segment starts a new one with a BOOT
marker record (rule 0xFB, value bit 0 = clock synced). A segment of an
unsynced boot is stamped with that boot's uptime; when the clock syncs it gets
its uptime-to-unix offset as a SEGFIX record (rule 0xFA) in the same page (the
first segment keeps the offset in the page header as before). One slot per
page is kept free for that fix-up. A boot with both the head segment and the
clock synced goes on without a marker (#551 EL-8). Only a fifth segment opens
a new page, so unsynced reboots no longer evict pages.

SENT records (upload position) go in the head page whenever it has room, from
any boot. A seq jump (pending queue overflow) is a GAP record in the head page,
not a new page.

### Burst: unsent events can be evicted

The ring evicts its oldest page when it needs a new one, **whether or not its
events were uploaded**. Uploading is limited by the duty cycle (see
[Duty cycle](#duty-cycle)), so a burst longer than the ring can buffer loses
its oldest unsent events. They count in `lost`, `oldest_seq` moves past them
and a `req_events` for them answers nothing. One page is always the open write
page, so the safe backlog is one page less than the capacity:

| `log_split` | capacity | safe unsent backlog | DR0 drain (~200 events/h) | DR5 drain |
|---|---|---|---|---|
| 13 % | 252 | ~126 | ~40 min | minutes |
| 25 % | 504 | ~378 | ~2 h | minutes |
| 50 % | 1008 | ~882 | ~4.5 h | minutes |
| 75 % | 1512 | ~1386 | ~7 h | minutes |
| 100 % | 2016 | ~1890 | ~9.5 h | minutes |

The DR0 rate comes from the #527 bench (209 events in the first hour with the
per-band duty cycle).

Recommendation:

* Size `log_split` so that the longest expected burst (events per hour × hours
  of bad coverage) fits the safe backlog. Motion on a machine with long busy
  periods: 75 % or 100 %; occasional alarms: the default 13 %.
* Use `event_format raw` (3 B per event) and a higher `alarm_send_count` for
  frequent edges: more events per frame drain the backlog fastest.
* Watch `lost` (shell `eventlog info`) and gaps below `oldest_seq` on the
  receiver; a growing gap means the ring is too small for the traffic.

## Time

Events carry unix time once the clock is synced. The RTC keeps the time over a
reset, so only a power loss (battery change) starts a boot without time. Such a
boot stamps its events with uptime: they go out with `time_synced = false` and
`base_time` = seconds since that boot. When the clock syncs in the same boot the
page gets a fix-up (stored in flash) and its events go out in unix time; a boot
that never synced keeps uptime for good and is sent in its own frames, never
mixed with synced events.

## Sequence numbers

* Every event gets the next number of a global counter starting at 1. The
  counter never restarts: after a reboot it continues after the newest event
  in flash (no extra flash write: the page header stores the seq of its first
  event, the following events count on).
* An edge that could not be stored (pending queue full during a burst of more
  than 32 edges) keeps its seq **unused**: the receiver sees a gap. In flash
  the jump is a GAP record (rule 0xFC, value = seqs skipped) in the same page.
* A page evicted from the full ring takes its events with it. They are counted
  in `lost` (RAM counter) and the oldest retained seq (`oldest_seq`) moves on.
* Known blind spot: edges still waiting in RAM (milliseconds after the edge)
  when the device resets give their seqs to the next events; that loss leaves
  no gap.

## fPort 3 formats

Every batch is self-contained; a large batch is split into several frames,
each with its own `first_seq`. A frame never exceeds the current DR budget
(min of 64 B and the LoRaWAN max payload, e.g. 51 B at EU868 DR0-2). If the DR
drops after the batch was laid out and the radio refuses a frame, or the radio
gives a frame up after its retries, its events are re-sent once as a replay
(sized for the current budget). A re-send that is dropped again is left to the
receiver (seq gap, `req_events`). These re-sends are queued apart from
`req_events`, so a downlink request does not cancel them. If not even one event fits
(US915 DR0, 11 B) the upload waits for the next flush and nothing is marked sent.

### raw (`event_format raw`, first byte 0x03)

| offset | size | field |
|---|---|---|
| 0 | 1 | version `0x03` |
| 1 | 4 | `base_time` u32 LE (unix s when synced, else uptime s) |
| 5 | 1 | flags: bit0 time synced, bit1 replay, bit2 per-event seq delta |
| 6 | 4 | `first_seq` u32 LE: seq of the first event |
| 10 | 4 | `oldest_seq` u32 LE, **only when replay** |
| … | 3 or 4 | per event |

Per event:

| size | field |
|---|---|
| 2 | `rel_s` u16 LE, seconds after `base_time` |
| 1 | `edge << 7 \| rule` (rule 0x00..0x7E as in [alarms.md](alarms.md); a rule above 0x7E is sent as 0x7F) |
| 1 | seq delta from the previous event, **only with flag bit2** (replay of non-consecutive events) |

Header 10 B (14 B for a replay), 3 B per event: 18 events fit 64 B (17 in a replay).
A raw batch spans at most 65535 s (`rel_s` is 16 bits); a longer one is split.

### full / compact (first byte 0x01 / 0x02)

Protobuf `AlarmReport` (the fPort-3 message) after the version byte:

| field | id | meaning |
|---|---|---|
| `base_time`, `total`, `events`, `time_synced`, `page_index`, `page_count` | 1–6 | as in `full` |
| `first_seq` | 7 | seq of the first event in this frame |
| `replay` | 8 | answer to `req_events` |
| `oldest_seq` | 9 | oldest retained seq (replay) |
| `AlarmEvent.seq` | 12 | the event's own seq, only where it is not previous + 1 |

`full` carries the whole event (slot, channel, type, value). `compact` (version
byte 0x02) carries only `rule`, `edge`, `rel_s`: the rule index identifies the
rest. 8 events per frame.

### Decoder output

```json
{ "format": "raw", "time_synced": true, "first_seq": 81,
  "alarms": [ { "seq": 81, "rule": 2, "event": "activate",   "time": 1794254190 },
              { "seq": 82, "rule": 3, "event": "activate",   "time": 1794254192 },
              { "seq": 83, "rule": 0, "event": "deactivate", "time": 1794254192 } ] }
```

`format` is `raw`, `compact` or `full`. An unsynced batch has `"time": null`;
a raw event then carries `"uptime_s"` (that boot's uptime), so the events keep
their order and spacing. `first_seq` stays: the gap detection below reads it.

A replay adds `"replay": true, "oldest_seq": N`.

### Size comparison (motion every 60 s = 2 edges/min, upload every 15 min = 30 events)

| format | frames | bytes |
|---|---|---|
| full | 4 | ~200 B |
| compact | 4 | ~160 B |
| raw | 2 | 10 + 30 × 3 = 100 B |

## Re-sending events: `req_events` (downlink, fPort 85)

The device re-sends retained events as fPort-3 frames with the replay flag.
One selector per request:

| selector | fields | use |
|---|---|---|
| time window | `from_unix`, `to_unix` | audit of a period (unsynced events always pass) |
| seq ranges | `ranges`: pairs `[seq_from, count]`, max 8 | missing whole frames |
| single seqs | `seqs`: ascending, max 20; on the wire first absolute, then deltas | scattered missing events |

```json
{ "seq": 41, "command": "req_events", "req_events": { "ranges": [[20, 3], [77, 6]] } }
{ "seq": 42, "command": "req_events", "req_events": { "seqs": [13, 50, 100, 131] } }
{ "seq": 43, "command": "req_events", "req_events": { "from_unix": 1794224900, "to_unix": 1794225100 } }
```

Both fit one 51 B downlink (DR0). Any selector may add `"priority": 1`: the
replay pages then skip the bulk reserve kept for telemetry and alarms (#569);
the MAC duty cycle still applies; a plain replay held by the reserve at that
moment goes too. Without it, at DR0 with a short report
interval the reserve can be 0 and the replay waits up to an hour.

The answer:

* selected events still in flash, in seq order, `replay = true`, `oldest_seq`;
* events that never existed (dropped seqs, seqs not reached yet) are skipped;
* nothing selected: one **empty replay frame** with `oldest_seq` and
  `first_seq` = the next seq the device will assign.

Errors (fPort 85), split the same way as `req_history` (#554):

* `BAD_REQUEST`: malformed selector, an odd number of `ranges` values or
  `ranges` together with `seqs`;
* `OUT_OF_RANGE`: a range with `count` 0, a range or a seq past `UINT32_MAX`;
* `HISTORY_UNAVAILABLE`: the event log is not running (off, no storage);
* `NOT_READY`: outside LoRaWAN.

### Recovering lost events (receiver side)

1. Remember the highest seq received per device.
2. A frame whose first seq is higher than expected = gap. Ask for the missing
   seqs (`ranges` for runs, `seqs` for single ones). One request per gap is
   enough, the device answers within the duty-cycle budget.
3. Seqs below `oldest_seq` of the answer are gone for good (evicted).
4. Seqs not returned while `>= oldest_seq` never existed (dropped in a burst).
5. Duplicates (replays, repeated uplinks) are identified by seq.
6. Tail (#551 EL-9): every fPort 2 telemetry report carries `event_seq` (seq of
   the newest edge, absent until the first edge is logged) and `event_lost` (unsent events lost since boot, absent
   while 0) while the log is active. When `event_seq` is above the highest seq
   received, the last fPort 3 frame(s) were lost: ask for the rest with
   `ranges`. Without it a lost last batch would stay unnoticed until the next
   edge. Not in the compact 11 B tier (fPort 11).

Example (verified on HW): frames with seq 2433..2437 were lost while the device
was disabled on the network server.

```text
uplink  fPort 3  first_seq 2430, 3 events        -> expect 2433 next
uplink  fPort 3  first_seq 2438, 3 events        -> gap 2433..2437 (5)
downlink fPort 85 08f7038a02051a03811305
         = { "seq": 503, "command": "req_events", "req_events": { "ranges": [[2433, 5]] } }
uplink  fPort 3  first_seq 2441, 1 event         (downlink rides on this uplink's RX window)
uplink  fPort 3  replay, first_seq 2433, 5 events -> gap filled
```

Receiver sketch (JavaScript, `decodeUplink` from `decoder.js`):

```js
// state per device: { next: null, missing: [[from, count], ...] }
function onEventFrame(st, d) {            // d = decodeUplink(...).data, fPort 3
  if (d.replay) {
    d.events.forEach(e => fill(st, e.seq));                    // remove from st.missing
    st.missing = st.missing.filter(([f, n]) => f + n > d.oldest_seq); // evicted = gone
    return;
  }
  if (st.next !== null && d.first_seq > st.next)
    st.missing.push([st.next, d.first_seq - st.next]);         // lost frame(s)
  else if (st.next !== null && d.first_seq < st.next && !isDuplicate(st, d))
    st.missing = [];                                           // new log (log_split change)
  st.next = d.first_seq + d.events.length;
}
// Then, when st.missing is not empty and no request is pending (or it timed out):
// encodeDownlink({ data: { seq: n, command: "req_events",
//                          req_events: { ranges: st.missing.slice(0, 8) } } })  -> fPort 85
```

Retry an unanswered request a few times (the device may not have had an
uplink to receive it on), then give the range up.

### No acknowledgement

fPort-3 frames go unconfirmed (fire and forget). A LoRaWAN confirmed uplink
would only confirm delivery to the network server and costs a gateway downlink
per frame; the receiver finds missing events by seq and asks for them with
`req_events` (above).

Events count as sent once their frame is queued, not when it is on air. A frame
the radio drops itself (over the DR budget, queue reset) is replayed
automatically (`app_eventlog_frame_dropped()`); a frame lost over the air is
found by the receiver from the seq gaps and from `event_seq` in telemetry.

## NFC read: `req_events_page`

Client-driven, stateless (like `req_history_page`). Each tap returns one
`Response.event_page` (an `AlarmReport`) with up to 6 events:

| request field | meaning |
|---|---|
| `start_seq` | cursor (omitted = oldest retained) |
| `from_unix`, `to_unix` | optional time window |

| reply field | meaning |
|---|---|
| `events`, `first_seq`, `base_time`, `time_synced` | as on fPort 3 (full) |
| `oldest_seq` | oldest retained seq |
| `next_seq` | pass back as `start_seq` for the next page |
| `has_more` | false = the end of the log |

```json
{ "seq": 5, "command": "req_events_page", "req_events_page": { "start_seq": 81 } }
```

Loop: `start_seq = 0` → read → `start_seq = next_seq` while `has_more`. Reading
over NFC does not change what is uploaded over LoRaWAN. Note: the event log uses
the NFC mailbox (ST25DV FTM), so the reader must support raw ISO 15693 custom
commands (for example ACS ACR1552U or a phone).

## Duty cycle

The event log only queues frames. Since #527 the LoRaWAN duty cycle is
enforced only by LoRaMAC, per band (EU868 with the CFList: 865–868 MHz and
868.0–868.6 MHz, 1 % each = 2 % in total). When LoRaMAC refuses a frame,
`app_radio` holds it for the wait LoRaMAC reports (+100 ms) and sends it then,
so a large backlog (hundreds of events) is spread over time automatically.
The application ledger (1 % sliding hour) limits only P2P. Details:
[lorawan-duty-cycle.md](lorawan-duty-cycle.md).

Bench (DR0, `raw`): 209 events before the first hold (107 with the old single
1 % ledger), and the regular telemetry went out 2.5 min after the hold
instead of ~1 h.

## Shell (debug / bench images)

| command | |
|---|---|
| `eventlog info` | state, next / oldest seq, seq span of every page |
| `eventlog flush` | upload pending events now |
| `eventlog req time <from> <to>` / `rng <seq> <count> …` / `seq <seq> …` | replay as by downlink |
| `eventlog page [seq]` | what one NFC read returns |
| `alarm sim <rule> on\|off [low\|high\|trigger] [value]` | inject an alarm edge |
| `accel sim <s> [period_ms]` | simulate accelerometer motion |

The bench image with the flash ring:
`west build -b sticker sticker/app -- -DEXTRA_CONF_FILE="debug.conf;debug-history-flash.conf;debug-evlog.conf" -DEXTRA_DTC_OVERLAY_FILE=debug-history-flash.overlay`
(16 KB partition = 8 pages: `log_split 25` gives 2 pages there).

## Tests

* `tests/eventlog` (native_sim flash simulator): seq, reboot recovery, overflow
  gap, eviction, replay selectors, raw framing, NFC export paging.
* `tests/cmd`: `req_events` / `req_events_page` dispatch, NFC page size.
* `app/decoder/decoder.test.js`: all fPort-3 formats, replay, `req_events`,
  `req_events_page`. CI runs the same tests on
  `decoder.tts.js`.

## HW verification (#551, 2026-12-03, before #597: fPort 4, old parameters)

Release image of #561 + #562 on STICKER 2162165146, LoRaWAN EU868 via the lab
ChirpStack v4, configured only by downlink `set_param` (`event_log_enable`,
`log_split 25`, `event_flush_count 1`, `alarm_0` threshold moved across the
measured temperature):

* Alarm edges (threshold activate/deactivate, W1 `no_data`) arrive on fPort 3
  with seq 1..8 and synced unix time, one batch per flush.
* fPort 2 carries `event_seq` = newest seq (3 → 4 → 5 → 8); `event_lost` absent
  (0).
* Seq continues across a reboot (`set_param save`): 5 before, 6..8 after.
* `req_events` `ranges [[1, 9]]` after the reboot replays all 8 events in
  3 frames, `replay = true`, `oldest_seq = 1`; nothing lost or duplicated.
* A pending downlink is dropped by the network server on the re-join after a
  reboot: repeat `req_events` once the device is back.
