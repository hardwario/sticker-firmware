/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_CMD_H_
#define APP_CMD_H_

/* Standard includes */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 1-byte format version prefixed to application protobuf payloads so the
 * encoding can change incompatibly in future while staying decodable (protobuf
 * alone only handles additive field changes). Carried on fPort 2 (telemetry)
 * and fPort 85 (command response). fPort 1 legacy bitmap stays unversioned. */
#define APP_PROTO_VERSION 0x01

enum app_cmd_transport {
	APP_CMD_TRANSPORT_LRW,
	APP_CMD_TRANSPORT_NFC,
	APP_CMD_TRANSPORT_SHELL_DEBUG,
	/* Raw-LoRa P2P downlink command (0x56), dispatched by app_radio_p2p.c (#118 B4).
	 * Same generic Command/Response dispatch and writability gating as the
	 * LoRaWAN transport -- P2P is the network-server-less equivalent. */
	APP_CMD_TRANSPORT_P2P,
	/* NFC mailbox channel 0x02 (vendor), authenticated with vendor_token instead of
	 * secret_key (#316). Runs the same generic Command/Response dispatch; gates
	 * the vendor-only command (vendor_reset) and writable:[vendor] fields. */
	APP_CMD_TRANSPORT_VENDOR,
	/* Unencrypted, unauthenticated command channel (#415): a raw Command
	 * protobuf in, 0x01||Response out, no CCM/nonce/cache. Reachable over the
	 * NFC mailbox channel 0x03 and the `ats cmd plain` shell. A command answers
	 * on it ONLY by listing `plain_text` in app_config.yml (opt-in) — the
	 * implicit "omitted = all transports" default deliberately excludes it, so a
	 * command reaches plain_text only after a reviewed one-line yml change. The
	 * rule for such a command: read-only, disclosing identity-class data only
	 * (first user: get_claim_info). */
	APP_CMD_TRANSPORT_PLAIN_TEXT,
};

/* Aggregated device status reported in Device Info (device_status, fPort 85 +
 * NFC) and the plaintext get_basic_info. uint32 bitmask; proto3 omits a 0 so an
 * empty field means "all OK / nothing active". A set bit is always the notable /
 * active / degraded state (never "healthy"), so the empty field stays meaningful.
 * Bits are grouped by category (alarms / radio / hardware / system) with a
 * reserved tail in each group for future states.
 *
 * The layout was re-grouped for v1.5.0 (#415) — a clean break the mailbox move
 * already forced. device_status carries no per-frame layout version, so the
 * decoder is v1.5.0-specific; a still-deployed 1.4.x unit used a different layout
 * (distinguishable only by the Info fw_* version). Stable from v1.5.0 on — never
 * renumber again; new states take the reserved bits. Plain (1u << n), not zephyr
 * BIT(), so this header stays free of zephyr includes. */
/* Alarms (0-7) — derived read-only from the alarm latches, no side effects. */
#define APP_DEVICE_STATUS_ALARM_ANY       (1u << 0) /* any alarm latched active */
#define APP_DEVICE_STATUS_ALARM_THRESHOLD (1u << 1) /* analog threshold rule active */
#define APP_DEVICE_STATUS_ALARM_STATE     (1u << 2) /* discrete state rule active */
#define APP_DEVICE_STATUS_ALARM_RATE      (1u << 3) /* counter-rate rule active */
#define APP_DEVICE_STATUS_ALARM_NO_DATA   (1u << 4) /* no-data watchdog latched */
#define APP_DEVICE_STATUS_ALARM_LOW_BATT  (1u << 5) /* low-battery watchdog latched (#210) */
#define APP_DEVICE_STATUS_ALARM_SENSOR_MISMATCH                                                    \
	(1u << 6) /* a 1-Wire slot holds a device of another type (#430) */
#define APP_DEVICE_STATUS_ALARM_RESTART                                                            \
	(1u << 7) /* restarted after a crash, until the run is stable (#601) */
/* Radio (8-11). */
#define APP_DEVICE_STATUS_RADIO_OFF    (1u << 8) /* radio_mode == off: deliberately silent (#350) */
#define APP_DEVICE_STATUS_LRW_DISABLED (1u << 9) /* radio-silent: DevEUI all-zero (#98) */
#define APP_DEVICE_STATUS_RADIO_LINK_DOWN                                                          \
	(1u << 10) /* LoRaWAN link not healthy/warning (not alive) */
/* bit 11 reserved (radio) */
/* Hardware / health (12-15). */
#define APP_DEVICE_STATUS_NFC_DOWN      (1u << 12) /* NFC (ST25DV) init failed, degraded */
#define APP_DEVICE_STATUS_MAILBOX_DOWN  (1u << 13) /* ST25DV FTM mailbox not authorised (#414) */
#define APP_DEVICE_STATUS_I2C_WEDGED    (1u << 14) /* I2C bus wedged (fail streak >= threshold) */
#define APP_DEVICE_STATUS_HISTORY_DOWN  (1u << 15) /* history flash mount failed */
/* System (16-17). */
#define APP_DEVICE_STATUS_TIME_UNSYNCED (1u << 16) /* RTC not synced (no wall-clock) */
#define APP_DEVICE_STATUS_CLAIM_ACTIVE                                                             \
	(1u << 17) /* claim window open (claimable); clear = claimed (#415) */

/* Action the caller must perform AFTER the response has been sent (so the Ack
 * leaves before the device reboots). Set by app_cmd_handle(). */
enum app_cmd_action {
	APP_CMD_ACTION_NONE = 0,
	APP_CMD_ACTION_SETTINGS_SAVE, /* persist staged config + reboot */
	APP_CMD_ACTION_REBOOT,        /* reboot (discards staged edits) */
	/* Reset ladder (#299) — device_reset (renamed from the old, single
	 * factory_reset) keeps identity+full LoRaWAN; factory_reset (new, narrower)
	 * keeps identity only, drops the LoRaWAN session/keys. vendor_reset is
	 * reachable only over the vendor transport — NFC mailbox channel 0x02
	 * (decrypted with vendor_token, app_nfc.c) dispatched as a generic Command
	 * (#316), or the shell `settings vendor-reset`. */
	APP_CMD_ACTION_DEVICE_RESET,      /* defaults (keep identity+LoRaWAN) + reboot */
	APP_CMD_ACTION_FACTORY_RESET,     /* defaults (keep identity only) + reboot */
	APP_CMD_ACTION_VENDOR_RESET,      /* defaults (keep serial+vendor_token) + reboot */
	APP_CMD_ACTION_ENTER_CALIBRATION, /* persist calibration=true + reboot */
	APP_CMD_ACTION_LRW_RESET,       /* reset LoRaWAN NVM (counters+DevNonce) + reboot (#109) */
	APP_CMD_ACTION_LRW_JOIN,        /* trigger a forced (re)join, no reboot (#109) */
	APP_CMD_ACTION_COUNTERS_SAVE,   /* persist pulse totalizers (no reboot) */
	APP_CMD_ACTION_SECRET_KEY_SAVE, /* persist the new secret_key + reboot (#299, #322) */
	APP_CMD_ACTION_CLAIM_ACTIVE_SAVE, /* persist new claim_token + reboot, then re-open the
					   * claim window (#351/#415, ex-CLM_REARM_SAVE) */
	/* LoRaWAN GetConfig / GetParam answered with page 0 of N (#409 3d/3e): the
	 * transport streams the remaining pages via app_cmd_stream_next(). */
	APP_CMD_ACTION_PAGE_STREAM,
};

/* Plain-C device info snapshot (no protobuf dependency), filled by
 * app_cmd_get_info(). Single source of truth for both the GetInfo response and
 * the `ats device info` shell command. build_type: 0=main, 1=dev, 2=custom. */
struct app_cmd_info {
	uint8_t fw_major;
	uint8_t fw_minor;
	uint8_t fw_patch;
	uint8_t build_type; /* 0=main, 1=dev, 2=custom */
	bool debug;         /* debug build (CONFIG_FW_DEBUG) */
	uint32_t serial_number;
	uint32_t uptime_s;
	bool has_unix_time;      /* unix_time valid (RTC synced) */
	uint32_t unix_time;      /* UTC seconds since epoch */
	uint8_t claim_token[16]; /* 128-bit device claim token (#170); all-zero = uncommissioned */
	uint32_t battery_mv;     /* supply voltage in mV; 0 = measurement unavailable */
	uint32_t reset_cause;   /* hwinfo reset-cause bitmask of the last boot (#88); 0 = unknown */
	uint8_t radio_state;    /* radio link state, LoRaWAN or P2P (enum app_radio_state) */
	uint8_t dev_eui[8];     /* LoRaWAN DevEUI; all-zero = unset */
	uint32_t device_status; /* aggregated status (APP_DEVICE_STATUS_* bitmask) */
	bool has_fault;         /* the previous boot ended in a fatal error (#485 B2) */
	uint32_t fault_reason;  /* its Zephyr K_ERR_* reason */
	uint32_t fault_pc;      /* faulting PC, 0 = unknown */
	uint32_t fault_lr;      /* LR at the fault, 0 = unknown */
};

/* Cache the hwinfo reset-cause bitmask read once at boot (RESET_* flags from
 * <zephyr/drivers/hwinfo.h>). Reported back in GetInfo so a watchdog/brownout
 * reset is visible in the field (#88). */
void app_cmd_set_reset_cause(uint32_t cause);

/* The cached reset-cause bitmask (app_cmd_set_reset_cause()); 0 = unknown. */
uint32_t app_cmd_get_reset_cause(void);

/* Cache the fatal error that ended the previous boot (main.c fault record,
 * #485 B2). Reported in GetInfo fields 20-22 until the next reboot. */
void app_cmd_set_last_fault(uint32_t reason, uint32_t pc, uint32_t lr);

/* Fill `info` with the current device info: FW version, build type, serial,
 * uptime, and wall-clock time (has_unix_time=false when the RTC is unsynced or
 * the clock module is absent). Single source of truth for GetInfo + shell. */
void app_cmd_get_info(struct app_cmd_info *info);

/* Decode a serialized Command from `in`, dispatch it, encode the
 * resulting Response into `out`.
 *
 * Returns 0 on success with *out_len set to the encoded length. Returns a
 * negative errno only on encode failure (the caller's buffer is too small or
 * the protobuf library refused to serialize). A successful dispatch may still
 * produce an Error{...} response — that is not a function-level failure.
 *
 * On decode failure the function still returns 0 and encodes a
 * Response{ seq=0, error={ code=BAD_REQUEST } } into out.
 *
 * *action (if non-NULL) is set to a deferred action the caller must run after
 * transmitting the response (reboot/save/factory-reset). APP_CMD_ACTION_NONE
 * otherwise.
 */
int app_cmd_handle(enum app_cmd_transport transport, const uint8_t *in, size_t in_len, uint8_t *out,
		   size_t out_cap, size_t *out_len, enum app_cmd_action *action);

/* The replacement secret_key staged by a successful vendor_reset Command (#316,
 * carried over NFC mailbox channel 0x02, vendor-token) — call exactly once,
 * when handling the deferred APP_CMD_ACTION_VENDOR_RESET set by app_cmd_handle().
 * Returns a pointer to a static 16-byte buffer valid until the next vendor_reset.
 * vendor_reset zeroes secret_key, so this replacement is mandatory to keep the
 * encrypted channel usable (see app_settings_vendor_reset). */
const uint8_t *app_cmd_take_pending_vendor_secret_key(void);

/* True for an action that ends in a reboot (save, reset, reboot), so a caller
 * can finish what the operator must see first (NFC: the LED result). */
bool app_cmd_action_reboots(enum app_cmd_action action);

/* Run a deferred action returned by app_cmd_handle(). The one executor for
 * every transport (#460 F3): the caller decides only when, after its reply was
 * delivered. APP_CMD_ACTION_NONE and APP_CMD_ACTION_PAGE_STREAM do nothing. */
void app_cmd_run_action(enum app_cmd_action action);

/* Build an unsolicited device Info frame (Response{ seq=0, info=... }, the
 * same payload a GetInfo command returns) into `out`. Used to send an autonomous
 * GetInfo uplink on join. When the full Info does not fit `out_cap` it is paged
 * (#425): page 0 goes into `out` and *more is set; the remaining pages come from
 * app_cmd_stream_next(). Returns 0 with *out_len set, -EINVAL on a NULL argument,
 * -EMSGSIZE if not even one Info field fits, or -EBUSY if it needs pages while
 * another page stream runs. */
int app_cmd_build_info(uint8_t *out, size_t out_cap, size_t *out_len, bool *more);

/* Same as app_cmd_build_info(), but the Info (every page of it) carries `seq`:
 * the deferred answer to a LoRaWAN ClockSync command, so the host can pair it
 * with its request. app_cmd_build_info() is this with seq 0. */
int app_cmd_build_info_seq(uint32_t seq, uint8_t *out, size_t out_cap, size_t *out_len, bool *more);

/* Build an unsolicited Response{ seq, error{ code=BUDGET_TOO_SMALL } } (no
 * detail, 5-7 B) into `out` — for a LoRaWAN answer that stopped because the DR
 * budget dropped (e.g. a history replay mid-stream, #409). Returns 0, -EINVAL,
 * or -EMSGSIZE. */
int app_cmd_build_budget_error(uint32_t seq, uint8_t *out, size_t out_cap, size_t *out_len);

/* Device-driven paging over a radio (#425). An answer that needs more than one
 * page (GetConfig / GetParam, GetInfo, W1Scan, the autonomous Info and
 * settings-info) is sent as page 0 plus APP_CMD_ACTION_PAGE_STREAM (or `more`);
 * each call here then encodes the next page of that same answer (same seq, same
 * layout, Response.page_index/page_count) into `out`. Returns 0 with *out_len
 * set, -ENODATA when no stream is active or it has finished, or a negative
 * errno (the stream is dropped). One stream at a time: a one-frame answer
 * leaves a running stream alone, a second answer that needs pages is refused
 * with Error NOT_READY (F-HIL-6). */
int app_cmd_stream_next(uint8_t *out, size_t out_cap, size_t *out_len);

/* Drop a running page stream (e.g. on rejoin). */
void app_cmd_stream_cancel(void);

/* True while pages of an answer are still waiting to be sent. */
bool app_cmd_stream_active(void);

/* Build an unsolicited settings-info frame (Response{ seq=0, config_dump=... })
 * into `out`: a fixed selection of the key operating settings — application
 * interval_sample/interval_report/history_enable, the sensor cap_* capabilities
 * and (when 1-Wire is present) the detected per-slot w1_slot_type — so the
 * network learns the effective config on join without polling (#412). When it
 * does not fit `out_cap` it is paged (#425): page 0 into `out`, *more set, the
 * rest from app_cmd_stream_next(). Returns 0 with *out_len set, -EINVAL on a NULL
 * argument, -EMSGSIZE if not even one setting fits, or -EBUSY if it needs pages
 * while another page stream runs. */
int app_cmd_build_config_status(uint8_t *out, size_t out_cap, size_t *out_len, bool *more);

/* Staging buffer for one LoRaWAN history-replay frame (version byte + Response{
 * seq, history_frame } protobuf). Sized to exceed the largest EU868 payload (242 B
 * at DR4/5) so it holds a full frame at every LoRaWAN data rate and the transmit
 * limit history_frame_cap() = MIN(DR payload, this) is always the DR, never this
 * buffer (#89). Intentionally decoupled from Response.HistoryFrame.samples (440 B
 * for the NFC paged read, #260): the LoRaWAN replay is bounded by the DR (~14
 * records/frame at DR4/5), the NFC pull by its own larger per-tap budget. */
#define APP_CMD_HISTORY_FRAME_BUF_SIZE 256

/* Largest `samples_len` that app_cmd_build_history_frame() can encode into
 * `out_cap` bytes for these frame fields, clamped to the HistoryFrame.samples
 * capacity. Computes the exact protobuf envelope overhead (no fixed guess), so
 * a frame built with <= the returned length never overflows `out` and never
 * serializes to an oversized/empty uplink. Returns 0 when even one sample byte
 * will not fit. Pass worst-case (max-varint) field values to get a stable lower
 * bound across a whole replay. */
struct app_history_layout;
size_t app_cmd_history_sample_capacity(uint32_t seq, uint32_t frame_index, uint32_t frame_count,
				       uint32_t t0_unix, uint32_t first_ord, bool with_oldest_ord,
				       const struct app_history_layout *layout, uint32_t interval_s,
				       size_t out_cap);

/* Build one history-replay frame (Response{ seq, history_frame={...} }) into
 * `out`. `samples` holds values-only records (the shared `layout` + `interval_s`
 * describe their columns/timing, #430). Used by the app_radio_lrw replay state
 * machine to stream a ReqHistory window as N frames. Returns 0 with *out_len
 * set, -EINVAL on a NULL/oversized argument, or -EMSGSIZE if it won't encode.
 * `time_synced` reports whether `t0_unix` is absolute UTC (L-1/L-3). */
int app_cmd_build_history_frame(uint32_t seq, uint32_t frame_index, uint32_t frame_count,
				uint32_t t0_unix, uint32_t first_ord, const uint32_t *oldest_ord,
				const struct app_history_layout *layout, uint32_t interval_s,
				bool time_synced, const uint8_t *samples, size_t samples_len,
				uint8_t *out, size_t out_cap, size_t *out_len);

/* One alarm edge for app_cmd_build_alarm_report(). edge/type carry the
 * AlarmEvent_Edge/Type enum values (app_alarm fills these without including the
 * nanopb header). value is the reading × the channel's wire scale and is only
 * meaningful when has_value is true. */
struct app_cmd_alarm_event {
	uint8_t rule;    /* user rule index, or built-in section + type code (app_alarm_types.h) */
	uint8_t slot;    /* sensor slot: 0 = motherboard, 1..4 = s1..s4 (#430) */
	uint8_t channel; /* channel of the slot's sensor type */
	uint8_t edge;    /* AlarmEvent_Edge: 0=activate, 1=deactivate */
	uint8_t type;    /* AlarmEvent_Type (enum app_alarm_type) */
	uint8_t sensor_type; /* registry type id; sent for slots 1..4 only */
	bool has_value;      /* value present */
	bool boot;           /* latched built-in alarm found active right after boot (#601) */
	int32_t value;       /* reading × wire scale, digital 0/1, counter or detected type */
	uint32_t rel_s;      /* seconds since base_time */
	uint32_t seq;        /* event log: own seq (0 = previous + 1); fPort 3 ignores it */
};

/* Alarm log seq extras of an AlarmReport (fPort 3, #597). */
struct app_cmd_alarm_seq {
	uint32_t first_seq; /* seq of events[0] */
	uint32_t oldest;    /* oldest retained seq (replay only) */
	bool replay;        /* answer to req_events */
};

/* Build an alarm-detail batch (AlarmReport) for fPort 3 (#27) into `out`.
 * `events[0..n_events)` are encoded (capped to the message's 8-event array);
 * `total` is the true window count. A batch split over several reports numbers
 * them page_index 0..page_count-1 (#425; omitted when page_count <= 1). Returns
 * 0 with *out_len set, -EINVAL on a NULL argument, or -EMSGSIZE if it won't fit
 * `out_cap`. `time_synced` reports whether `base_time` is absolute UTC (L-3/L-4). */
int app_cmd_build_alarm_report(uint32_t base_time, uint32_t total, bool time_synced,
			       const struct app_cmd_alarm_event *events, size_t n_events,
			       uint32_t page_index, uint32_t page_count, uint8_t *out,
			       size_t out_cap, size_t *out_len);

/* app_cmd_build_alarm_report() plus the event log's seq fields (`sq` NULL =
 * none, as for fPort 3). */
int app_cmd_build_alarm_report_seq(uint32_t base_time, uint32_t total, bool time_synced,
				   const struct app_cmd_alarm_event *events, size_t n_events,
				   uint32_t page_index, uint32_t page_count,
				   const struct app_cmd_alarm_seq *sq, uint8_t *out, size_t out_cap,
				   size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* APP_CMD_H_ */
