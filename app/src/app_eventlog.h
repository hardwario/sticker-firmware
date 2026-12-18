/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_EVENTLOG_H_
#define APP_EVENTLOG_H_

#include "app_cmd.h"

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Port of the alarm log batches and replays (AlarmReport, version-prefixed):
 * the alarm port of both radios. */
#define APP_EVENTLOG_PORT 3

/* Alarm log (#597): every alarm edge gets a seq and is stored in a ring
 * (log_split % of history_partition, at least 2 pages, kept after upload for
 * req_events; log_split 0 = two RAM pages, lost on a reboot) and sent as an
 * alarm batch after alarm_send_count new edges or alarm_send_interval seconds
 * after the first of them, whichever comes first (NO_DATA and
 * SENSOR_MISMATCH at once). Both radios. */

/* Record one alarm edge that happened at uptime `at_ms` (0 = now); rel_s is
 * ignored, the log stamps its own time. Any thread. */
void app_eventlog_add(const struct app_cmd_alarm_event *ev, int64_t at_ms);

/* Mount the ring (log_split % of history_partition, RAM with 0). A log_split
 * that changes the page count erases the whole partition first, so call it
 * before app_history_init(). */
int app_eventlog_init(void);

/* History_partition pages given to the event log by log_split. */
uint16_t app_eventlog_flash_pages(void);

/* Clock synced: this boot's events stamped on uptime become unix time. */
void app_eventlog_on_clock_sync(uint32_t unix_now);

/* Upload the pending events now (shell / tests). Any thread. */
void app_eventlog_flush(void);

/* Look at the triggers now: an alarm slot was freed or the announce released
 * data frames (app_alarm_flush_held()). Any thread. */
void app_eventlog_kick(void);

/* A batch is streaming or due (the post-command drain waits for it). */
bool app_eventlog_flush_pending(void);

/* req_events: re-send the retained events with time in [from_unix, to_unix]
 * as fPort-3 replay pages (a batch already streaming finishes first).
 * -ENODATA when the log is not ready. Any thread. */
/* N-5: the next request (one call) replays past the bulk reserve (#569). */
void app_eventlog_request_priority(bool priority);

int app_eventlog_request(uint32_t from_unix, uint32_t to_unix);

/* req_events by seq: `n_pairs` (seq_from, count) ranges (max 8), or `n` single
 * seqs (absolute, max 20). A selection with no retained event is answered by
 * an empty replay page carrying oldest_seq. -EINVAL on a bad count. */
int app_eventlog_request_ranges(const uint32_t *pairs, size_t n_pairs);
int app_eventlog_request_seqs(const uint32_t *seqs, size_t n);

/* One NFC page of the event log (app_eventlog_export()). */
struct app_eventlog_page {
	uint32_t base_time; /* events' rel_s are from here */
	uint32_t first_seq; /* seq of the first event (or next_seq when none) */
	uint32_t oldest;    /* oldest retained seq */
	uint32_t next_seq;  /* cursor for the next page */
	bool synced;        /* base_time is unix */
	bool more;          /* events at/after next_seq remain */
};

/* The radio dropped a queued alarm log page (over the DR budget, or abandoned
 * after its retries): re-send its events once as a replay. Safe from any
 * thread. */
void app_eventlog_frame_dropped(const uint8_t *buf, size_t len);

/* Copy up to `max` retained events with seq >= start_seq (time in [from, to]
 * when synced) into `ev` for a client-driven read (NFC). Events carry rel_s
 * from page->base_time and their own seq where the +1 run breaks. A page never
 * mixes synced and unsynced times. Returns the count or -ENODATA. */
int app_eventlog_export(uint32_t start_seq, uint32_t from_unix, uint32_t to_unix,
			struct app_cmd_alarm_event *ev, size_t max, struct app_eventlog_page *page);

/* Events waiting for upload, and events dropped by a ring overflow since boot. */
uint32_t app_eventlog_pending(void);
uint32_t app_eventlog_lost(void);

/* Seq of the newest edge taken (dropped ones too), 0 before the first. A
 * receiver that has not seen it misses the tail of the log (#551 EL-9). */
uint32_t app_eventlog_last_seq(void);

/* True when the alarm log is mounted and takes edges. */
bool app_eventlog_active(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_EVENTLOG_H_ */
