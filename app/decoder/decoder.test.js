// Tests for the STICKER LoRaWAN codec (decoder.js).
// Run: `node --test` (Node >= 18, zero dependencies).
//
// Vectors are HW-verified / current-schema captures. The downlink command hex
// are real DownlinkCommand frames (fPort 85); the uplink hex are real frames.

"use strict";

const test = require("node:test");
const assert = require("node:assert/strict");
const codec = require(process.env.DECODER || "./decoder.js");

const hex = (h) => Buffer.from(h, "hex");
const toHex = (bytes) => Buffer.from(bytes).toString("hex");

// --- Downlink commands (decodeDownlink, fPort 85) -------------------------
// Each entry: hex on the wire <-> the structured command it represents.
const COMMANDS = [
  {
    name: "set_param (lorawan.adr + application interval_report + sensors cap_barometer)",
    hex: "0801120c0a0220011202187822023001",
    data: {
      seq: 1,
      command: "set_param",
      set_param: {
        lorawan: { adr: 1 },
        application: { interval_report: 120 },
        sensors: { cap_barometer: 1 },
      },
    },
  },
  {
    name: "get_param (field lists)",
    hex: "08021a070a010312020407",
    data: {
      seq: 2,
      command: "get_param",
      get_param: { lorawan_field: [3], application_field: [4, 7] },
    },
  },
  {
    // accel_motion_sensitivity is enum-valued (sensors field 10): encode accepts
    // the symbolic name, decode renders it back ("high" = 3).
    name: "set_param (sensors accel_motion_sensitivity enum)",
    hex: "0803120422025003",
    data: {
      seq: 3,
      command: "set_param",
      set_param: { sensors: { accel_motion_sensitivity: "high" } },
    },
  },
  {
    // #55: optional save flag (field 3) commits a multi-message SetParam batch.
    name: "set_param (save flag only)",
    hex: "080912021801",
    data: {
      seq: 9,
      command: "set_param",
      set_param: { save: true },
    },
  },
  {
    name: "reset_counters (hall_left + input_a)",
    hex: "0807520408011801",
    data: {
      seq: 7,
      command: "reset_counters",
      reset_counters: { hall_left: true, input_a: true },
    },
  },
  { name: "get_info", hex: "08032200", data: { seq: 3, command: "get_info" } },
  { name: "settings_save", hex: "08043200", data: { seq: 4, command: "settings_save" } },
  { name: "clock_sync", hex: "08056200", data: { seq: 5, command: "clock_sync", clock_sync: {} } },
  { name: "force_send", hex: "08064a00", data: { seq: 6, command: "force_send" } },
  { name: "reboot", hex: "08083a00", data: { seq: 8, command: "reboot" } },
  { name: "w1_scan", hex: "08097200", data: { seq: 9, command: "w1_scan" } },
  { name: "lrw_reset", hex: "0810820100", data: { seq: 16, command: "lrw_reset" } },
  { name: "lrw_join", hex: "08118a0100", data: { seq: 17, command: "lrw_join" } },
  { name: "enter_calibration", hex: "0812920100", data: { seq: 18, command: "enter_calibration" } },
];

test("decodeDownlink decodes command frames", () => {
  for (const c of COMMANDS) {
    const got = codec.decodeDownlink({ bytes: hex(c.hex), fPort: 85 });
    assert.deepEqual(got.data, c.data, c.name);
  }
});

test("encode/decode are symmetric (byte-exact round-trip)", () => {
  for (const c of COMMANDS) {
    const decoded = codec.decodeDownlink({ bytes: hex(c.hex), fPort: 85 }).data;
    const reencoded = codec.encodeDownlink({ data: decoded });
    assert.equal(reencoded.errors.length, 0, c.name + " encode errors");
    assert.equal(reencoded.fPort, 85, c.name + " fPort");
    assert.equal(toHex(reencoded.bytes), c.hex, c.name + " round-trip bytes");
  }
});

// #92: cap_w1_sensors (sensors tag 8) reachable via the formatter both ways
// (was missing pre-regroup; now in the sensors submessage).
test("set_param cap_w1_sensors (tag 8) is reachable both ways (#92)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 1, command: "set_param", set_param: { sensors: { cap_w1_sensors: true } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors");
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.sensors.cap_w1_sensors, 1);
});

// #498: the GP pin owner and the per-pin input modes (sensors tags 27..29)
// replace the bool caps cap_input_a/_b, cap_pir_detector, cap_buzzer and
// cap_analog_a/_b (tags 3/4/7/19/20/21, now reserved).
test("set_param cap_gpio_* (tags 27..29) are reachable both ways (#498)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 1, command: "set_param",
      set_param: { sensors: { cap_gpio_mode: "inputs", cap_gpio_input_a: "pulse",
        cap_gpio_input_b: "analog" } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors");
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.sensors.cap_gpio_mode, "inputs");
  assert.equal(back.set_param.sensors.cap_gpio_input_a, "pulse");
  assert.equal(back.set_param.sensors.cap_gpio_input_b, "analog");
});

test("set_param rejects the removed bool GP caps (#498)", () => {
  for (const name of ["cap_input_a", "cap_input_b", "cap_pir_detector", "cap_buzzer",
    "cap_analog_a", "cap_analog_b"]) {
    const enc = codec.encodeDownlink({
      data: { seq: 1, command: "set_param", set_param: { sensors: { [name]: true } } },
    });
    assert.ok(enc.errors.length > 0, name);
  }
});

// #465: cap_sht (sensors tag 22) — onboard SHT4x capability.
test("set_param cap_sht (tag 22) is reachable both ways (#465)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 1, command: "set_param", set_param: { sensors: { cap_sht: false } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors");
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.sensors.cap_sht, 0);
});

test("config_dump renders cap_gpio_* + cap_sht (sensors tags 27..29, 22) (#498)", () => {
  // Response{ seq:1, config_dump: ConfigDump{ page_count:1, sensors: Sensors{
  //   cap_gpio_mode:INPUTS, cap_gpio_input_a:PULSE, cap_gpio_input_b:ANALOG,
  //   cap_sht:false } } }, version prefix 01. Tags >= 16 take 2 bytes:
  //   27 -> d8 01, 28 -> e0 01, 29 -> e8 01, 22 -> b0 01.
  const dump = hex("010801221010012a0cd80101e00103e80102b00100");
  const u = codec.decodeUplink({ bytes: dump, fPort: 85 }).data;
  assert.equal(u.config_dump.sensors.cap_gpio_mode, "inputs");
  assert.equal(u.config_dump.sensors.cap_gpio_input_a, "pulse");
  assert.equal(u.config_dump.sensors.cap_gpio_input_b, "analog");
  assert.equal(u.config_dump.sensors.cap_sht, 0);
});

// #412: the boot settings-info uplink carries the detected 1-Wire slot type per
// slot in ConfigDump.w1_slot_type (field 7, packed repeated uint32). Values are
// the sensor type ids (#430): 0=empty, 2=dallas, 3=machine-probe (same
// _W1_SLOT_TYPES map as the fPort-2 telemetry per-slot type).
test("config_dump decodes w1_slot_type (packed, #412)", () => {
  // Response{ config_dump: ConfigDump{ page_count:1, w1_slot_type:[3,2,0,0] } },
  // 1-byte version prefix: 01 | 22 08 (config_dump, len 8) | 10 01 (page_count=1)
  //                              | 3a 04 03 02 00 00 (field7 packed: 3,2,0,0)
  const dump = hex("01220810013a0403020000");
  const u = codec.decodeUplink({ bytes: dump, fPort: 85 }).data;
  assert.equal(u.config_dump.page_count, 1);
  assert.deepEqual(u.config_dump.w1_slot_type, ["machine-probe", "dallas", "empty", "empty"]);
});

// #425 universal paging: Response.page_index (12) / page_count (13) in the
// envelope, the same for every response type. Each page decodes on its own —
// the decoder keeps no state between uplinks.
test("envelope paging: ConfigDump page 2/3 decodes alone (#425)", () => {
  // seq 9, page_index 1, page_count 3, config_dump.application.interval_report 900
  const d = codec.decodeUplink({ bytes: hex("0108092205220318840760016803"), fPort: 85 }).data;
  assert.equal(d.seq, 9);
  assert.equal(d.page_index, 1);
  assert.equal(d.page_count, 3);
  assert.equal(d.pages, undefined); // #595: page_index/page_count only
  assert.equal(d.config_dump.application.interval_report, 900);
});

// Response.partial (15): an item fit no page at this DR (page 0 only).
test("envelope paging: partial flag on page 0", () => {
  // seq 25, config_dump.application.interval_sample 60, page_count 2, partial
  const d = codec.decodeUplink({ bytes: hex("01081922042202103c68027801"), fPort: 85 }).data;
  assert.equal(d.seq, 25);
  assert.equal(d.pages, undefined); // #595: page_index/page_count only
  assert.equal(d.partial, true);
  assert.equal(d.config_dump.application.interval_sample, 60);
});

test("envelope paging: HistoryFrame page 1/2 (page_index 0 omitted) (#425)", () => {
  const d = codec.decodeUplink({
    bytes: hex("01080a2a161880cae2d006220366085a28033084073801520200016802"), fPort: 85,
  }).data;
  assert.equal(d.pages, undefined); // #595: page_index/page_count only
  assert.equal(d.history_frame.records.length, 1);
  assert.equal(d.history_frame.records[0].temperature, 21.5);
  assert.equal(d.history_frame.records[0].time, 1780000000);
  // Legacy in-body numbering is absent on the wire -> not emitted (HIL P8).
  assert.equal(d.history_frame.frame_index, undefined);
  assert.equal(d.history_frame.frame_count, undefined);
});

test("envelope paging: an unpaged answer has no pages field (#425)", () => {
  const d = codec.decodeUplink({ bytes: hex("01220810013a0402010000"), fPort: 85 }).data;
  assert.equal(d.pages, undefined); // legacy page_count 1 = single frame
});

// #425: an AlarmReport batch split over frames is numbered like Response pages.
// Page 2/2 decodes alone (stateless decoder): its own base_time on the wire.
test("fPort 3 AlarmReport page 2/2 decodes alone (#425)", () => {
  const d = codec.decodeUplink({
    bytes: hex("0108a487ccd50610041a0b200928ca59500138034802200128013002"), fPort: 3,
  }).data;
  assert.equal(d.page_index, 1);
  assert.equal(d.page_count, 2);
  assert.equal(d.pages, undefined); // #595
  assert.equal(d.total, undefined); // #595
  assert.equal(d.truncated, undefined); // paged: "fewer than total" is expected
  assert.equal(d.alarms.length, 1);
  assert.equal(d.alarms[0].rule, "alarm_3");
  assert.equal(d.alarms[0].slot, "mb");
  assert.equal(d.alarms[0].channel, "humidity");
  assert.equal(d.alarms[0].time, 1790116772 + 9);
});

// An unknown/newer slot type from a future firmware must not break an older
// decoder — it falls back to "type<N>" instead of undefined.
test("config_dump w1_slot_type unknown value falls back to type<N> (#412)", () => {
  // ConfigDump{ w1_slot_type:[7] }: 01 | 22 03 | 3a 01 07
  const dump = hex("0122033a0107");
  const u = codec.decodeUplink({ bytes: dump, fPort: 85 }).data;
  assert.deepEqual(u.config_dump.w1_slot_type, ["type7"]);
});

// --- Uplink: fPort 1 (v1.3 bitmap) is decoder-v1.js (#595) ---------------
test("decodeUplink: fPort 1 (v1.3 bitmap) is not decoded by the v2 decoder (#595)", () => {
  const r = codec.decodeUplink({ bytes: [...hex("f000960bb80091")], fPort: 1 });
  assert.deepEqual(r.data, {});
  assert.deepEqual(r.errors, ["unsupported fPort 1"]);
});

// --- Uplink: command response (fPort 85) ----------------------------------
test("decodeUplink decodes an Ack response (fPort 85)", () => {
  // 01 = APP_PROTO_VERSION prefix, then Response{ seq=1, ack={} }.
  const got = codec.decodeUplink({ bytes: hex("0108011200"), fPort: 85 });
  assert.equal(got.data.seq, 1);
  assert.deepEqual(got.data.ack, {});
});

test("decodeUplink splits Error.fault_field group*100 + tag (#196, fPort 85)", () => {
  // 01 prefix, Response{ seq=1, error=Error{ code=2 (OUT_OF_RANGE),
  // fault_field=205 } }. 205 = group 2 (application) * 100 + tag 5; the decoder
  // splits it into a readable fault_group + fault_field.
  //   01           APP_PROTO_VERSION prefix
  //   08 01        seq=1
  //   32 05        error (field 6), len=5
  //     08 02        code=2
  //     10 cd 01     fault_field=205 (varint)
  const got = codec.decodeUplink({ bytes: hex("0108013205080210cd01"), fPort: 85 }).data;
  assert.equal(got.seq, 1);
  assert.equal(got.error.code, 2);
  assert.equal(got.error.fault_group, 2);
  assert.equal(got.error.fault_field, 5);
});

// Compact LoRaWAN Errors (#409 3a): no detail string. An empty Error body
// decodes as code 0 (UNKNOWN, omitted by proto3). The LoRaWAN "response too
// large" fallback is Error{ code=9 BUDGET_TOO_SMALL } (#409 3c) -> 7 B.
test("decodeUplink decodes compact LoRaWAN Errors without detail (#409, fPort 85)", () => {
  const oor = codec.decodeUplink({ bytes: hex("0108033205080210cb01"), fPort: 85 }).data;
  assert.equal(oor.error.code, 2);
  assert.equal(oor.error.fault_group, 2);
  assert.equal(oor.error.fault_field, 3);
  assert.equal(oor.error.detail, undefined);

  const empty = codec.decodeUplink({ bytes: hex("0108023200"), fPort: 85 }).data;
  assert.equal(empty.seq, 2);
  assert.equal(empty.error.code, 0);

  const big = codec.decodeUplink({ bytes: hex("01080232020809"), fPort: 85 }).data;
  assert.equal(big.error.code, 9); // BUDGET_TOO_SMALL: retry once the DR rises
});

// W1Scan response (field 7): the discovered 1-Wire ROMs come back as hex
// strings so the host can teach a slot via SetParam sensorN_rom.
//   01           APP_PROTO_VERSION prefix
//   08 02        seq=2
//   3a 14        w1_scan, len=20
//     0a 08 28000011223344a5   rom[0] (8 B: family 0x28 + serial + crc)
//     0a 08 28abcdef010203b7   rom[1]
test("decodeUplink decodes a W1Scan response (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108023a140a0828000011223344a50a0828abcdef010203b7"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 2);
  assert.deepEqual(got.w1_scan.rom, ["28000011223344a5", "28abcdef010203b7"]);
});

// Info response carrying the claim_token (#170): Info.claim_token = field 9
// (bytes), presented as hex. Readable over both NFC and LoRaWAN.
test("decodeUplink decodes get_info with claim_token (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a24080110041802200228d285d8cc04302a40014a10158a6a5d5b54c5118e62a8f4af0de8d2"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 3);
  assert.equal(got.info.fw_version, "1.4.2");
  assert.equal(got.info.serial_number, 1234567890);
  assert.equal(got.info.claim_token, "158a6a5d5b54c5118e62a8f4af0de8d2");
});

// #425: the decoder's internal field-presence map never reaches the consumer,
// not even as a hidden property (spread / Object.assign / structuredClone drop it).
test("decodeUplink get_info carries no internal _seen property (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a24080110041802200228d285d8cc04302a40014a10158a6a5d5b54c5118e62a8f4af0de8d2"),
    fPort: 85,
  }).data;
  assert.equal(Object.getOwnPropertyNames(got.info).includes("_seen"), false);
});

// An uncommissioned device omits claim_token (the all-zero sentinel) → absent.
test("decodeUplink get_info omits claim_token when uncommissioned (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a0c08011004180228d285d8cc04"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 3);
  assert.equal(got.info.claim_token, undefined);
});

// Info carries battery (field 10, mV) and reset_cause (field 11, hwinfo bitmask
// of the last boot, #88). Inner Info: fw 1.4.2, battery=3062 mV, reset_cause=0x20
// (RESET_WATCHDOG).
test("decodeUplink decodes get_info battery + reset_cause (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a0b08011004180250f6175820"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 3);
  assert.equal(got.info.battery, 3062);
  assert.deepEqual(got.info.reset_cause, []); // 0x20: no named bit
});

// reset_cause is decoded into named flags so the backend sees WHY the device
// rebooted, straight off the on-join GetInfo (fPort 85 over LoRaWAN). Inner Info:
// fw 1.4.2, battery=3062 mV, reset_cause=0x09 (RESET_PIN | RESET_POR).
test("decodeUplink decodes get_info reset_cause_flags (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a0b08011004180250f6175809"),
    fPort: 85,
  }).data;
  assert.deepEqual(got.info.reset_cause, ["pin", "power_on"]); // 0x09
});

// The last fatal error (fields 20-22, #485 B2) tells the backend a reboot came
// from a CPU fault, not a plain watchdog. Inner Info: fw 1.5.0, reset_cause=0x02,
// fault_reason=0 (CPU exception), pc=0x0800abcd, lr=0x08001235.
test("decodeUplink decodes get_info last fault (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a15080110055802a00100a801cdd78240b001b5a48040"),
    fPort: 85,
  }).data;
  assert.equal(got.info.fault_reason, 0);
  assert.equal(got.info.fault_reason_name, undefined); // #595: number only
  assert.equal(got.info.fault_pc, "0x0800abcd");
  assert.equal(got.info.fault_lr, "0x08001235");
});

// A Cortex-M fault reports the finer K_ERR_ARM_* code: 27 = instruction bus
// fault, as seen on HW after a jump to an unmapped address (fw 1.5.0).
test("decodeUplink names a Cortex-M fault reason (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a16080110055802a0011ba8018080848002b001d3bc8a40"),
    fPort: 85,
  }).data;
  assert.equal(got.info.fault_reason, 27);
  assert.equal(got.info.fault_reason_name, undefined); // #595: number only
  assert.equal(got.info.fault_pc, "0x20010000");
  assert.equal(got.info.fault_lr, "0x08029e53");
});

// Info carries dev_eui (field 13, 8 bytes), emitted over NFC only. The radio
// link state is not part of Info (#446: get_radio_state). Inner Info: fw 1.4.2,
// dev_eui=0102030405060708.
test("decodeUplink decodes get_info dev_eui (NFC)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a100801100418026a080102030405060708"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 3);
  assert.equal(got.info.dev_eui, "0102030405060708");
  assert.equal(got.info.radio_state, undefined);
});

// Over LoRaWAN the device omits dev_eui (NFC-only): the LNS already knows the
// DevEUI. Inner Info: fw 1.4.2 only.
test("decodeUplink get_info omits dev_eui over LoRaWAN (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a06080110041802"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 3);
  assert.equal(got.info.radio_state, undefined);
  assert.equal(got.info.dev_eui, undefined);
});

// Info carries device_status (field 14, bitmask). Inner Info: fw 1.4.2,
// device_status=0x03 (alarm_any | alarm_threshold).
test("decodeUplink decodes get_info device_status (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a080801100418027003"),
    fPort: 85,
  }).data;
  assert.equal(got.seq, 3);
  assert.deepEqual(got.info.device_status, ["alarm_any", "alarm_threshold"]); // 0x03
});

// Info carries active_alarms (field 15, repeated AlarmStatus, #288). Inner Info:
// fw 1.4.2, device_status=0x11 (alarm_any | alarm_no_data), one active alarm
// AlarmStatus{ slot=1 (s1), type=4 (no_data), channel=0 (temperature,
// proto3-omitted), sensor_type=2 (dallas) } = 7a06 080118042802. Mirrors an
// absent DS18B20 in slot 1.
test("decodeUplink decodes get_info active_alarms (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a1008011004180270117a06080118042802"),
    fPort: 85,
  }).data;
  assert.deepEqual(got.info.device_status, ["alarm_any", "alarm_no_data"]); // 0x11
  assert.deepEqual(got.info.active_alarms, [
    { slot: "s1", part: "ds18b20", sensor_type: "dallas", rule: "sensor", type: "no_data" },
  ]);
});

// The same with channel 255 (20 ff 01): the whole 1-Wire device stopped
// answering, one alarm instead of one per part.
test("decodeUplink decodes get_info active_alarms device no_data (channel 255)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a1308011004180270117a090801180420ff012803"),
    fPort: 85,
  }).data;
  assert.deepEqual(got.info.active_alarms, [
    { slot: "s1", channel: "device", sensor_type: "machine-probe", rule: "sensor", type: "no_data" },
  ]);
});

// #430 step 3: Info.w1_slot_state (field 19, packed) + a sensor-mismatch entry
// in active_alarms. Inner Info: fw 1.4.2 | 70 41 (device_status = alarm_any |
// alarm_sensor_mismatch) | 7a 06 08 02 18 05 28 03 (AlarmStatus s2, type 5,
// expected machine-probe) |
// 9a 01 04 01 04 00 00 (w1_slot_state ok, mismatch, none, none).
test("decodeUplink decodes get_info w1_slot_state + sensor_mismatch (#430)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a170801100418027041" + "7a0608021805" + "2803" + "9a010401040000"),
    fPort: 85,
  }).data;
  assert.deepEqual(got.info.device_status, ["alarm_any", "alarm_sensor_mismatch"]);
  assert.deepEqual(got.info.active_alarms, [
    { slot: "s2", sensor_type: "machine-probe", rule: "sensor", type: "sensor_mismatch" },
  ]);
  assert.deepEqual(got.info.w1_slot_state, ["ok", "mismatch", "none", "none"]);
});

// A healthy device sends no active_alarms (empty repeated field) -> [].
test("decodeUplink get_info active_alarms defaults to [] when absent (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a080801100418027000"),
    fPort: 85,
  }).data;
  assert.deepEqual(got.info.active_alarms, []);
});

// get_radio_state answer: radio_state.state = 5 decodes to "disabled" (DevEUI
// all-zero radio-silent, #98). version 01, seq 3, radio_state (14) { state 5 }.
test("get_radio_state answer state=5 decodes as disabled", () => {
  const got = codec.decodeUplink({ bytes: hex("01080372020805"), fPort: 85 }).data;
  assert.equal(got.radio_state.state, "disabled"); // 5
});

// A healthy device omits device_status (0 -> proto3 drops it); decoder defaults to 0/[].
test("decodeUplink get_info device_status defaults to [] when absent (fPort 85)", () => {
  const got = codec.decodeUplink({
    bytes: hex("0108031a080801100418026002"),
    fPort: 85,
  }).data;
  assert.deepEqual(got.info.device_status, []);
});

// --- Uplink: protobuf telemetry (fPort 2) ---------------------------------
// Real HW capture (#78/#80 verification, device sticker-2162165131, 2026-06-09):
// a non-boot report with hall-left + hall-right capabilities enabled but no
// counts. Proves the #80 fix on the wire: the system group is always present
// (boot=false encoded explicitly, not omitted) and an enabled sensor group is
// sent whole even at count=0. Frame bytes:
//   08 a8 01  voltage=168 -> 3.36 V
//   10 00     system_flags=0 -> boot=false (present, not dropped)
//   18 fa 24  temperature (sint zigzag) -> 23.65 degC
//   20 6c     humidity=108 -> 54 %RH
//   40 02     orientation=2
//   90 01 00  hall_left_count=0          98 01 04  hall_left_flags=ACTIVE
//   a0 01 00  hall_right_count=0         a8 01 04  hall_right_flags=ACTIVE
test("decodeUplink fPort 2: real HW frame, system + enabled groups always present", () => {
  // 01 = APP_PROTO_VERSION prefix (#55), then the captured Telemetry protobuf.
  const got = codec.decodeUplink({
    bytes: hex("0108a801100018fa24206c4002900100980104a00100a80104"),
    fPort: 2,
  }).data;
  assert.equal(got.voltage, 3.36);
  assert.equal(got.boot, false); // system group sent even when boot=false
  assert.equal(got.temperature, 23.65);
  assert.equal(got.humidity, 54);
  assert.equal(got.orientation, 2);
  // hall groups present in full although counts are 0 (capabilities enabled)
  assert.equal(got.hall_left_count, 0);
  assert.equal(got.hall_left_is_active, true);
  assert.equal(got.hall_right_count, 0);
  assert.equal(got.hall_right_is_active, true);
});

// #409 A5a: system_flags bits 1..8 carry the device_status alarm byte, so the
// alarm state reaches the LNS even at the 11 B budget tier (no fPort 3 fits).
// voltage=100, system_flags=0x07 = boot | alarm_any<<1 | alarm_threshold<<1.
test("decodeUplink fPort 2: system_flags alarm bits (#409)", () => {
  const got = codec.decodeUplink({ bytes: hex("0108641007"), fPort: 2 }).data;
  assert.equal(got.boot, true);
  assert.deepEqual(got.alarm_status, ["alarm_any", "alarm_threshold"]); // 0x03

  const idle = codec.decodeUplink({ bytes: hex("0108641000"), fPort: 2 }).data;
  assert.deepEqual(idle.alarm_status, []);
});

// #78: an enabled-sensor group is sent whole even when ALL its values are 0 —
// the decoder must surface those as explicit false/0, not omit them. Synthetic
// frame: voltage=100 (field 1), system_flags=0 (field 2 -> boot=false),
// hall_left_count=0 (field 18), hall_left_flags=0 (field 19 -> all false).
test("decodeUplink fPort 2: zero-valued groups decode to explicit false/0", () => {
  const got = codec.decodeUplink({ bytes: hex("0108641000900100980100"), fPort: 2 }).data;
  assert.equal(got.voltage, 2);
  assert.equal(got.boot, false);
  assert.equal(got.hall_left_count, 0);
  assert.equal(got.hall_left_is_active, false);
});

test("fPort-2 telemetry decodes accel_motion_count (field 26)", () => {
  // 01 = version prefix, then tag (26 << 3 | varint) = 0xd0 0x01, value 3
  const got = codec.decodeUplink({ bytes: hex("01d00103"), fPort: 2 });
  assert.equal(got.data.accel_motion_count, 3);
});

// #396: input A/B analog voltage, fields 30/31 in mV (motherboard ch 11/14).
test("fPort-2 telemetry decodes input_a_voltage/input_b_voltage (fields 30/31, #396)", () => {
  // tag (30<<3)=0xf0 0x01, 1650 = f2 0c; tag (31<<3)=0xf8 0x01, 3300 = e4 19
  const got = codec.decodeUplink({ bytes: hex("01f001f20cf801e419"), fPort: 2 }).data;
  assert.equal(got.input_a_voltage, 1.65);
  assert.equal(got.input_b_voltage, 3.3);
});

// #553: 30 000 mV is the saturated (over-range) reading.
test("fPort-2 telemetry flags input_a over range at 30 V (#553)", () => {
  const got = codec.decodeUplink({ bytes: hex("01f001b0ea01f801e419"), fPort: 2 }).data;
  assert.equal(got.input_a_voltage, 30);
  assert.equal(got.input_a_over_range, true);
  assert.equal(got.input_b_over_range, undefined);
});

// #551 EL-9: event log tail, fields 33/34.
test("fPort-2 telemetry decodes event_seq/event_lost (fields 33/34, #551)", () => {
  // tag (33<<3)=0x88 0x02, 1234 = d2 09; tag (34<<3)=0x90 0x02, 7
  const got = codec.decodeUplink({ bytes: hex("018802d209900207"), fPort: 2 }).data;
  assert.equal(got.event_seq, 1234);
  assert.equal(got.event_lost, 7);
});

// An enabled sensor without a valid sample arrives as the NA sentinel (INT32_MIN
// for sint32, UINT32_MAX for uint32) and decodes to null; an absent key means the
// capability is off.
test("fPort-2 telemetry: NA sentinels decode to null", () => {
  const got = codec.decodeUplink({ bytes: hex("0118ffffffff0f20ffffffff0f28ffffffff0f30ffffffff0f38ffffffff0f40ffffffff0ff001ffffffff0ff801ffffffff0f"), fPort: 2 }).data;
  for (const k of ["temperature", "humidity", "pressure", "altitude", "illuminance",
                   "orientation", "input_a_voltage", "input_b_voltage"]) {
    assert.ok(k in got, k + " missing");
    assert.equal(got[k], null, k);
  }
});

// #92: pin the numeric scaling of barometer/light fields — these were never
// asserted, which is why the pressure unit could drift 10x. Frame: version 01,
// pressure (field 5, tag 0x28) raw 10135 -> 1013.5 hPa (hPa x10),
// altitude (field 6, tag 0x30, sint zigzag) raw 3210 -> 321.0 m (m x10),
// illuminance (field 7, tag 0x38) raw 250 -> 500 lux (lux /2... wire is lux/2).
test("fPort-2 telemetry: pressure/altitude/illuminance numeric scaling", () => {
  const got = codec.decodeUplink({ bytes: hex("0128974f30943238fa01"), fPort: 2 }).data;
  assert.equal(got.pressure, 1013.5); // hPa x10 on the wire -> hPa
  assert.equal(got.altitude, 321); // m x10
  assert.equal(got.illuminance, 500); // lux /2 on the wire -> lux
});

// 1-Wire slots are a repeated SensorReading on field 27 (tag 0xda 0x01,
// length-delimited), #430 channel model: slot=1 (1-based), type=2, valid=11
// (bit ch = channel present), value=12 (packed sint32 of the set bits,
// ascending ch, phys x wire scale). Every channel of the type is listed in
// `values` (null when absent) with its unit in `units`. Two readings here:
//   A: slot=3 machine-probe, valid 0x23 (temperature, humidity, tilt)
//      08 03 | 10 03 | 58 23 | 62 05 fa24 d801 02          (13 B body)
//   B: slot=1 dallas, valid 0x01, temperature 21.5
//      08 01 | 10 02 | 58 01 | 62 02 cc21                  (10 B body)
test("fPort-2 telemetry decodes SensorReading valid mask + packed values (#430)", () => {
  const got = codec.decodeUplink({
    bytes: hex("01da010d0803100358236205fa24d80102da010a0801100258016202cc21"),
    fPort: 2,
  }).data;
  assert.equal(got.w1_sensors.length, 2);
  assert.deepEqual(got.w1_sensors[0], {
    slot: 3, type: "machine-probe",
    values: {
      temperature: 23.65, humidity: 54, "temperature-aux": null, illuminance: null,
      "magnetic-field": null, tilt: 1, "accel-x": null, "accel-y": null, "accel-z": null,
    },
  });
  assert.deepEqual(got.w1_sensors[1], {
    slot: 1, type: "dallas", values: { temperature: 21.5 },
  });
});

// Machine-probe, all nine channels (incl. TMP112 temperature-aux, ch 2):
// 21.5 degC, 45 %RH, 21.25 degC, 27 lx, 0.062 mT, tilt 0, 0.38/-9.35/-0.54 m/s2.
test("fPort-2 telemetry decodes every machine-probe channel with its scale (#430)", () => {
  const got = codec.decodeUplink({
    bytes: hex("01da01160801100358ff03620dcc21b4019a21367c004ccd0e6b"),
    fPort: 2,
  }).data;
  assert.deepEqual(got.w1_sensors[0].values, {
    temperature: 21.5, humidity: 45, "temperature-aux": 21.25, illuminance: 27,
    "magnetic-field": 0.062, tilt: 0, "accel-x": 0.38, "accel-y": -9.35, "accel-z": -0.54,
  });
  assert.equal(got.w1_sensors[0].units, undefined); // #595: units are documentation
});

// A slot whose probe is absent or mismatched is sent with valid = 0 (slot +
// type only); every channel of that type decodes to null.
//   da 01 04 | 08 01 10 03          (slot 1, machine-probe, no values)
//   da 01 04 | 08 02 10 02          (slot 2, dallas, no values)
test("fPort-2 telemetry: valid = 0 SensorReading decodes to nulls (#430)", () => {
  const got = codec.decodeUplink({ bytes: hex("01da010408011003da010408021002"), fPort: 2 }).data;
  assert.equal(got.w1_sensors.length, 2);
  assert.deepEqual(got.w1_sensors[0].values, {
    temperature: null, humidity: null, "temperature-aux": null, illuminance: null,
    "magnetic-field": null, tilt: null, "accel-x": null, "accel-y": null, "accel-z": null,
  });
  assert.deepEqual(got.w1_sensors[1], {
    slot: 2, type: "dallas", values: { temperature: null },
  });
});

// A channel newer than this decoder (dallas ch 9) still keeps the following
// values aligned and surfaces raw as "ch9"; negative values round-trip.
test("fPort-2 telemetry: unknown channel decodes raw as chN (#430)", () => {
  const got = codec.decodeUplink({ bytes: hex("01da010c080410025881046203b3100e"), fPort: 2 }).data;
  assert.deepEqual(got.w1_sensors[0].values, { temperature: -10.5, ch9: 7 });
});

// #425 paged telemetry (page_index 28, page_count 29): page 2/3 carries
// slot 3 sent with no values (mismatch), which stays all null.
test("fPort-2 telemetry page fields (#425)", () => {
  const got = codec.decodeUplink({
    bytes: hex("01da010408031003e00101e80103"),
    fPort: 2,
  }).data;
  assert.equal(got.page_index, 1);
  assert.equal(got.page_count, 3);
  assert.equal(got.pages, undefined); // #595
  assert.equal(got.w1_sensors[0].values.temperature, null);
  assert.equal(Object.keys(got.w1_sensors[0].values).length, 9);
});

// Every generated (type, channel) of a 1-Wire type survives an encode/decode
// round trip at its wire scale.
test("fPort-2 telemetry: every 1-Wire (type, channel) round-trips (#430)", () => {
  const zz = (n) => (n < 0 ? (-n * 2 - 1) : n * 2);
  const varint = (n) => { const o = []; do { let b = n % 128; n = Math.floor(n / 128); o.push(n ? b | 128 : b); } while (n); return o; };
  for (const id of [2, 3]) {
    const t = codec.sensorTypes[id];
    t.ch.forEach((c, ch) => {
      if (c.r) return;
      const phys = c.u === "bool" ? 1 : 12.5;
      const raw = Math.round(phys * c.s);
      const packed = varint(zz(raw));
      const body = [0x08, 1, 0x10, id, 0x58, ...varint(2 ** ch), 0x62, packed.length, ...packed];
      const bytes = [0x01, 0xda, 0x01, body.length, ...body];
      const got = codec.decodeUplink({ bytes, fPort: 2 }).data.w1_sensors[0];
      assert.equal(got.values[c.n], raw / c.s, `${t.name}/${c.n}`);
      assert.equal(got.type, t.name);
    });
  }
});

// Legacy flat 1-Wire fields (10-17, pre-SensorReading firmware) stay decodable
// so one formatter serves a mixed fleet: ext1 temp (field 10, sint 21.5 °C) +
// mp1 humidity (field 13, 54 %).
test("fPort-2 telemetry still decodes legacy flat 1-Wire fields (10-17)", () => {
  const got = codec.decodeUplink({ bytes: hex("0150cc21686c"), fPort: 2 }).data;
  assert.equal(got.ext_temperature_1, 21.5);
  assert.equal(got.machine_probe_humidity_1, 54);
  assert.equal(got.w1_sensors, undefined);
});

test("fPort 2: unknown payload version is an error, not decoded", () => {
  // version 0x02 (unknown) followed by voltage=100 (field 1)
  const r = codec.decodeUplink({ bytes: hex("020864"), fPort: 2 });
  assert.deepEqual(r.data, {});
  assert.equal(r.errors.length, 1);
  assert.match(r.errors[0], /unknown payload version 0x2/);
});

test("fPort 3 / 85: unknown payload version is an error", () => {
  for (const fPort of [3, 85]) {
    const r = codec.decodeUplink({ bytes: [0xff], fPort });
    assert.deepEqual(r.data, {});
    assert.match(r.errors[0], /unknown payload version 0xff/);
  }
});

// --- Uplink: history replay frames (fPort 85, device-driven multi-frame) ---
// HistoryFrame carries a shared present mask + interval_s; samples are fixed-size
// values-only records, time(j) = t0 + j*interval. Build frames with a tiny pb
// encoder so the vectors are self-describing.
function pbVarint(v) {
  const o = [];
  while (v > 127) { o.push((v & 0x7f) | 0x80); v = Math.floor(v / 128); }
  o.push(v);
  return o;
}
function pbTV(tag, varint) { return [(tag << 3) | 0].concat(pbVarint(varint)); }
function pbLD(tag, payload) { return [(tag << 3) | 2, payload.length].concat(payload); }
function histRec(tempC, humPct) {
  const t = Math.round(tempC * 100);
  return [t & 0xff, (t >> 8) & 0xff, Math.round(humPct * 2)]; // int16 LE temp, u8 hum
}
function buildHistoryFrame(seq, idx, count, t0, present, interval, samples, synced, nextOrd,
                           hasMore) {
  // proto3 omits a zero field — mirror that for frame_index so the decoder's
  // default-to-0 is exercised (the firmware sends frame 0 with no field 1).
  let hf = idx ? pbTV(1, idx) : [];
  hf = hf.concat(pbTV(2, count)).concat(pbTV(3, t0))
    .concat(pbLD(4, samples)).concat(pbTV(5, present)).concat(pbTV(6, interval));
  // time_synced (field 7). Omitted when `synced` is undefined so the old-FW
  // "absent = treat as synced" default is exercised by the other vectors.
  if (synced !== undefined) hf = hf.concat(pbTV(7, synced ? 1 : 0));
  // FW >= 2.0 always describes the columns (field 10, slot << 5 | channel); the
  // fixed-mask layout of v1.4 is decoder-v1.js (#595). Map the mask bits used
  // here to the same motherboard channels, in bit order.
  const CH = { 0: 0x00, 1: 0x01, 15: 0x02, 16: 0x03, 17: 0x13, 18: 0x12 };
  const ch = [];
  for (let b = 0; b < 19; b++) if (present & (1 << b)) ch.push(CH[b]);
  hf = hf.concat(pbLD(10, ch));
  // next_ord (field 8) / has_more (field 9): NFC paged read (#260) only; omitted
  // over the device-driven LoRaWAN replay.
  if (nextOrd !== undefined) hf = hf.concat(pbTV(8, nextOrd));
  if (hasMore !== undefined) hf = hf.concat(pbTV(9, hasMore ? 1 : 0));
  // 0x01 = APP_PROTO_VERSION prefix (#55); Response.history_frame = field 5.
  return [0x01].concat(pbTV(1, seq)).concat(pbLD(5, hf));
}

test("decodeUplink decodes + reassembles multi-frame history (fPort 85)", () => {
  const present = 0x03; // temperature (bit0) + humidity (bit1)
  const interval = 900;
  const t0a = 1780000000;
  const f0 = buildHistoryFrame(10, 0, 2, t0a, present, interval,
    [].concat(histRec(21.5, 45)).concat(histRec(21.6, 46)));
  const t0b = t0a + 2 * interval;
  const f1 = buildHistoryFrame(10, 1, 2, t0b, present, interval, histRec(21.7, 47));

  const d0 = codec.decodeUplink({ bytes: f0, fPort: 85 }).data;
  const d1 = codec.decodeUplink({ bytes: f1, fPort: 85 }).data;

  assert.equal(d0.seq, 10);
  assert.equal(d0.history_frame.frame_index, 0);
  assert.equal(d0.history_frame.frame_count, 2);
  assert.equal(d0.history_frame.present, undefined); // #595: internal mask
  assert.equal(d0.history_frame.t0_unix, undefined); // #595: = records[0].time
  assert.equal(d0.history_frame.interval_s, interval);
  assert.equal(d0.history_frame.records.length, 2);
  assert.equal(d0.history_frame.records[0].temperature, 21.5);
  assert.equal(d0.history_frame.records[0].humidity, 45);
  assert.equal(d0.history_frame.records[0].time, t0a);
  assert.equal(d0.history_frame.records[1].time, t0a + interval); // implicit delta
  assert.equal(d1.history_frame.frame_index, 1);
  assert.equal(d1.history_frame.records[0].time, t0b);
  assert.equal(d1.history_frame.records[0].temperature, 21.7);

  // Consumer concatenates frames 0..count-1 into one window.
  const all = d0.history_frame.records.concat(d1.history_frame.records);
  assert.equal(all.length, 3);
  assert.deepEqual(all.map((r) => r.time), [t0a, t0a + interval, t0b]);
});

// #430: a layout-described frame — `channels` (field 10) lists the columns as
// slot << 5 | channel, `w1_types` (field 11) the 1-Wire slot types.
function buildLayoutFrame(t0, interval, channels, w1Types, samples, firstOrd) {
  let hf = pbTV(2, 1).concat(pbTV(3, t0)).concat(pbLD(4, samples))
    .concat(pbTV(5, (1 << channels.length) - 1)).concat(pbTV(6, interval))
    .concat(pbTV(7, 1)).concat(pbLD(10, channels));
  if (w1Types) hf = hf.concat(pbLD(11, w1Types));
  if (firstOrd !== undefined) hf = hf.concat(pbTV(12, firstOrd));
  return [0x01].concat(pbTV(1, 7)).concat(pbLD(5, hf));
}
const le32 = (v) => [v & 0xff, (v >>> 8) & 0xff, (v >>> 16) & 0xff, (v >>> 24) & 0xff];
const le16 = (v) => [v & 0xff, (v >> 8) & 0xff];

test("history frame with channels/w1_types decodes any registry channel (#430)", () => {
  // temperature, humidity, s1 temperature (dallas), pir-motion, hall-left-count,
  // altitude (motherboard ch 21)
  const channels = [0x00, 0x01, 0x20, 0x0f, 0x06, 0x15];
  const rec0 = [].concat(le16(2150), [90], le16(-525), [1], le32(1234), le16(-123));
  const rec1 = [].concat(le16(0x7fff), [0xff], le16(0x7fff), [0], le32(0xffffffff),
    le16(0x7fff));
  const f = buildLayoutFrame(1780000000, 60, channels, [2, 0, 0, 0], rec0.concat(rec1));
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;

  assert.deepEqual(hf.channels, ["temperature", "humidity", "s1_temperature", "pir_motion",
    "hall_left_count", "altitude"]);
  assert.deepEqual(hf.w1_types, ["dallas", "empty", "empty", "empty"]);
  assert.equal(hf.records.length, 2);
  assert.deepEqual(hf.records[0], { time: 1780000000, temperature: 21.5, humidity: 45,
    s1_temperature: -5.25, pir_motion: 1, hall_left_count: 1234, altitude: -123 });
  assert.deepEqual(hf.records[1], { time: 1780000060, temperature: null, humidity: null,
    s1_temperature: null, pir_motion: 0, hall_left_count: null, altitude: null });
});

test("history frame decodes input A/B voltage channels (#396)", () => {
  // motherboard ch 11 input-a-voltage, ch 14 input-b-voltage: u16 mV, 0xffff absent
  const rec0 = [].concat(le16(1650), le16(24000));
  const rec1 = [].concat(le16(0xffff), le16(0));
  const f = buildLayoutFrame(1780000000, 60, [0x0b, 0x0e], [0, 0, 0, 0], rec0.concat(rec1));
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;

  assert.deepEqual(hf.channels, ["input_a_voltage", "input_b_voltage"]);
  assert.deepEqual(hf.records[0], { time: 1780000000, input_a_voltage: 1.65,
    input_b_voltage: 24 });
  assert.deepEqual(hf.records[1], { time: 1780000060, input_a_voltage: null,
    input_b_voltage: 0 });
});

test("history frame first_ord gives each record its record_seq (#554)", () => {
  // temperature only; first_ord 255 -> record_seq 127, then wraps to 0
  const f = buildLayoutFrame(1780000000, 60, [0x00], [0, 0, 0, 0],
    [].concat(le16(2150), le16(2160)), 255);
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;

  assert.equal(hf.first_ord, 255);
  assert.equal(hf.records[0].record_seq, 127);
  assert.equal(hf.records[1].record_seq, 0);
});

test("history frame with an unknown column leaves records undecoded (#430)", () => {
  // slot 2 has no type (w1_types[1] = 0): the record size is unknown.
  const f = buildLayoutFrame(1780000000, 60, [0x00, 0x40], [2, 0, 0, 0], [1, 2, 3, 4]);
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;

  assert.equal(hf.channels, null);
  assert.deepEqual(hf.records, []);
});


// #260: an NFC paged-read frame carries next_ord + has_more (fields 8/9). The
// shared decoder must surface them for the phone's cursor while still decoding
// records unchanged; a device-driven LoRaWAN frame omits them (has_more absent).
test("NFC paged history frame surfaces next_ord + has_more (#260)", () => {
  const present = 0x03;
  const interval = 900;
  const t0 = 1780000000;
  const mid = buildHistoryFrame(0, 0, 0, t0, present, interval, histRec(21.5, 45), true, 4, true);
  const dmid = codec.decodeUplink({ bytes: mid, fPort: 85 }).data;
  assert.equal(dmid.history_frame.next_ord, 4);
  assert.equal(dmid.history_frame.has_more, true);
  assert.equal(dmid.history_frame.records[0].temperature, 21.5);
  assert.equal(dmid.history_frame.records[0].time, t0);

  // Final page: has_more=false tells the phone to stop tapping.
  const last = buildHistoryFrame(1, 0, 0, t0, present, interval, histRec(21.7, 47), true, 9, false);
  const dlast = codec.decodeUplink({ bytes: last, fPort: 85 }).data;
  assert.equal(dlast.history_frame.next_ord, 9);
  assert.equal(dlast.history_frame.has_more, false);

  // Device-driven LoRaWAN replay omits both fields (undefined, not present).
  const lrw = buildHistoryFrame(2, 0, 1, t0, present, interval, histRec(20.0, 40));
  const dlrw = codec.decodeUplink({ bytes: lrw, fPort: 85 }).data;
  assert.equal(dlrw.history_frame.next_ord, undefined);
  assert.equal(dlrw.history_frame.has_more, undefined);
});

test("history sentinel values decode to null", () => {
  const present = 0x03;
  const f = buildHistoryFrame(1, 0, 1, 1780000000, present, 900, [0xff, 0x7f, 0xff]);
  const rec = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame.records[0];
  assert.equal(rec.temperature, null); // 0x7fff sentinel
  assert.equal(rec.humidity, null);    // 0xff sentinel
});

// #311: pressure (uint16 LE hPa×10), illuminance (uint16 LE lux/2), orientation
// (uint8 raw), accel_motion_count (uint32 LE) — bits 15..18.
function histRecNew(pressureHpa, lux, orient, accelCount) {
  const p = Math.round(pressureHpa * 10);
  const l = Math.round(lux / 2);
  return [
    p & 0xff, (p >> 8) & 0xff,
    l & 0xff, (l >> 8) & 0xff,
    orient & 0xff,
    accelCount & 0xff, (accelCount >> 8) & 0xff, (accelCount >> 16) & 0xff,
    (accelCount >> 24) & 0xff
  ];
}
const _PRESENT_NEW = 0x78000; // bit15 pressure | bit16 illuminance | bit17 orientation | bit18 accel_motion_count

test("history decodes pressure/illuminance/accel_orientation/accel_count (#311)", () => {
  const t0 = 1780000000;
  const f = buildHistoryFrame(1, 0, 1, t0, _PRESENT_NEW, 900,
    histRecNew(1013.2, 450, 3, 7));
  const rec = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame.records[0];
  assert.equal(rec.pressure, 1013.2);
  assert.equal(rec.illuminance, 450);
  assert.equal(rec.accel_orientation, 3);
  assert.equal(rec.accel_count, 7);
});

test("history sentinels for pressure/illuminance/orientation decode to null (#311)", () => {
  const t0 = 1780000000;
  const f = buildHistoryFrame(1, 0, 1, t0, _PRESENT_NEW, 900,
    [0xff, 0xff, 0xff, 0xff, 0xff, 7, 0, 0, 0]);
  const rec = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame.records[0];
  assert.equal(rec.pressure, null);
  assert.equal(rec.illuminance, null);
  assert.equal(rec.accel_orientation, null);
  assert.equal(rec.accel_count, 7); // counters have no sentinel, 0 is valid
});

test("history time_synced=false decodes record times as null (L-1/L-3)", () => {
  const present = 0x03;
  // t0 is uptime-relative here; the frame flags it unsynced, so times must be null
  // rather than a bogus ~1970 date — but the sensor values still decode.
  const f = buildHistoryFrame(7, 0, 1, 1234, present, 900,
    [].concat(histRec(21.5, 45)).concat(histRec(21.6, 46)), false);
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;
  assert.equal(hf.time_synced, false);
  assert.equal(hf.records.length, 2);
  assert.equal(hf.records[0].time, null);
  assert.equal(hf.records[1].time, null);
  assert.equal(hf.records[0].temperature, 21.5);
  assert.equal(hf.records[1].humidity, 46);
});

test("history time_synced=true keeps absolute record times", () => {
  const present = 0x03;
  const t0 = 1780000000;
  const f = buildHistoryFrame(8, 0, 1, t0, present, 900, histRec(21.5, 45), true);
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;
  assert.equal(hf.time_synced, true);
  assert.equal(hf.records[0].time, t0);
});

// --- Uplink: alarm-detail batch (fPort 3, protobuf AlarmReport) -----------
// AlarmReport{ base_time(1), total(2), repeated AlarmEvent events(3) };
// AlarmEvent{ slot(1), edge(2), rel_s(4), optional sint32 value(5), rule(7),
// type(9), channel(10), optional sensor_type(11) } (#430 sensor channel
// model). slot 0 = motherboard, 1..4 = s1..s4; channel = channel of the slot's
// sensor type; rule 0xFF = no-data / mismatch watchdog, 0xFE = low battery.
// type = enum AlarmEvent.Type (0=none, 1=low, 2=high, 3=trigger, 4=no_data,
// 5=sensor_mismatch) — orthogonal to edge (#212). value = channel value x the
// channel's wire scale. proto3 omits zero fields — the builder mirrors that.
function pbSint(tag, v) { return pbTV(tag, v < 0 ? -v * 2 - 1 : v * 2); }
function alarmEvent(slot, channel, edge, type, rel, value, rule, sensorType) {
  let e = [];
  if (slot) e = e.concat(pbTV(1, slot));
  if (edge) e = e.concat(pbTV(2, edge));
  if (rel) e = e.concat(pbTV(4, rel));
  if (value !== null && value !== undefined) e = e.concat(pbSint(5, value));
  if (rule) e = e.concat(pbTV(7, rule));
  if (type) e = e.concat(pbTV(9, type));
  if (channel) e = e.concat(pbTV(10, channel));
  if (sensorType !== undefined) e = e.concat(pbTV(11, sensorType));
  return e;
}
function buildAlarmReport(base, total, events, synced) {
  // 0x01 = APP_PROTO_VERSION prefix (#165), then the AlarmReport protobuf.
  let b = [0x01].concat(pbTV(1, base)).concat(pbTV(2, total));
  for (const e of events) b = b.concat(pbLD(3, e));
  // time_synced (field 4). Omitted when undefined → old-FW "treat as synced".
  if (synced !== undefined) b = b.concat(pbTV(4, synced ? 1 : 0));
  return b;
}

test("decodeUplink decodes an fPort-3 alarm batch (threshold + state)", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 2, [
    alarmEvent(0, 0, 0, 2, 10, 2660, 7), // mb temperature, activate, HIGH, 26.6 °C, rule 7
    alarmEvent(0, 5, 0, 3, 15, 1),       // mb hall-left-state, activate, TRIGGER, level=1, rule 0
  ]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;

  assert.equal(d.format, "full");
  assert.equal(d.total, undefined); // #595: only `truncated` when events are missing
  assert.equal(d.base_time, undefined); // #595: in every alarms[].time
  assert.equal(d.truncated, undefined);
  assert.equal(d.alarms.length, 2);

  assert.equal(d.alarms[0].rule, "alarm_7");
  assert.equal(d.alarms[0].slot, "mb");
  assert.equal(d.alarms[0].channel, "temperature");
  assert.equal(d.alarms[0].sensor_type, undefined); // motherboard: not sent
  assert.equal(d.alarms[0].event, "activate");
  assert.equal(d.alarms[0].type, "high");
  assert.equal(d.alarms[0].value, 26.6);
  assert.equal(d.alarms[0].time, base + 10);

  assert.equal(d.alarms[1].rule, "alarm_0"); // omitted on the wire → rule 0
  assert.equal(d.alarms[1].slot, "mb");
  assert.equal(d.alarms[1].channel, "hall-left-state");
  assert.equal(d.alarms[1].event, "activate");
  assert.equal(d.alarms[1].type, "trigger");
  assert.equal(d.alarms[1].value, 1); // digital level
  assert.equal(d.alarms[1].time, base + 15);
});

// #430: TYPE_SENSOR_MISMATCH (5) on slot s1: rule 0xFF (watchdog), channel
// null (the whole slot), sensor_type (field 11) = expected machine-probe (3),
// value = detected dallas (2). Then the deactivate edge naming the same types.
test("fPort-3 batch: sensor mismatch names expected + detected type (#430)", () => {
  const ev = (edge) => alarmEvent(1, 0, edge, 5, 3, 2, 0xff, 3);
  const d = codec.decodeUplink({ bytes: buildAlarmReport(1780000000, 2, [ev(0), ev(1)]), fPort: 3 }).data;
  assert.equal(d.alarms.length, 2);
  assert.deepEqual(d.alarms[0], {
    slot: "s1", sensor_type: "machine-probe", rule: "sensor", event: "activate",
    type: "sensor_mismatch", time: 1780000003, detected_type: "dallas",
  });
  assert.equal(d.alarms[1].event, "deactivate");
  assert.equal(d.alarms[1].detected_type, "dallas");
});

test("fPort-3 batch time_synced=false → per-event time null (L-3/L-4)", () => {
  // base_time is uptime-relative; the report flags it unsynced, so per-event
  // times must be null instead of a bogus ~1970 date. Values still decode.
  const f = buildAlarmReport(120, 1, [
    alarmEvent(0, 0, 0, 2, 10, 2660, 7), // mb temperature HIGH 26.6 °C
  ], false);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.time_synced, false);
  assert.equal(d.alarms.length, 1);
  assert.equal(d.alarms[0].time, null);
  assert.equal(d.alarms[0].value, 26.6);
});

test("fPort-3 batch: slot humidity deactivate + truncation flag (total > events)", () => {
  const base = 1780000000;
  // s2 machine-probe humidity (channel 1, x2), deactivate, type low, 45 %RH
  const f = buildAlarmReport(base, 5, [alarmEvent(2, 1, 1, 1, 0, 90, 0, 3)]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.alarms.length, 1);
  assert.equal(d.truncated, true); // 5 alarms occurred, only 1 fit the frame
  assert.equal(d.alarms[0].slot, "s2");
  assert.equal(d.alarms[0].channel, "humidity");
  assert.equal(d.alarms[0].sensor_type, "machine-probe");
  assert.equal(d.alarms[0].event, "deactivate");
  assert.equal(d.alarms[0].type, "low");
  assert.equal(d.alarms[0].value, 45);
  assert.equal(d.alarms[0].time, base);
});

test("fPort-3 batch: negative threshold value round-trips via sint zigzag", () => {
  const base = 1780000000;
  // s3 dallas temperature (channel 0), -12.34 °C, lo
  const f = buildAlarmReport(base, 1, [alarmEvent(3, 0, 0, 1, 5, -1234, 2, 2)]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.alarms[0].slot, "s3");
  assert.equal(d.alarms[0].channel, "temperature");
  assert.equal(d.alarms[0].rule, "alarm_2");
  assert.equal(d.alarms[0].type, "low");
  assert.equal(d.alarms[0].value, -12.34);
});

test("fPort-3 batch: accel motion state activate", () => {
  const base = 1780652851;
  // mb accel-motion (channel 17) activate, type trigger, value=1
  const f = buildAlarmReport(base, 1, [alarmEvent(0, 17, 0, 3, 0, 1)]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.truncated, undefined);
  assert.equal(d.alarms.length, 1);
  assert.equal(d.alarms[0].slot, "mb");
  assert.equal(d.alarms[0].channel, "accel-motion");
  assert.equal(d.alarms[0].event, "activate");
  assert.equal(d.alarms[0].type, "trigger");
  assert.equal(d.alarms[0].value, 1);
  assert.equal(d.alarms[0].time, base);
});

test("fPort-3 batch: low-battery watchdog event (battery-voltage, type=low, rule 0xFE)", () => {
  const base = 1780000000;
  // mb battery-voltage (channel 20, x1000), activate, type low (1), 2.15 V, rule 254
  const f = buildAlarmReport(base, 1, [alarmEvent(0, 20, 0, 1, 0, 2150, 254)]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.alarms.length, 1);
  assert.equal(d.alarms[0].rule, "power"); // legacy 0xFE + low → battery_low
  assert.equal(d.alarms[0].slot, "mb");
  assert.equal(d.alarms[0].channel, "battery-voltage");
  assert.equal(d.alarms[0].event, "activate");
  assert.equal(d.alarms[0].type, "battery_low");
  assert.equal(d.alarms[0].value, 2.15); // mV unscaled to V
});

test("fPort-3 batch: no-data watchdog event (type=no_data, rule 0xFF)", () => {
  const base = 1780000000;
  // s1 dallas temperature stopped reporting: activate, type no_data (4), no
  // value, rule 0xFF (255)
  const f = buildAlarmReport(base, 1, [alarmEvent(1, 0, 0, 4, 0, null, 255, 2)]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.alarms.length, 1);
  assert.equal(d.alarms[0].rule, "sensor"); // legacy 0xFF
  assert.equal(d.alarms[0].slot, "s1");
  assert.equal(d.alarms[0].part, "ds18b20");
  assert.equal(d.alarms[0].sensor_type, "dallas");
  assert.equal(d.alarms[0].event, "activate");
  assert.equal(d.alarms[0].type, "no_data");
  assert.equal(d.alarms[0].value, undefined);
});

test("fPort-3 batch: 1-Wire no_data per part and per device", () => {
  const base = 1780000000;
  // s2 machine probe: the LIS2DH12 failed (alarm on its first channel, tilt =
  // ch 5), then the whole probe was unplugged (channel 255).
  const f = buildAlarmReport(base, 2, [
    alarmEvent(2, 5, 0, 4, 0, null, 255, 3),
    alarmEvent(2, 255, 0, 4, 10, null, 255, 3),
  ]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.alarms.length, 2);
  assert.equal(d.alarms[0].channel, undefined); // a chip: named by its part
  assert.equal(d.alarms[0].part, "lis2dh12");
  assert.equal(d.alarms[0].sensor_type, "machine-probe");
  assert.equal(d.alarms[1].channel, "device");
  assert.equal(d.alarms[1].part, undefined);
  assert.equal(d.alarms[1].type, "no_data");
});

test("fPort-3 batch: version prefix is stripped, body decodes after byte 0", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 1, [alarmEvent(0, 0, 0, 2, 10, 2660, 7)]);
  assert.equal(f[0], 0x01); // APP_PROTO_VERSION prefix present (#165)
  const r = codec.decodeUplink({ bytes: f, fPort: 3 });
  assert.equal(r.warnings.length, 0);
  assert.equal(r.data.alarms[0].time, base + 10);
  assert.equal(r.data.alarms[0].value, 26.6);
});

test("fPort-3 batch: unknown version byte is an error", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 1, [alarmEvent(0, 0, 0, 2, 10, 2660, 7)]);
  f[0] = 0x04; // an unexpected version prefix (0x02 compact, 0x03 raw)
  const r = codec.decodeUplink({ bytes: f, fPort: 3 });
  assert.deepEqual(r.data, {});
  assert.match(r.errors[0], /unknown payload version 0x4/);
});

test("req_events priority round-trips", () => {
  const enc = codec.encodeDownlink({ data: { seq: 9, command: "req_events", req_events: { ranges: [[5, 3]], priority: 1 } } });
  assert.deepEqual(enc.errors, []);
  const dec = codec.decodeDownlink({ bytes: enc.bytes, fPort: enc.fPort }).data;
  assert.deepEqual(dec.req_events, { ranges: [[5, 3]], priority: 1 });
});

// --- Negative: a corrupted frame must change the result (tests are sensitive) ---
test("a tampered command byte does not silently decode to the original", () => {
  const good = codec.decodeDownlink({ bytes: hex("08032200"), fPort: 85 }).data;
  // flip the command tag (0x22 get_info -> 0x3a reboot)
  const bad = codec.decodeDownlink({ bytes: hex("08033a00"), fPort: 85 }).data;
  assert.notDeepEqual(bad, good);
  assert.equal(bad.command, "reboot");
});

test("a truncated buffer is handled without throwing", () => {
  assert.doesNotThrow(() => codec.decodeUplink({ bytes: hex("7a01"), fPort: 1 }));
  assert.doesNotThrow(() => codec.decodeDownlink({ bytes: hex("0801"), fPort: 85 }));
});

test("alarm slot set_param encodes as native bytes and round-trips (LRW)", () => {
  // Packed 18-byte rule: flags present|enabled, slot mb, channel temperature,
  // sensor_type motherboard, lo=5 hi=30 dwell=1.
  const rule = "0300000100000000a0400000f0410000803f";
  const enc = codec.encodeDownlink({ data: { command: "set_param", seq: 1, set_param: { alarms: { alarm_0: rule } } } });
  assert.equal(enc.errors.length, 0, "encode errors");
  assert.equal(enc.fPort, 85);
  // The rule must appear raw on the wire (native bytes, 18 B), not as 36 hex chars.
  assert.ok(Buffer.from(enc.bytes).toString("hex").includes(rule));
  const dec = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(dec.set_param.alarms.alarm_0, rule);

  // ConfigDump (uplink) presents an alarm slot as hex too. Wire: ver 01, seq 1,
  // config_dump{ page_count=1, alarms{ alarm_0 } }. alarm_0 = alarms field 3
  // (the *_counter slots moved to the sensors group), tag 0x1a.
  const dump = hex("0108012218100132141a12" + rule);
  const u = codec.decodeUplink({ bytes: dump, fPort: 85 }).data;
  assert.equal(u.config_dump.alarms.alarm_0, rule);
});

// #205 follow-up: a config-enabled analog sensor is always on the wire; a NaN
// reading is sent as a sentinel and must decode to null (not a huge number).
test("fPort-2 telemetry: not-available sentinels decode to null", () => {
  // 01 version, temperature (field 3, tag 0x18) = INT32_MIN sentinel
  // (zigzag 0xFFFFFFFF), humidity (field 4, tag 0x20) = UINT32_MAX sentinel.
  const got = codec.decodeUplink({ bytes: hex("0118ffffffff0f20ffffffff0f"), fPort: 2 }).data;
  assert.equal(got.temperature, null);
  assert.equal(got.humidity, null);
});

// #483: firmware now omits a NaN analog reading; only the system group is on
// the wire and the absent sensor keys are simply not in the decoded object.
test("fPort-2 telemetry: omitted analog readings stay absent", () => {
  // 01 version, voltage (field 1, tag 0x08) = 150 (3.0 V), system_flags (tag 0x10) = 0
  const got = codec.decodeUplink({ bytes: hex("01089601" + "1000"), fPort: 2 }).data;
  assert.equal(got.temperature, undefined);
  assert.equal(got.pressure, undefined);
  assert.equal(got.altitude, undefined);
  assert.equal(got.illuminance, undefined);
});

// #205 follow-up / #212: no_data watchdog event (sensor stopped reporting).
// rule 0xFF, type=no_data (field 9 = 4), value absent.
test("fPort-3 alarm: no_data type decodes (sensor stopped reporting)", () => {
  const base = 1780000000;
  const ev = pbTV(7, 255).concat(pbTV(9, 4)); // rule=255, type=no_data (slot/channel default mb/temperature)
  const f = buildAlarmReport(base, 1, [ev]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.alarms[0].rule, "sensor"); // legacy 0xFF
  assert.equal(d.alarms[0].type, "no_data");
  assert.equal(d.alarms[0].slot, "mb");
  assert.equal(d.alarms[0].channel, "temperature");
  assert.equal(d.alarms[0].value, undefined);
});

// --- H2: config maps no longer drop LoRaWAN-readable fields ----------------
test("set_param application.battery_level round-trips (#H2)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 1, command: "set_param", set_param: { application: { battery_level: 2000 } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.application.battery_level, 2000);
});

test("set_param application.vendor_reset_allow round-trips (#H2)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 2, command: "set_param", set_param: { application: { vendor_reset_allow: true } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.application.vendor_reset_allow, 1);
});

test("set_param application.interval_announce round-trips (#445)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 3, command: "set_param", set_param: { application: { interval_announce: 12 } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.application.interval_announce, 12);
});

test("set_param lorawan.radio_mode (enum) + link-check fields round-trip (#H2)", () => {
  const enc = codec.encodeDownlink({
    data: {
      seq: 3, command: "set_param",
      set_param: {
        lorawan: {
          radio_mode: "P2P", radio_link_check_interval: 7, radio_link_check_fail_rejoin: 3,
        },
      },
    },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.lorawan.radio_mode, 2); // P2P index
  assert.equal(back.set_param.lorawan.radio_link_check_interval, 7);
  assert.equal(back.set_param.lorawan.radio_link_check_fail_rejoin, 3);
});

// lrw_region AS923 (#409 A6) = 3 on the wire.
test("set_param lorawan.region AS923 round-trips (#409)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 6, command: "set_param", set_param: { lorawan: { region: "AS923" } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.lorawan.region, 3);
});

// lrw_datarate (#409 A3): enum on the wire, AUTO = 0 and DRn = n + 1.
test("set_param lorawan.datarate (enum) round-trips (#409)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 5, command: "set_param", set_param: { lorawan: { datarate: "DR3", adr: false } } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.set_param.lorawan.datarate, 4); // DR3 -> wire value 4
  assert.equal(back.set_param.lorawan.adr, 0);
});

test("encode surfaces an error on an unknown config field instead of a silent no-op (#H2)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 4, command: "set_param", set_param: { application: { not_a_field: 1 } } },
  });
  assert.equal(enc.errors.length, 1, "expected one error");
  assert.match(enc.errors[0], /unknown config field: not_a_field/);
  assert.deepEqual(enc.bytes, []);
});

test("get_param.page encodes and decodes (#93.3 / M12)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 5, command: "get_param", get_param: { application_field: [6, 7], page: 1 } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.deepEqual(back.get_param.application_field, [6, 7]);
  assert.equal(back.get_param.page, 1);
});

// --- #345: encodeDownlinkCommand/decodeDownlinkCommand previously dropped
// clock_sync.unix_time and req_history_page's fields entirely (silent no-op
// body instead of an error) -------------------------------------------------
test("clock_sync.unix_time round-trips instead of encoding an empty body (#345)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 6, command: "clock_sync", clock_sync: { unix_time: 1786449445 } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  assert.ok(enc.bytes.length > 2, "body must not be empty");
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.clock_sync.unix_time, 1786449445);
});

test("clock_sync with no unix_time still encodes an empty body (network re-sync)", () => {
  const enc = codec.encodeDownlink({ data: { seq: 7, command: "clock_sync" } });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.command, "clock_sync");
  assert.equal(back.clock_sync.unix_time, undefined);
});

test("req_history_page.from_unix/to_unix/start_ord round-trip (#345, #260)", () => {
  const enc = codec.encodeDownlink({
    data: {
      seq: 8, command: "req_history_page",
      req_history_page: { from_unix: 1780000000, to_unix: 1780003600, start_ord: 440 },
    },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.equal(back.req_history_page.from_unix, 1780000000);
  assert.equal(back.req_history_page.to_unix, 1780003600);
  assert.equal(back.req_history_page.start_ord, 440);
});

// #554: Telemetry.record_seq (field 32) = low 7 bits of the history ordinal.
test("fPort-2 telemetry decodes record_seq (field 32, #554)", () => {
  // tag (32<<3)=0x80 0x02, value 127 = 7f
  const got = codec.decodeUplink({ bytes: hex("0180027f"), fPort: 2 }).data;
  assert.equal(got.record_seq, 127);
});

test("req_history ranges/seqs round-trip, seq 0 kept (#554)", () => {
  let enc = codec.encodeDownlink({
    data: { seq: 9, command: "req_history", req_history: { ranges: [[0, 3], [125, 4]] } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  let back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.deepEqual(back.req_history.ranges, [[0, 3], [125, 4]]);
  // a flat list (older callers) encodes to the same bytes
  const flat = codec.encodeDownlink({
    data: { seq: 9, command: "req_history", req_history: { ranges: [0, 3, 125, 4] } },
  });
  assert.deepEqual(flat.bytes, enc.bytes);
  enc = codec.encodeDownlink({
    data: { seq: 9, command: "req_history", req_history: { seqs: [125, 126, 5, 0] } },
  });
  back = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  assert.deepEqual(back.req_history.seqs, [125, 126, 5, 0]);
  // matches the firmware test vector (tests/cmd test_req_history_by_seq)
  assert.equal(Buffer.from(enc.bytes).toString("hex").endsWith("5a0622047d7e0500"), true);
});

// --- buzzer_play: encodeDownlinkCommand previously had no branch for it, so
// the body stayed empty (silently producing a STOP instead of the requested
// melody). BuzzerPlay has no oneof/nesting quirks decodeDownlinkCommand
// special-cases (unlike set_param/get_param/etc.), and there is no per-command
// decode branch for tag 28 — so a round-trip via decodeDownlink is not
// available; assert directly on the encoded wire bytes instead.
test("buzzer_play encodes a non-empty body (kind + repeat_s)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 1, command: "buzzer_play", buzzer_play: { kind: 5, repeat_s: 30 } },
  });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  assert.equal(enc.fPort, 85);
  assert.ok(enc.bytes.length > 0, "body must not be empty (old bug: silent STOP)");
  // seq=1 (tag 0x08, varint 1), then field 28 length-delimited (tag (28<<3)|2 =
  // 0xe2 0x01, varint-encoded as two bytes since 226 > 127), then the body:
  // tag 1 varint (0x08) value 5, tag 2 varint (0x10) value 30.
  const hexOut = toHex(enc.bytes);
  assert.equal(hexOut, "0801e201040805101e");
  // Manually decode the BuzzerPlay body (bytes after the outer length prefix)
  // to confirm kind/repeat_s land at the documented tag positions.
  const body = enc.bytes.slice(enc.bytes.length - 4); // last 4 bytes: 08 05 10 1e
  assert.deepEqual(Array.from(body), [0x08, 0x05, 0x10, 0x1e]);
});

test("buzzer_play with empty body encodes a stop (proto3 default)", () => {
  const enc = codec.encodeDownlink({ data: { seq: 2, command: "buzzer_play" } });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  // seq=2 (0x08 0x02) + field 28 length-delimited with length 0 (0xe2 0x01 0x00).
  assert.equal(toHex(enc.bytes), "0802e20100");
});

// --- get_settings: empty-body command (field 31); the answer is a plain
// ConfigDump with the command's seq, decoded by the existing config_dump path.
test("get_settings encodes an empty body on field 31 and round-trips", () => {
  const enc = codec.encodeDownlink({ data: { seq: 7, command: "get_settings" } });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  assert.equal(enc.fPort, 85);
  // seq=7 (0x08 0x07) + field 31 length-delimited, length 0: tag (31<<3)|2 = 250
  // = 0xfa 0x01 as a varint.
  assert.equal(toHex(enc.bytes), "0807fa0100");
  const dec = codec.decodeDownlink({ fPort: 85, bytes: enc.bytes });
  assert.equal(dec.data.command, "get_settings");
  assert.equal(dec.data.seq, 7);
});

test("get_settings answer decodes as a ConfigDump with its seq", () => {
  // FW answer (tests/cmd test_get_settings_one_frame shape): version 01, seq 7,
  // config_dump (4) { application (4) { interval_sample 60, interval_report 900 } }.
  const r = codec.decodeUplink({ fPort: 85, bytes: [...hex("01080722072205103c188407")] });
  assert.equal(r.errors.length, 0, "decode errors: " + r.errors);
  assert.equal(r.data.seq, 7);
  assert.equal(r.data.config_dump.application.interval_sample, 60);
  assert.equal(r.data.config_dump.application.interval_report, 900);
  assert.equal(r.data.pages, undefined, "one frame: no pages");
});

// --- get_radio_state (#446): Command field 32, optional page; the answer is
// Response.radio_state (field 14), paged field by field over a radio (#425).
test("get_radio_state encodes field 32 (empty / with page) and round-trips", () => {
  const enc = codec.encodeDownlink({ data: { seq: 7, command: "get_radio_state" } });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  assert.equal(enc.fPort, 85);
  // tag (32<<3)|2 = 258 = 0x82 0x02 as a varint, length 0.
  assert.equal(toHex(enc.bytes), "0807820200");
  const dec = codec.decodeDownlink({ fPort: 85, bytes: enc.bytes });
  assert.equal(dec.data.command, "get_radio_state");
  assert.equal(dec.data.seq, 7);
  const paged = codec.encodeDownlink({
    data: { seq: 7, command: "get_radio_state", get_radio_state: { page: 2 } },
  });
  assert.equal(toHex(paged.bytes), "08078202020802");
});

test("get_radio_state answer page decodes only the fields it carries", () => {
  // version 01, seq 7, radio_state (14) { state 2, sf 7, tx_power_dbm 14,
  // ul_rssi -58, ul_snr 12, retry_count 15, fail_count 5 }, page 0 of 2.
  const r = codec.decodeUplink({
    fPort: 85,
    bytes: [...hex("010807721008021007201c48735018b0010fb8010560006802")],
  });
  assert.equal(r.errors.length, 0, "decode errors: " + r.errors);
  assert.equal(r.data.seq, 7);
  assert.equal(r.data.page_count, 2);
  assert.equal(r.data.pages, undefined); // #595
  assert.deepEqual(r.data.radio_state, {
    state: "healthy", sf: 7, tx_power_dbm: 14, ul_rssi: -58, ul_snr: 12,
    retry_count: 15, fail_count: 5,
  });
});

// --- Fix for a systemic decoder hang: _pbReadVarint(bytes, offset) with
// offset >= bytes.length returned {next: offset} UNCHANGED (loop body never
// ran), so any `while (p < end)` loop bounded by a length taken FROM the
// payload (not bytes.length) spun forever once `end` exceeded the real
// buffer — a malformed/truncated frame could hang the ChirpStack/TTN sandbox,
// which has no execution timeout. Every such loop now also requires
// `idx < bytes.length`. These three cases exercise three different decoders
// (Info, set_param SetParam-in-DownlinkCommand, and the fPort-3 AlarmEvent
// decoder) with a declared length that overruns the real byte array.
test("decodeUplink (fPort 85, Info) terminates on an over-length declared field (#hang)", () => {
  // version 0x01 stripped; remaining bytes: tag=0x1a (field 3 Info, wire 2),
  // len=0x7f (127) -- far beyond the 0-byte remainder that actually follows.
  const got = codec.decodeUplink({ bytes: hex("011a7f"), fPort: 85 });
  assert.equal(typeof got, "object");
  assert.equal(typeof got.data, "object");
  // Info decode bails out immediately (no bytes left) but still returns the
  // well-formed Info skeleton with its defaults.
  assert.equal(got.data.info.fw_version, "0.0.0");
  assert.deepEqual(got.data.info.active_alarms, []);
});

test("decodeDownlink (fPort 85, set_param body) terminates on an over-length declared field (#hang)", () => {
  // tag=0x12 (field 2 set_param, wire 2), len=0x7f (127) -- no bytes follow.
  const got = codec.decodeDownlink({ bytes: hex("127f"), fPort: 85 });
  assert.equal(got.data.command, "set_param");
  assert.deepEqual(got.data.set_param, {});
});

test("decodeUplink (fPort 3, AlarmEvent) terminates on an over-length declared field (#hang)", () => {
  // version 0x01 stripped; remaining bytes: tag=0x1a (field 3 events, wire 2),
  // len=0x7f (127) -- no bytes follow, so the AlarmEvent decodes to defaults.
  const got = codec.decodeUplink({ bytes: hex("011a7f"), fPort: 3 });
  assert.equal(got.data.alarms.length, 1);
  assert.equal(got.data.alarms[0].slot, "mb");
  assert.equal(got.data.alarms[0].type, "type_0");
});

// --- set_param alarms_replace (field 6, WP8): empty every alarm slot before the
// message's alarms group is applied (the host rewrites the whole table).
test("set_param alarms_replace encodes field 6 and round-trips", () => {
  const enc = codec.encodeDownlink({ data: { seq: 8, command: "set_param", set_param: { alarms_replace: true } } });
  assert.equal(enc.errors.length, 0, "encode errors: " + enc.errors);
  // seq 8, set_param (field 2) len 2 { field 6 varint 1 }
  assert.equal(toHex(enc.bytes), "080812023001");
  const dec = codec.decodeDownlink({ fPort: 85, bytes: enc.bytes });
  assert.equal(dec.data.command, "set_param");
  assert.equal(dec.data.set_param.alarms_replace, true);
});

test("lorawan link-check fields: old names still encode (v1.5.0 rename alias)", () => {
  const oldEnc = codec.encodeDownlink({ data: { command: "set_param", seq: 3,
    set_param: { lorawan: { link_check_interval: 7, link_check_fail_rejoin: 4 } } } });
  const newEnc = codec.encodeDownlink({ data: { command: "set_param", seq: 3,
    set_param: { lorawan: { radio_link_check_interval: 7, radio_link_check_fail_rejoin: 4 } } } });
  assert.deepEqual(oldEnc.errors || [], []);
  assert.deepEqual(oldEnc.bytes, newEnc.bytes, "same tags 13/14 on the wire");
  const dec = codec.decodeDownlink({ fPort: 85, bytes: newEnc.bytes }).data;
  assert.equal(dec.set_param.lorawan.radio_link_check_interval, 7);
  assert.equal(dec.set_param.lorawan.radio_link_check_fail_rejoin, 4);
});

// --- fPort 11: compact 11 B tier telemetry ---------------------------------
// Frames from tests/compose (app_compose.c ct_*): test_compact_base_frame,
// test_compact_full_report and test_compact_na_codes.
test("fPort 11 base frame", () => {
  const d = codec.decodeUplink({ fPort: 11, bytes: hex("00bc133132ee2d77000000") }).data;
  assert.equal(d.compact, "base");
  assert.equal(d.voltage, 3);
  assert.equal(d.temperature, 23.5);
  assert.equal(d.humidity, 50);
  assert.equal(d.pressure, 1013.2);
  assert.ok(Math.abs(d.illuminance - 300) / 300 < 0.07, `lux ${d.illuminance}`);
  assert.equal(d.orientation, undefined, "accel off -> absent");
  assert.equal(d.motion_count, undefined);
});

test("fPort 11 NA codes decode to null", () => {
  const d = codec.decodeUplink({ fPort: 11, bytes: hex("00fff0ffffffff7f000000") }).data;
  assert.equal(d.voltage, null);
  assert.equal(d.temperature, null);
  assert.equal(d.humidity, null);
  assert.equal(d.pressure, undefined, "barometer off -> absent");
});

test("fPort 11 full report: counters, dallas, machine probe A/B", () => {
  const up = (h) => codec.decodeUplink({ fPort: 11, bytes: hex(h) }).data;
  const c = up("04117011000000000000");
  assert.equal(c.compact, "counters");
  assert.equal(c.hall_left_count, 70000 % 65536);
  assert.equal(c.hall_left_is_active, true);
  assert.equal(c.input_a_count, undefined);

  const dl = up("0cf2ffd5fcffff");
  assert.deepEqual(dl.w1_sensors, [
    { slot: 2, type: "dallas", values: { temperature: -12.3 } },
  ]);

  const a = up("104e8ced603c01").w1_sensors[0];
  assert.equal(a.slot, 3);
  assert.equal(a.type, "machine-probe");
  assert.ok(Math.abs(a.values.temperature - 23.65) <= 0.051);
  assert.equal(a.values.humidity, 54);
  assert.equal(a.values["temperature-aux"], 22.5);
  assert.ok(Math.abs(a.values.illuminance - 27) <= 2, `lux ${a.values.illuminance}`);
  assert.equal(a.values.tilt, 1);
  assert.equal(a.values["accel-x"], undefined, "part B only");

  const b = up("14068000a2df7f").w1_sensors[0];
  assert.equal(b.slot, 3);
  assert.equal(b.values["magnetic-field"], 0.1);
  assert.equal(b.values["accel-x"], 0.4);
  assert.equal(b.values["accel-y"], -9.4);
  assert.equal(b.values["accel-z"], -0.6);
  assert.equal(b.units, undefined);
});

test("fPort 11 log lux code is within one step over the range", () => {
  // Encoder mirror of ct_put_lux(): 2-lx units, 4-bit exponent + 4-bit mantissa.
  const enc = (lux) => {
    const v = Math.min(Math.floor(lux / 2), 0xffff) + 1;
    const e = 31 - Math.clz32(v);
    const m = e >= 4 ? (v >> (e - 4)) & 15 : (v << (4 - e)) & 15;
    return e * 16 + m;
  };
  for (const lux of [0, 2, 10, 50, 300, 1000, 20000, 83000]) {
    const c = enc(lux);
    const back = codec.decodeUplink({
      fPort: 11,
      // base frame with only the light mask bit and the lux code at bits 52..59
      bytes: (() => {
        const b = new Array(11).fill(0);
        const put = (pos, v, bits) => { for (let i = 0; i < bits; i++) if ((v >> i) & 1) b[(pos + i) >> 3] |= 1 << ((pos + i) & 7); };
        put(8, 127, 7); put(15, 4, 5); put(52, c, 8);
        return b;
      })(),
    }).data.illuminance;
    assert.ok(Math.abs(back - lux) <= Math.max(2, lux * 0.07), `lux ${lux} -> ${back}`);
  }
});

test("empty history frame carries oldest_ord (#554)", () => {
  // Response{ seq 7, history_frame{ oldest_ord = 250 } }: the asked records are gone
  const hfb = pbTV(13, 250);
  const f = [0x01].concat(pbTV(1, 7)).concat(pbLD(5, hfb));
  const hf = codec.decodeUplink({ bytes: f, fPort: 85 }).data.history_frame;
  assert.equal(hf.oldest_ord, 250);
});

// Alarm log (#597): fPort 3 carries the logged alarm edges (motion start /
// end of a level rule here).
test("fPort-3 event log batch: motion start + end", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 2, [
    alarmEvent(0, 17, 0, 3, 0, 1, 0),  // accel-motion, activate, TRIGGER
    alarmEvent(0, 17, 1, 3, 75, 0, 0), // accel-motion, deactivate after 75 s
  ]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.events, undefined);
  assert.equal(d.alarms.length, 2);
  assert.equal(d.alarms[0].channel, "accel-motion");
  assert.equal(d.alarms[0].event, "activate");
  assert.equal(d.alarms[0].time, base);
  assert.equal(d.alarms[1].event, "deactivate");
  assert.equal(d.alarms[1].time, base + 75);
});

test("alarm log trigger fields encode and decode (alarms 25..26)", () => {
  const cfg = { alarm_send_count: 20, alarm_send_interval: 3600 };
  const data = { seq: 7, command: "set_param", set_param: { alarms: cfg } };
  const enc = codec.encodeDownlink({ data });
  assert.deepEqual(enc.errors || [], []);
  const dec = codec.decodeDownlink({ bytes: enc.bytes, fPort: 85 }).data;
  const a = dec.set_param.alarms;
  assert.equal(a.alarm_send_count, 20);
  assert.equal(a.alarm_send_interval, 3600);
  assert.equal(a.event_log_enable, undefined);
});

// Event log PoC: req_events downlink round-trip.
test("req_events downlink encodes and decodes", () => {
  const enc = codec.encodeDownlink({ data: { seq: 7, command: "req_events", req_events: { from_unix: 1794224900, to_unix: 1794225100 } } });
  assert.deepEqual(enc.errors || [], []);
  assert.equal(enc.fPort, 85);
  const dec = codec.decodeDownlink({ fPort: 85, bytes: enc.bytes }).data;
  assert.equal(dec.seq, 7);
  assert.deepEqual(dec.req_events, { from_unix: 1794224900, to_unix: 1794225100 });
});


// event_format raw (0x03): 10 B header (first_seq) + 3 B per event.
test("fPort-3 raw event batch", () => {
  const base = 1780000000;
  const b = [0x03].concat(le32(base), [0x01], le32(500),
    [0x00, 0x00, 0x00,        // rel 0, activate, rule 0
     0x4b, 0x00, 0x80,        // rel 75, deactivate, rule 0
     0x2c, 0x01, 0x40]);      // rel 300, activate, sensor (no_data)
  const r = codec.decodeUplink({ bytes: b, fPort: 3 });
  assert.deepEqual(r.warnings, []);
  const d = r.data;
  assert.equal(d.format, "raw");
  assert.equal(d.first_seq, 500);
  assert.equal(d.replay, undefined);
  assert.deepEqual(d.alarms[0], { seq: 500, rule: "alarm_0", event: "activate", time: base });
  assert.deepEqual(d.alarms[1], { seq: 501, rule: "alarm_0", event: "deactivate", time: base + 75 });
  assert.equal(d.alarms[2].seq, 502);
  assert.equal(d.alarms[2].rule, "sensor");
  assert.equal(d.alarms[2].type, "no_data");
  assert.equal(d.alarms[2].time, base + 300);
});

test("fPort-3 raw event batch: unsynced keeps uptime", () => {
  const d = codec.decodeUplink({ bytes: [0x03, 10, 0, 0, 0, 0x00].concat(le32(1), [5, 0, 0x01]), fPort: 3 }).data;
  assert.equal(d.time_synced, false);
  assert.deepEqual(d.alarms[0], { seq: 1, rule: "alarm_1", event: "activate", time: null, uptime_s: 15 });
});

// Replay of single seqs: oldest_seq + a seq delta byte per event.
test("fPort-3 raw replay with seq deltas", () => {
  const base = 1780000000;
  const b = [0x03].concat(le32(base), [0x01 | 0x02 | 0x04], le32(40), le32(12),
    [0, 0, 0x02, 0,      // seq 40
     10, 0, 0x82, 3,     // seq 43
     20, 0, 0x02, 200]); // seq 243
  const r = codec.decodeUplink({ bytes: b, fPort: 3 });
  assert.deepEqual(r.warnings, []);
  const d = r.data;
  assert.equal(d.replay, true);
  assert.equal(d.oldest_seq, 12);
  assert.deepEqual(d.alarms.map((e) => e.seq), [40, 43, 243]);
  assert.equal(d.alarms[1].event, "deactivate");
  assert.equal(d.alarms[2].time, base + 20);
});

// Empty replay answer: nothing selected, only oldest_seq.
test("fPort-3 raw empty replay", () => {
  const d = codec.decodeUplink({ bytes: [0x03].concat(le32(0), [0x02], le32(90), le32(30)), fPort: 3 }).data;
  assert.equal(d.replay, true);
  assert.equal(d.oldest_seq, 30);
  assert.equal(d.alarms.length, 0);
});

// Full format: first_seq (7), replay (8), oldest_seq (9), own AlarmEvent.seq (12).
test("fPort-3 full batch carries seq", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 3, [
    alarmEvent(0, 17, 0, 3, 0, 1, 0),
    alarmEvent(0, 17, 1, 3, 5, 0, 0),
    alarmEvent(0, 17, 0, 3, 9, 1, 0).concat(pbTV(12, 77)),
  ]).concat(pbTV(7, 70), pbTV(8, 1), pbTV(9, 3));
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.first_seq, 70);
  assert.equal(d.replay, true);
  assert.equal(d.oldest_seq, 3);
  assert.deepEqual(d.alarms.map((e) => e.seq), [70, 71, 77]);
});

test("req_events by seq ranges and single seqs round-trip", () => {
  const e1 = codec.encodeDownlink({ data: { seq: 8, command: "req_events", req_events: { ranges: [[100, 4], [300, 17]] } } });
  assert.deepEqual(e1.errors || [], []);
  assert.deepEqual(codec.decodeDownlink({ fPort: 85, bytes: e1.bytes }).data.req_events, { ranges: [[100, 4], [300, 17]] });
  const e2 = codec.encodeDownlink({ data: { seq: 9, command: "req_events", req_events: { seqs: [1205, 1200, 1300] } } });
  assert.deepEqual(e2.errors || [], []);
  assert.deepEqual(codec.decodeDownlink({ fPort: 85, bytes: e2.bytes }).data.req_events, { seqs: [1200, 1205, 1300] });
  assert.ok(e2.bytes.length <= 51);
});

// event_format compact (0x02): AlarmReport with rel_s / edge / rule only.
test("fPort-3 compact event batch", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 2, [
    alarmEvent(0, 0, 0, 0, 0, null, 2),
    alarmEvent(0, 0, 1, 0, 75, null, 2),
  ]);
  f[0] = 0x02;
  const d = codec.decodeUplink({ bytes: f.concat(pbTV(7, 9)), fPort: 3 }).data;
  assert.equal(d.format, "compact");
  assert.deepEqual(d.alarms[0], { rule: "alarm_2", event: "activate", time: base, seq: 9 });
  assert.deepEqual(d.alarms[1], { rule: "alarm_2", event: "deactivate", time: base + 75, seq: 10 });
});

test("event_format set_param round-trip (alarms 28)", () => {
  const data = { seq: 30, command: "set_param", set_param: { alarms: { event_format: "raw" } } };
  const enc = codec.encodeDownlink({ fPort: 85, data });
  assert.deepEqual(enc.errors || [], []);
  const dec = codec.decodeDownlink({ fPort: 85, bytes: enc.bytes }).data;
  assert.equal(dec.set_param.alarms.event_format, "raw");
});

// Event log NFC read: req_events_page round-trip and the event_page response.
test("req_events_page encodes and decodes", () => {
  const enc = codec.encodeDownlink({ data: { seq: 5, command: "req_events_page", req_events_page: { start_seq: 10 } } });
  assert.deepEqual(enc.errors || [], []);
  assert.deepEqual(enc.bytes, [0x08, 0x05, 0x92, 0x02, 0x02, 0x08, 0x0a]);
  const dec = codec.decodeDownlink({ fPort: 85, bytes: enc.bytes }).data;
  assert.deepEqual(dec.req_events_page, { start_seq: 10 });
});

test("Response.event_page decodes events with seq and the cursor", () => {
  const base = 1780000000;
  const rep = buildAlarmReport(base, 2, [
    alarmEvent(0, 17, 0, 3, 0, 1, 0),
    alarmEvent(0, 17, 1, 3, 9, 0, 0).concat(pbTV(12, 50)),
  ]).slice(1).concat(pbTV(7, 40), pbTV(9, 1), pbTV(10, 51), pbTV(11, 1));
  // Field 16 needs a two-byte key (0x82 0x01), which pbLD does not emit.
  const resp = [0x01].concat(pbTV(1, 5), [0x82, 0x01, rep.length], rep);
  const d = codec.decodeUplink({ fPort: 85, bytes: resp }).data;
  const p = d.event_page;
  assert.ok(p, "event_page");
  assert.deepEqual(p.events.map((e) => e.seq), [40, 50]);
  assert.equal(p.next_seq, 51);
  assert.equal(p.has_more, true);
  assert.equal(p.oldest_seq, 1);
  assert.equal(p.events[1].time, base + 9);
});

// #601: built-in alarm bodies from the registry codecs.
test("fPort-3 batch: restart bitfield, chip no_data mask, boot flag (#601)", () => {
  const base = 1780000000;
  const f = buildAlarmReport(base, 2, [
    // restart: value 0x91 = iwdg (1) | 1 crash << 4 | boot guard bit 7, boot = true
    alarmEvent(0, 0, 0, 7, 0, 0x91, 0x70).concat(pbTV(13, 1)),
    // s2 machine probe LIS2DH12 (first health channel accel-x = 6), missing x/y/z
    alarmEvent(2, 6, 0, 4, 3, (1 << 6) | (1 << 7) | (1 << 8), 0x40, 3),
  ]);
  const d = codec.decodeUplink({ bytes: f, fPort: 3 }).data;
  assert.equal(d.boot, true);
  assert.deepEqual(d.alarms[0], {
    slot: "mb", reset_cause: "iwdg", crash_count: 1, boot_guard: true,
    rule: "system", type: "restart", event: "activate", time: base, boot: true,
  });
  assert.deepEqual(d.alarms[1], {
    slot: "s2", sensor_type: "machine-probe", part: "lis2dh12",
    missing: ["accel-x", "accel-y", "accel-z"],
    rule: "sensor", type: "no_data", event: "activate", time: base + 3,
  });
  assert.equal(d.alarms[1].boot, undefined);
});

test("get_info device_status bit 7 = alarm_restart, AlarmStatus rule (#601)", () => {
  // Info{ fw 1.4.2, device_status 0x81, active_alarms[ AlarmStatus{ rule 0x60,
  // type 6, channel 20 } ] }
  const st = [0x18, 0x06, 0x20, 0x14, 0x30, 0x60];
  const info = [0x08, 0x01, 0x10, 0x04, 0x18, 0x02, 0x70, 0x81, 0x01, 0x7a, st.length].concat(st);
  const got = codec.decodeUplink({ bytes: [0x01, 0x1a, info.length].concat(info), fPort: 85 }).data;
  assert.deepEqual(got.info.device_status, ["alarm_any", "alarm_restart"]);
  assert.deepEqual(got.info.active_alarms, [
    { slot: "mb", channel: "battery-voltage", rule: "power", type: "battery_low" },
  ]);
});

// Compact / raw carry only the rule: a built-in rule also names the type (#601).
test("fPort-3 compact built-in rules name the type (#601)", () => {
  const types = require("./alarm_types.json").types.filter((t) => t.rule != null);
  assert.ok(types.length >= 4);
  for (const t of types) {
    const f = buildAlarmReport(1780000000, 1, [alarmEvent(0, 0, 1, 0, 5, null, t.rule)]);
    f[0] = 0x02;
    const a = codec.decodeUplink({ fPort: 3, bytes: f }).data.alarms[0];
    assert.equal(a.type, t.name);
    assert.equal(a.rule, t.section);
    assert.equal(a.event, "deactivate");
  }
  // raw: 0x7F = saturated rule above 0x7E
  const r = codec.decodeUplink({ fPort: 3, bytes: [0x03, 0, 0, 0, 0, 0x01, 1, 0, 0, 0, 0, 0, 0x7f] }).data;
  assert.equal(r.alarms[0].rule, "radio");
});

test("req_history.priority round-trip (#592)", () => {
  const enc = codec.encodeDownlink({
    data: { seq: 9, command: "req_history", req_history: { ranges: [[105, 3]], priority: 1 } },
  });
  assert.deepEqual(enc.errors || [], []);
  const back = codec.decodeDownlink({ bytes: enc.bytes, fPort: enc.fPort }).data;
  assert.equal(back.req_history.priority, 1);
  assert.deepEqual(back.req_history.ranges, [[105, 3]]);
  const def = codec.encodeDownlink({
    data: { seq: 9, command: "req_history", req_history: { ranges: [[105, 3]] } },
  });
  assert.equal(codec.decodeDownlink({ bytes: def.bytes, fPort: def.fPort }).data.req_history.priority,
    undefined);
});

// --- Unknown fPort (#595) ------------------------------------------------
test("decodeUplink rejects unknown fPorts instead of the legacy bitmap (#595)", () => {
  // fPort 10 = calibration frame (calibration.js); it used to decode as v1.3 telemetry.
  for (const fPort of [4, 10, 12, 100]) {
    const r = codec.decodeUplink({ fPort, bytes: [...hex("08051005180a")] });
    assert.deepEqual(r.data, {});
    assert.deepEqual(r.errors, ["unsupported fPort " + fPort]);
  }
});

// --- #595: one readable form per value -----------------------------------
test("info and radio_state carry names, not numeric twins (#595)", () => {
  // Info: fw 2.1.0, build_type 0, device_status 0x10001, reset_cause 0x08
  const i = codec.decodeUplink({ fPort: 85, bytes: [...hex("0108071a0c080210012000708180045808")] }).data.info;
  assert.deepEqual(i, {
    debug: false, active_alarms: [], reset_cause: ["power_on"],
    fw_version: "2.1.0", build_type: "main", device_status: ["alarm_any", "time_unsynced"],
  });
  // radio_state: state 2, dev_addr 0x260b1234
  const r = codec.decodeUplink({ fPort: 85, bytes: [...hex("0108077208080268b4a4acb002")] }).data.radio_state;
  assert.deepEqual(r, { state: "healthy", dev_addr: "260b1234" });
});
