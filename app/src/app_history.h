/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_HISTORY_H_
#define APP_HISTORY_H_

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Recordable channels (#430): any channel of app_sensor_types.yaml. The
 * selection is config.history_channels, up to APP_HISTORY_MAX_CH entries
 * `slot << 5 | ch` in record order (slot 0 = motherboard, 1..4 = 1-Wire
 * sensorN of its configured sensorN_type), APP_HISTORY_ENTRY_UNUSED = none. */
#define APP_HISTORY_MAX_CH       24
#define APP_HISTORY_ENTRY_UNUSED 0xFF

/* A decoded record handed to the shell. `value[i]` is column i of the layout
 * (app_history_get_layout()) and valid only when `present` has bit i set;
 * counters are whole numbers, other values are in physical units. `time_unix`
 * is absolute UTC when `time_synced`, otherwise it is uptime seconds of the
 * boot that recorded the record (no wall-clock yet). */
struct app_history_record {
	uint32_t time_unix;
	bool time_synced;
	uint32_t present;
	double value[APP_HISTORY_MAX_CH];
};

/* The columns stored records hold, for a HistoryFrame: `channels` = the
 * recorded entries in record order, `w1_types` = the sensorN_type of slots 1..4
 * the 1-Wire columns were recorded with (meaningful when `has_w1`). */
struct app_history_layout {
	uint8_t count;
	uint8_t channels[APP_HISTORY_MAX_CH];
	uint8_t w1_types[4];
	bool has_w1;
};

/* Initialize the history subsystem: mount the flash backend (or the RAM ring),
 * seed enable + channel selection from g_app_config, and rebuild buffer state.
 * Returns 0 on success or a negative errno. */
int app_history_init(void);

/* #552 H-1: re-mount the ring once the boot layout is final (call after
 * app_sensor_init(), which may still type 1-Wire slots), so stored records are
 * visible before the first capture. No-op once this boot has captured. */
void app_history_settle(void);

/* #552 H-3: commit staged bytes before a planned reboot (see LOG_WRN_REBOOTING). */
void app_history_flush(void);

/* Capture one record from the current g_app_sensor_data on the report cadence:
 * `slot` is the record's report slot (app_report's grid, see app_slot.h) in the
 * clock domain `synced` says (unix when the RTC is set, else uptime seconds).
 * A slot that continues the newest segment's grid (within half an interval) is
 * appended to it; otherwise — missed slots (halt, stall, dropped record), an RTC
 * step, a new boot — the record opens a new segment stamped `slot` (flash: the
 * head page is closed early; RAM ring: a new entry of its 4-segment table, the
 * oldest segment and its records dropped when full), so a gap in the data never
 * shifts later times.
 * No-op when history is disabled. Keeps capturing while a replay streams
 * records back (the replay cursor is absolute, see app_history_export_abs()). */
void app_history_capture_at(uint32_t slot, bool synced);

/* Capture one record off the cadence (`history capture` shell / tests): it is
 * stamped as the next slot of this boot's grid (or the clock now when there is
 * none), without a discontinuity check. */
void app_history_capture(void);

/* Tell history that a LoRaWAN replay is streaming records back (#126). app_radio_lrw
 * sets it true at replay start and false at finish. Capture goes on; only the
 * flash backend holds off its page rollover (a ~20 ms erase that would stall
 * the replay's RX windows) — a record that needs the next page meanwhile is
 * dropped. */
void app_history_set_replay_active(bool active);

/* The RTC was set to `unix_now`: re-base the segments recorded on this boot's
 * uptime (before the RTC was set) to unix time, so their records gain absolute
 * timestamps. Segments of an earlier boot that never saw the clock stay
 * unsynced. Idempotent. */
void app_history_on_clock_sync(uint32_t unix_now);

/* Work queue for deferred history flash maintenance (the clock-sync fix-up
 * double word, flash backend): app_report registers its own queue, the same
 * context the captures (and their flash writes) run in. NULL = none; the next
 * capture then writes pending fix-ups. */
struct k_work_q;
void app_history_set_work_queue(struct k_work_q *queue);

/* Number of records currently stored (0..capacity). */
size_t app_history_count(void);

/* Capacity in records for the current channel selection. */
size_t app_history_capacity(void);

/* Erase all stored records and reset the base time. */
void app_history_clear(void);

/* Decode the record at ordinal `idx` (0 = oldest). Returns 0 on success,
 * -ENOENT when idx >= count. */
int app_history_get(size_t idx, struct app_history_record *out);

/* True if the history backend is ready. Flash backend: the partition mounted OK
 * (false = mount failed, history degraded, #88 style). RAM backend: always true. */
bool app_history_is_ready(void);
void app_history_set_enabled(bool enable);

/* Current record layout (see struct app_history_layout). */
void app_history_get_layout(struct app_history_layout *out);

/* Channel selection (config.history_channels format, `n` <= APP_HISTORY_MAX_CH
 * bytes, the rest unused). A selection that changes the layout clears the
 * buffer. Entries that cannot be recorded now (unknown channel, untyped slot,
 * capability off) are skipped until they can. Does not touch the config. */
void app_history_set_channels(const uint8_t *list, size_t n);
void app_history_get_channels(uint8_t list[APP_HISTORY_MAX_CH]);

/* interval_report (s) the buffer is currently recorded at; records are periodic
 * so a wire frame carries this once and per-record time = t0 + ord*interval. */
uint32_t app_history_get_interval(void);

/* Pack one HistoryFrame's worth of stored records into `buf` (NFC paged read,
 * ReqHistoryPage), starting at ordinal `start_ord` (0 = oldest), oldest-first, as
 * many whole records as fit in `cap`. Each record is the raw stored bytes (values
 * only, fixed size = the sample size, sentinels mark absent values); the shared
 * column layout + interval travel in the frame header, not per record.
 *
 * Record times are periodic within a segment (a flash page, stamped from the
 * clock when it was opened), and a frame never crosses a segment boundary, so
 * time(j) = t0 + j * interval holds for every frame. Records in [from_unix,
 * to_unix] only; records whose segment was stamped before the RTC was set
 * (unsynced) are returned only for an open window (0..UINT32_MAX) or while the
 * device has no wall clock. Returns bytes written; *t0_out = first packed
 * record's time, *synced_out = true when that time is unix (time_synced of the
 * frame; false = uptime, L-1/L-3), *n_written = records packed, *next_ord = next
 * ordinal to pass for the following page: the next record inside the window, or
 * app_history_count() when none is left (the page that reaches the window end
 * already says so). Output pointers may be NULL. */
size_t app_history_export_page(uint32_t from_unix, uint32_t to_unix, size_t start_ord, uint8_t *buf,
			       size_t cap, uint32_t *t0_out, bool *synced_out, uint16_t *n_written,
			       size_t *next_ord);

/* Absolute-ordinal span [*first_abs, *end_abs) of the stored records. An
 * absolute ordinal names one record for as long as it is stored: appends don't
 * move it, eviction only raises first_abs, and a logical reset (clear / layout /
 * interval change) starts past every earlier end_abs. Either pointer may be
 * NULL. */
void app_history_span(uint32_t *first_abs, uint32_t *end_abs);

/* app_history_export_page() on absolute ordinals, for the LoRaWAN replay:
 * packs records from `start_abs` (clamped up to the oldest stored record when it
 * was evicted meanwhile) up to `end_abs` (exclusive, clamped to the newest).
 * *next_abs = cursor for the following frame (the next record inside the
 * window); the scan is exhausted once it is >= `end_abs`, which the frame that
 * packs the window's last record already returns. *first_abs (may be NULL) =
 * absolute ordinal of the first packed record (#554 HistoryFrame.first_ord). */
size_t app_history_export_abs(uint32_t from_unix, uint32_t to_unix, uint32_t start_abs,
			      uint32_t end_abs, uint8_t *buf, size_t cap, uint32_t *t0_out,
			      bool *synced_out, uint16_t *n_written, uint32_t *next_abs,
			      uint32_t *first_abs);

/* Number of frames the [from_unix, to_unix] window needs at `cap` bytes/frame
 * (whole records per frame, one frame never spans two segments). Mirrors
 * export_page's packing so the replay can announce frame_count up front. */
uint16_t app_history_count_frames(uint32_t from_unix, uint32_t to_unix, size_t cap);

/* As app_history_count_frames(), limited to absolute ordinals [start_abs,
 * end_abs) (#554 replay by sequence). */
uint16_t app_history_count_frames_abs(uint32_t from_unix, uint32_t to_unix, uint32_t start_abs,
				      uint32_t end_abs, size_t cap);

/* #554 record sequence: Telemetry.record_seq = low bits of a record's absolute
 * ordinal. */
#define APP_HISTORY_SEQ_MASK 0x7Fu

/* Absolute ordinal of the record the last periodic capture stored, for the
 * report's telemetry. False when that capture stored none (history off, record
 * dropped) or it was taken already. `consume` = take it (the real report),
 * false = peek (a debug compose). */
bool app_history_take_seq(uint32_t *ord, bool consume);

/* Resolve a req_history sequence selection: [*start_abs, *end_abs) = `count`
 * records from the newest stored record whose low 7 bits are `seq_from`,
 * clamped to the newest record. -EINVAL on a bad seq / count (1..128),
 * -ENODATA when no stored record matches. */
int app_history_seq_range(uint32_t seq_from, uint32_t count, uint32_t *start_abs,
			  uint32_t *end_abs);

/* Entry names for the shell: "temperature" (motherboard), "s1-temperature"
 * (channel of 1-Wire slot 1's configured type). entry_name returns -ENOENT (and
 * writes "?<hex>") for an unknown channel; entry_by_name -EINVAL. */
int app_history_entry_name(uint8_t entry, char *buf, size_t cap);
int app_history_entry_by_name(const char *name, uint8_t *entry);

/* True if the entry can be recorded now (known channel, typed slot,
 * capability on). */
bool app_history_entry_available(uint8_t entry);

#ifdef __cplusplus
}
#endif

#endif /* APP_HISTORY_H_ */
