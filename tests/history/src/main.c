/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host unit tests for app_history (RAM ring backend): capture/get, ring wrap
 * with eviction, clock-sync base fix-up, and export.
 */

#include "app_history.h"
#include "app_config.h"
#include "app_sensor.h"

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include <limits.h>
#include <math.h>
#include <string.h>

struct app_config g_app_config;
struct app_sensor_data g_app_sensor_data;
K_MUTEX_DEFINE(g_app_sensor_data_lock);

extern bool test_clock_has;
extern uint32_t test_clock_unix;

/* `present` bit of record column n. */
#define BIT16(n) ((uint32_t)(1u << (n)))

/* history_channels entry (#430) and the motherboard / machine-probe channels. */
#define E(slot, ch) ((uint8_t)((slot) << 5 | (ch)))
#define MB(NAME)    E(0, APP_SENSOR_CH_MOTHERBOARD_##NAME)

/* Columns of the default layout (temperature, humidity). */
#define COL_TEMP 0
#define COL_HUM  1

static void set_channels(const uint8_t *list, size_t n)
{
	memset(g_app_config.history_channels, APP_HISTORY_ENTRY_UNUSED,
	       sizeof(g_app_config.history_channels));
	memcpy(g_app_config.history_channels, list, n);
}

/* Motherboard channel value as app_sensor stores it (value + valid bit). */
static void mb_f(uint8_t ch, float v)
{
	app_sensor_put_f(APP_SENSOR_TYPE_MOTHERBOARD, g_app_sensor_data.mb.v,
			 &g_app_sensor_data.mb.valid, ch, v);
}

static void mb_u(uint8_t ch, uint32_t v)
{
	g_app_sensor_data.mb.v[ch].u = v;
	g_app_sensor_data.mb.valid |= BIT(ch);
}

/* Fresh start: temperature+humidity only (cap_sht on), other caps off, clock
 * unsynced. */
static void setup(void)
{
	memset(&g_app_config, 0, sizeof(g_app_config));
	g_app_config.cap_sht = true; /* #465: the yml default */
	g_app_config.history_enable = true;
	set_channels((const uint8_t[]){MB(TEMPERATURE), MB(HUMIDITY)}, 2);

	g_app_sensor_data = (struct app_sensor_data){0};
	test_clock_has = false;

	zassert_equal(app_history_init(), 0, "init failed");
	app_history_clear();
}

static void set_th(float t, float h)
{
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, t);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_HUMIDITY, h);
	k_mutex_unlock(&g_app_sensor_data_lock);
}

ZTEST(history, test_capture_and_get)
{
	setup();
	set_th(22.5f, 44.0f);
	app_history_capture();
	set_th(23.0f, 45.0f);
	app_history_capture();

	zassert_equal(app_history_count(), 2, "count %zu", app_history_count());

	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0, "get(0)");
	zassert_true(r.present & BIT16(COL_TEMP), "temp not present");
	zassert_true(r.present & BIT16(COL_HUM), "hum not present");
	zassert_within(r.value[COL_TEMP], 22.5, 0.01, "temp %g",
		       r.value[COL_TEMP]);
	zassert_within(r.value[COL_HUM], 44.0, 0.5, "hum %g",
		       r.value[COL_HUM]);

	zassert_equal(app_history_get(1, &r), 0, "get(1)");
	zassert_within(r.value[COL_TEMP], 23.0, 0.01, "temp1");

	zassert_equal(app_history_get(2, &r), -ENOENT, "get past end");
}

ZTEST(history, test_ring_wrap_evicts_oldest)
{
	setup();
	size_t cap = app_history_capacity();

	zassert_true(cap >= 4 && cap < 64, "unexpected capacity %zu", cap);

	/* Capture cap+3 records; temperature encodes the capture index. */
	size_t m = cap + 3;
	for (size_t i = 0; i < m; i++) {
		set_th((float)i, 50.0f);
		app_history_capture();
	}

	zassert_equal(app_history_count(), cap, "count should saturate at capacity");

	/* Oldest surviving record is index (m - cap). */
	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0, "get oldest");
	zassert_within(r.value[COL_TEMP], (double)(m - cap), 0.01,
		       "oldest temp %g (want %zu)", r.value[COL_TEMP], m - cap);

	zassert_equal(app_history_get(cap - 1, &r), 0, "get newest");
	zassert_within(r.value[COL_TEMP], (double)(m - 1), 0.01, "newest temp %g",
		       r.value[COL_TEMP]);
}

ZTEST(history, test_clock_sync_base_fixup)
{
	setup();
	/* Capture while unsynced (timestamps are uptime-relative). */
	set_th(20.0f, 40.0f);
	app_history_capture();
	app_history_capture();

	struct app_history_record r;
	app_history_get(0, &r);
	zassert_false(r.time_synced, "should be unsynced before clock sync");

	uint32_t unix_now = 1735689600; /* 2025-01-01 */
	app_history_on_clock_sync(unix_now);

	zassert_equal(app_history_get(0, &r), 0, "get after sync");
	zassert_true(r.time_synced, "records should be synced now");
	/* base ~= unix_now (uptime at capture is a few ms). */
	zassert_within((double)r.time_unix, (double)unix_now, 5.0, "time_unix %u", r.time_unix);
}

/* #267: history reconstructs each record's time as base + ordinal*interval_report
 * — a FIXED interval, independent of the actual capture wall-time. This is why the
 * report timer must stay a fixed cadence (the fleet-uplink jitter was moved onto
 * the uplink in app_radio_lrw): a jittered capture period would make the real sample
 * times drift from this fixed-interval reconstruction, biasing every timestamp.
 * Guard the invariant: consecutive records are exactly interval_report apart. */
ZTEST(history, test_fixed_interval_reconstruction)
{
	setup();
	g_app_config.interval_report = 60;
	for (int i = 0; i < 4; i++) {
		set_th(20.0f + (float)i, 40.0f);
		app_history_capture();
	}
	app_history_on_clock_sync(1735689600);

	struct app_history_record r0, r1, r2, r3;
	zassert_equal(app_history_get(0, &r0), 0, "get0");
	zassert_equal(app_history_get(1, &r1), 0, "get1");
	zassert_equal(app_history_get(2, &r2), 0, "get2");
	zassert_equal(app_history_get(3, &r3), 0, "get3");
	zassert_equal(r1.time_unix - r0.time_unix, 60, "rec 0->1 spacing %u",
		      r1.time_unix - r0.time_unix);
	zassert_equal(r2.time_unix - r1.time_unix, 60, "rec 1->2 spacing %u",
		      r2.time_unix - r1.time_unix);
	zassert_equal(r3.time_unix - r2.time_unix, 60, "rec 2->3 spacing %u",
		      r3.time_unix - r2.time_unix);
}

ZTEST(history, test_export)
{
	setup();
	for (int i = 0; i < 3; i++) {
		set_th(21.0f + i, 50.0f);
		app_history_capture();
	}

	uint8_t buf[128];
	uint32_t t0 = 0;
	uint16_t n = 0;
	size_t next = 0;
	size_t bytes =
		app_history_export_page(0, 0xFFFFFFFF, 0, buf, sizeof(buf), &t0, NULL, &n, &next);

	zassert_equal(n, 3, "n_written %u", n);
	zassert_equal(next, 3, "next_ord %zu", next);
	zassert_true(bytes > 0, "no bytes exported");

	/* count_frames mirrors the packing: 3 small records fit a single frame. */
	zassert_equal(app_history_count_frames(0, 0xFFFFFFFF, sizeof(buf)), 1, "frames");
}

/* #465: with cap_sht off the onboard temperature/humidity channels are not
 * available, so they drop out of the layout and are not stored (instead of
 * recording NaN). */
ZTEST(history, test_cap_sht_off_drops_onboard_channels)
{
	setup();
	g_app_config.cap_sht = false;
	zassert_equal(app_history_init(), 0, "re-init with cap_sht off");
	app_history_clear();

	zassert_false(app_history_entry_available(MB(TEMPERATURE)), "temp available");
	zassert_false(app_history_entry_available(MB(HUMIDITY)), "hum available");

	struct app_history_layout l;

	app_history_get_layout(&l);
	zassert_equal(l.count, 0, "onboard channels still recorded");
}

/* #430: a 1-Wire column is a channel of the slot's configured sensorN_type. A
 * dallas slot has no humidity channel, so `s3-humidity` is skipped; a slot that
 * holds another type than configured records nothing. */
ZTEST(history, test_per_slot_w1_channels)
{
	setup();
	g_app_config.cap_w1_sensors = true;
	g_app_config.sensor1_type = APP_SENSOR_TYPE_MACHINE_PROBE;
	g_app_config.sensor3_type = APP_SENSOR_TYPE_DALLAS;
	set_channels((const uint8_t[]){MB(TEMPERATURE), MB(HUMIDITY),
				       E(1, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE),
				       E(1, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY),
				       E(3, APP_SENSOR_CH_DALLAS_TEMPERATURE),
				       E(3, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY)},
		     6);
	zassert_equal(app_history_init(), 0, "re-init with cap_w1_sensors");
	app_history_clear();

	struct app_history_layout l;

	app_history_get_layout(&l);
	zassert_equal(l.count, 5, "dallas has no humidity: %u columns", l.count);
	zassert_true(l.has_w1);
	zassert_equal(l.w1_types[0], APP_SENSOR_TYPE_MACHINE_PROBE);
	zassert_equal(l.w1_types[2], APP_SENSOR_TYPE_DALLAS);
	zassert_equal(l.channels[4], E(3, APP_SENSOR_CH_DALLAS_TEMPERATURE));

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, 20.0f);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_HUMIDITY, 40.0f);
	struct app_sensor_w1 *s1 = &g_app_sensor_data.w1[0];
	struct app_sensor_w1 *s3 = &g_app_sensor_data.w1[2];

	app_sensor_w1_clear(s1, APP_SENSOR_TYPE_MACHINE_PROBE);
	s1->present = true;
	app_sensor_put_f(s1->type, s1->v, &s1->valid, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE,
			 24.5f);
	app_sensor_put_f(s1->type, s1->v, &s1->valid, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY, 55.0f);
	app_sensor_w1_clear(s3, APP_SENSOR_TYPE_DALLAS);
	s3->present = true;
	app_sensor_put_f(s3->type, s3->v, &s3->valid, APP_SENSOR_CH_DALLAS_TEMPERATURE, 30.0f);
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_history_capture();

	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0, "get");
	zassert_equal(r.present, 0x1f, "present 0x%x", r.present);
	zassert_within(r.value[2], 24.5, 0.01, "s1-temp %g", r.value[2]);
	zassert_within(r.value[3], 55.0, 0.5, "s1-hum %g", r.value[3]);
	zassert_within(r.value[4], 30.0, 0.01, "s3-temp %g", r.value[4]);

	/* Slot 3 now reports a machine probe (re-typed bus, not yet re-taught). */
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	s3->type = APP_SENSOR_TYPE_MACHINE_PROBE;
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_history_capture();
	zassert_equal(app_history_get(1, &r), 0, "get1");
	zassert_false(r.present & BIT16(4), "type mismatch must be absent");

	/* Teaching the slot as machine-probe changes the layout: buffer restarts. */
	g_app_config.sensor3_type = APP_SENSOR_TYPE_MACHINE_PROBE;
	app_history_capture();
	zassert_equal(app_history_count(), 1, "layout change restarts the buffer");
	app_history_get_layout(&l);
	zassert_equal(l.count, 6, "machine-probe has humidity: %u", l.count);
}

/* #311 + #430: pressure/illuminance/orientation/accel channels — same
 * fixed-width present/absent pattern, gated on their own caps. A momentary
 * channel (accel-motion) records whether its counter moved since the previous
 * record; the first record has no base. */
ZTEST(history, test_pressure_illuminance_orientation_accel_channels)
{
	setup();
	g_app_config.cap_barometer = true;
	g_app_config.cap_light_sensor = true;
	g_app_config.cap_accelerometer = true;
	set_channels((const uint8_t[]){MB(TEMPERATURE), MB(HUMIDITY), MB(PRESSURE),
				       MB(ILLUMINANCE), MB(ACCEL_ORIENTATION), MB(ACCEL_COUNT),
				       MB(ACCEL_MOTION)},
		     7);
	zassert_equal(app_history_init(), 0, "re-init with new caps");
	app_history_clear();

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_PRESSURE, 1013.2f); /* hPa */
	mb_f(APP_SENSOR_CH_MOTHERBOARD_ILLUMINANCE, 450.0f);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_ACCEL_ORIENTATION, 3.0f);
	mb_u(APP_SENSOR_CH_MOTHERBOARD_ACCEL_COUNT, 7);
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_history_capture();

	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0, "get");
	zassert_true(r.present & BIT16(2), "pressure present");
	zassert_within(r.value[2], 1013.2, 0.1, "pressure %g", r.value[2]);
	zassert_true(r.present & BIT16(3), "illuminance present");
	zassert_within(r.value[3], 450.0, 2.0, "illuminance %g", r.value[3]);
	zassert_true(r.present & BIT16(4), "orientation present");
	zassert_within(r.value[4], 3.0, 0.01, "orientation %g", r.value[4]);
	zassert_true(r.present & BIT16(5), "accel-count present");
	zassert_within(r.value[5], 7.0, 0.01, "accel-count %g", r.value[5]);
	zassert_false(r.present & BIT16(6), "accel-motion: no base on the first record");

	/* Absent sentinels: NaN pressure/illuminance/orientation (the channel
	 * default when the capability is off); the counter moved → motion = 1. */
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_PRESSURE, NAN);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_ILLUMINANCE, NAN);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_ACCEL_ORIENTATION, NAN);
	mb_u(APP_SENSOR_CH_MOTHERBOARD_ACCEL_COUNT, 9);
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_history_capture();

	zassert_equal(app_history_get(1, &r), 0, "get1");
	zassert_false(r.present & BIT16(2), "pressure absent (NaN sentinel)");
	zassert_false(r.present & BIT16(3), "illuminance absent (NaN sentinel)");
	zassert_false(r.present & BIT16(4), "orientation absent (NaN sentinel)");
	zassert_true(r.present & BIT16(6), "accel-motion present");
	zassert_within(r.value[6], 1.0, 0.01, "accel-motion %g", r.value[6]);

	app_history_capture(); /* counter unchanged → no motion */
	zassert_equal(app_history_get(2, &r), 0, "get2");
	zassert_within(r.value[6], 0.0, 0.01, "accel-motion %g", r.value[6]);

	/* #485 S8: a counters reset drops the counter below its base; the pulses
	 * it holds now came in this interval, so motion = 1, not 0. */
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	mb_u(APP_SENSOR_CH_MOTHERBOARD_ACCEL_COUNT, 2);
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_history_capture();
	zassert_equal(app_history_get(3, &r), 0, "get3");
	zassert_within(r.value[6], 1.0, 0.01, "accel-motion after reset %g", r.value[6]);
}

/* #430: any registry channel is recordable — states as u8, a negative altitude
 * as i16 — and the shell names round-trip. */
ZTEST(history, test_any_channel_recordable)
{
	setup();
	g_app_config.cap_barometer = true;
	g_app_config.cap_hall_left = true;
	set_channels((const uint8_t[]){MB(HALL_LEFT_STATE), MB(ALTITUDE), MB(BATTERY_VOLTAGE)},
		     3);
	zassert_equal(app_history_init(), 0);
	app_history_clear();

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_STATE, 1.0f);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_ALTITUDE, -123.4f);
	mb_f(APP_SENSOR_CH_MOTHERBOARD_BATTERY_VOLTAGE, 3.012f);
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_history_capture();

	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0);
	zassert_equal(r.present, 0x7);
	zassert_within(r.value[0], 1.0, 0.01);
	zassert_within(r.value[1], -123.0, 0.01, "altitude %g", r.value[1]);
	zassert_within(r.value[2], 3.012, 0.001, "battery %g", r.value[2]);

	char name[32];
	uint8_t e;

	zassert_equal(app_history_entry_name(MB(ALTITUDE), name, sizeof(name)), 0);
	zassert_str_equal(name, "altitude");
	zassert_equal(app_history_entry_by_name("altitude", &e), 0);
	zassert_equal(e, MB(ALTITUDE));
	g_app_config.sensor2_type = APP_SENSOR_TYPE_DALLAS;
	zassert_equal(app_history_entry_name(E(2, 0), name, sizeof(name)), 0);
	zassert_str_equal(name, "s2-temperature");
	zassert_equal(app_history_entry_by_name("s2-temperature", &e), 0);
	zassert_equal(e, E(2, 0));
	zassert_equal(app_history_entry_by_name("s4-temperature", &e), -EINVAL, "untyped slot");
	zassert_equal(app_history_entry_by_name("nope", &e), -EINVAL);
}

/* #430: a new selection that changes the layout clears the buffer; the same
 * selection keeps it. */
ZTEST(history, test_set_channels)
{
	setup();
	set_th(20.0f, 40.0f);
	app_history_capture();
	zassert_equal(app_history_count(), 1);

	app_history_set_channels((const uint8_t[]){MB(TEMPERATURE), MB(HUMIDITY)}, 2);
	zassert_equal(app_history_count(), 1, "same layout keeps the buffer");

	app_history_set_channels((const uint8_t[]){MB(HUMIDITY)}, 1);
	zassert_equal(app_history_count(), 0, "new layout clears the buffer");

	uint8_t list[APP_HISTORY_MAX_CH];

	app_history_get_channels(list);
	zassert_equal(list[0], MB(HUMIDITY));
	zassert_equal(list[1], APP_HISTORY_ENTRY_UNUSED);

	app_history_capture();
	struct app_history_record r;

	zassert_equal(app_history_get(0, &r), 0);
	zassert_within(r.value[0], 40.0, 0.5, "humidity is column 0 now");
}

/* Temperature of the i-th record in an absolute-cursor export buffer (3 B
 * temp+hum records: int16 LE x100 + uint8 x2). */
static double rec_temp(const uint8_t *buf, int i)
{
	return (int16_t)sys_get_le16(&buf[i * 3]) / 100.0;
}

/* C (#126 follow-up): capture keeps running while a replay streams the ring.
 * The replay cursor is an absolute ordinal, so records evicted underneath it do
 * not shift it (no repeated / skipped record), a cursor that falls out of the
 * ring resumes at the oldest record still stored, and the replay ends at its
 * start snapshot even though newer records keep arriving. */
ZTEST(history, test_capture_during_replay_absolute_cursor)
{
	setup();
	g_app_config.interval_report = 60;
	size_t cap = app_history_capacity(); /* 64 B / 3 B = 21 */

	for (size_t i = 0; i < cap; i++) {
		set_th((float)i, 50.0f);
		app_history_capture();
	}

	uint32_t first, end;
	app_history_span(&first, &end);
	zassert_equal(end - first, cap, "span %u..%u", first, end);

	app_history_set_replay_active(true);

	uint8_t buf[64];
	uint32_t t0, t0_first, next;
	uint16_t n;

	/* Frame 1: records 0..4. */
	zassert_equal(app_history_export_abs(0, UINT32_MAX, first, end, buf, 15, &t0_first, NULL,
					     &n, &next, NULL),
		      15);
	zassert_equal(n, 5);
	zassert_within(rec_temp(buf, 0), 0.0, 0.01);
	zassert_equal(next, first + 5);

	/* Three captures during the replay: not skipped, and they evict records 0..2
	 * (already sent). */
	for (int i = 0; i < 3; i++) {
		set_th(100.0f + (float)i, 50.0f);
		app_history_capture();
	}
	zassert_equal(app_history_count(), cap, "captures must not be skipped");
	struct app_history_record r;
	zassert_equal(app_history_get(cap - 1, &r), 0);
	zassert_within(r.value[COL_TEMP], 102.0, 0.01, "newest %g",
		       r.value[COL_TEMP]);

	/* Frame 2 continues exactly after record 4 despite the eviction. */
	uint32_t cur = next;

	zassert_equal(
		app_history_export_abs(0, UINT32_MAX, cur, end, buf, 15, &t0, NULL, &n, &next, NULL), 15);
	zassert_equal(n, 5);
	zassert_within(rec_temp(buf, 0), 5.0, 0.01, "frame 2 starts at %g", rec_temp(buf, 0));
	zassert_equal(t0, t0_first + 5 * 60, "t0 %u", t0);

	/* Ten more captures evict records 3..12 — past the cursor (10). */
	for (int i = 0; i < 10; i++) {
		app_history_capture();
	}
	cur = next;
	zassert_equal(
		app_history_export_abs(0, UINT32_MAX, cur, end, buf, 15, &t0, NULL, &n, &next, NULL), 15);
	zassert_within(rec_temp(buf, 0), 13.0, 0.01, "fell out: resume at the oldest, got %g",
		       rec_temp(buf, 0));
	zassert_equal(t0, t0_first + 13 * 60, "t0 %u", t0);

	/* Drain: the replay stops at its start snapshot (record 20), the 13 records
	 * captured meanwhile are left for the next replay. */
	uint32_t sent = n;

	while (next < end) {
		cur = next;
		(void)app_history_export_abs(0, UINT32_MAX, cur, end, buf, 15, &t0, NULL, &n,
					     &next, NULL);
		zassert_true(n > 0, "stalled at %u", cur);
		sent += n;
	}
	zassert_equal(next, end);
	zassert_within(rec_temp(buf, n - 1), 20.0, 0.01, "last sent %g", rec_temp(buf, n - 1));
	zassert_equal(sent, 8, "records 13..20 in the last frames, got %u", sent);

	app_history_set_replay_active(false);
}

/* A logical reset (clear / layout / interval change) during a replay: the stale
 * cursor and end lie before the new oldest record, so the replay just ends
 * instead of streaming new-layout records under the old frame header. */
ZTEST(history, test_reset_during_replay_ends_it)
{
	setup();
	g_app_config.interval_report = 60;
	for (int i = 0; i < 6; i++) {
		app_history_capture();
	}
	uint32_t first, end;

	app_history_span(&first, &end);
	app_history_set_replay_active(true);
	app_history_clear();
	for (int i = 0; i < 4; i++) {
		app_history_capture();
	}

	uint8_t buf[64];
	uint32_t t0, next;
	uint16_t n;

	zassert_equal(app_history_export_abs(0, UINT32_MAX, first, end, buf, sizeof(buf), &t0, NULL,
					     &n, &next, NULL),
		      0);
	zassert_equal(n, 0);
	zassert_true(next >= end, "stale replay must be exhausted (next %u end %u)", next, end);
	app_history_set_replay_active(false);
}

/* ---- RAM segment table (slot discontinuities) --------------------------- */

#define T0 1750000000u

static uint16_t frames_all(void)
{
	return app_history_count_frames(0, UINT32_MAX, 64);
}

/* A 6 min halt on the RTC-slot cadence: the RAM ring opens a second segment,
 * the post-halt records keep their true times (T2). */
ZTEST(history, test_ram_missed_slots_split)
{
	setup();
	g_app_config.interval_report = 60;
	for (int i = 0; i < 5; i++) {
		app_history_capture_at(T0 + i * 60, true);
	}
	uint32_t t = T0 + 4 * 60 + 7 * 60; /* six slots missed */

	for (int i = 0; i < 3; i++) {
		app_history_capture_at(t + i * 60, true);
	}
	zassert_equal(app_history_count(), 8);
	zassert_equal(frames_all(), 2, "two segments -> two frames");

	struct app_history_record r;
	zassert_equal(app_history_get(4, &r), 0);
	zassert_equal(r.time_unix, T0 + 4 * 60);
	zassert_equal(app_history_get(5, &r), 0);
	zassert_equal(r.time_unix, t, "post-halt %u want %u", r.time_unix, t);

	uint8_t buf[64];
	uint32_t t0;
	uint16_t n;
	size_t next;

	(void)app_history_export_page(0, UINT32_MAX, 0, buf, sizeof(buf), &t0, NULL, &n, &next);
	zassert_equal(n, 5);
	zassert_equal(t0, T0);
	(void)app_history_export_page(0, UINT32_MAX, next, buf, sizeof(buf), &t0, NULL, &n, &next);
	zassert_equal(n, 3);
	zassert_equal(t0, t);
}

/* Five discontinuities for a 4-entry table: the oldest segment is dropped with
 * its records (T4). */
ZTEST(history, test_ram_segment_table_overflow)
{
	setup();
	g_app_config.interval_report = 60;
	for (int seg = 0; seg < 5; seg++) {
		uint32_t base = T0 + seg * 3600;

		app_history_capture_at(base, true);
		app_history_capture_at(base + 60, true);
	}
	zassert_equal(app_history_count(), 8, "oldest segment dropped");
	zassert_equal(frames_all(), 4);

	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0);
	zassert_equal(r.time_unix, T0 + 3600, "oldest kept %u", r.time_unix);
	zassert_equal(app_history_get(7, &r), 0);
	zassert_equal(r.time_unix, T0 + 4 * 3600 + 60);
}

/* Wrapping the ring evicts the oldest segment record by record; once empty it
 * leaves the table and the times of the rest are unchanged. */
ZTEST(history, test_ram_eviction_retires_segment)
{
	setup();
	g_app_config.interval_report = 60;
	size_t cap = app_history_capacity();

	app_history_capture_at(T0, true);
	app_history_capture_at(T0 + 60, true);
	uint32_t t = T0 + 7200;

	for (size_t i = 0; i < cap; i++) {
		app_history_capture_at(t + i * 60, true);
	}
	zassert_equal(app_history_count(), cap);
	zassert_equal(frames_all(), 1 + (cap * 3 - 1) / 64, "old segment gone");

	struct app_history_record r;
	zassert_equal(app_history_get(0, &r), 0);
	zassert_equal(r.time_unix, t);
	zassert_equal(app_history_get(cap - 1, &r), 0);
	zassert_equal(r.time_unix, t + (cap - 1) * 60);
}

/* Before the RTC is set the segments run on uptime; the clock sync re-bases
 * every one of them. */
ZTEST(history, test_ram_clock_sync_rebases_segments)
{
	setup();
	g_app_config.interval_report = 60;
	app_history_capture_at(100, false);
	app_history_capture_at(160, false);
	app_history_capture_at(1000, false); /* stall on uptime -> second segment */
	zassert_equal(frames_all(), 2);

	uint32_t up = (uint32_t)(k_uptime_get() / 1000);

	app_history_on_clock_sync(T0 + up);

	struct app_history_record r;
	zassert_equal(app_history_get(1, &r), 0);
	zassert_true(r.time_synced);
	zassert_equal(r.time_unix, T0 + 160);
	zassert_equal(app_history_get(2, &r), 0);
	zassert_true(r.time_synced);
	zassert_equal(r.time_unix, T0 + 1000);
}

/* E (H-4): the frame that packs the window's last record already reports the
 * scan exhausted (next >= end / next_ord == count), so the replay ends without
 * an extra empty frame and no "stop at frame N/N" warning; frame_count from
 * count_frames() matches. A cap below one record still reports records left
 * (the genuine budget-error case). */
ZTEST(history, test_export_ends_at_window_end)
{
	setup();
	g_app_config.interval_report = 60;
	for (int i = 0; i < 10; i++) {
		set_th((float)i, 50.0f);
		app_history_capture_at(T0 + i * 60, true);
	}
	test_clock_has = true; /* synced device: the window applies */
	test_clock_unix = T0 + 600;

	uint32_t from = T0 + 120, to = T0 + 300; /* records 2..5 */
	uint32_t first, end;
	uint8_t buf[64];
	uint32_t t0, next;
	uint16_t n;

	app_history_span(&first, &end);
	zassert_equal(app_history_count_frames(from, to, 6), 2);

	zassert_equal(app_history_export_abs(from, to, first, end, buf, 6, &t0, NULL, &n, &next, NULL),
		      6);
	zassert_equal(n, 2);
	zassert_equal(t0, T0 + 120);
	zassert_equal(next, first + 4);

	zassert_equal(app_history_export_abs(from, to, next, end, buf, 6, &t0, NULL, &n, &next, NULL), 6);
	zassert_equal(n, 2);
	zassert_equal(t0, T0 + 240);
	zassert_true(next >= end, "window exhausted with records 6..9 left (next %u end %u)", next,
		     end);

	/* Same for the NFC paging cursor: next_ord == count -> has_more=false. */
	size_t nord;

	(void)app_history_export_page(from, to, 4, buf, 6, &t0, NULL, &n, &nord);
	zassert_equal(n, 2);
	zassert_equal(nord, app_history_count(), "next_ord %zu", nord);

	/* Open window at the ring end (ord == count). */
	(void)app_history_export_page(0, UINT32_MAX, 8, buf, 6, &t0, NULL, &n, &nord);
	zassert_equal(n, 2);
	zassert_equal(nord, 10);

	/* A frame too small for one record: nothing packed, records remain. */
	zassert_equal(app_history_export_abs(from, to, first, end, buf, 2, &t0, NULL, &n, &next, NULL),
		      0);
	zassert_equal(n, 0);
	zassert_equal(next, first + 2, "budget case must leave the cursor on a record");

	/* The window starts inside the ring: the first frame skips to it. */
	zassert_equal(app_history_export_abs(T0 + 530, UINT32_MAX, first, end, buf, 64, &t0, NULL,
					     &n, &next, NULL),
		      3);
	zassert_equal(t0, T0 + 540);
	zassert_true(next >= end);
	test_clock_has = false;
}

/* #554: every periodic capture hands the report the record's ordinal once; a
 * forced report (no capture) and an off-cadence capture get none. */
ZTEST(history, test_take_seq_once_per_capture)
{
	setup();
	g_app_config.interval_report = 60;

	uint32_t ord, ord2, first, end;

	zassert_false(app_history_take_seq(&ord, true), "nothing captured yet");

	set_th(20.0f, 50.0f);
	app_history_capture_at(T0, true);
	app_history_span(&first, &end);
	zassert_true(app_history_take_seq(&ord, false), "peek");
	zassert_equal(ord, end - 1, "newest record");
	zassert_true(app_history_take_seq(&ord2, true), "take");
	zassert_equal(ord2, ord);
	zassert_false(app_history_take_seq(&ord, true), "taken once");

	app_history_capture_at(T0 + 60, true);
	zassert_true(app_history_take_seq(&ord2, true));
	zassert_equal(ord2, ord + 1, "consecutive records count by one");

	app_history_capture(); /* shell capture: not a report */
	zassert_false(app_history_take_seq(&ord, true));

	app_history_set_enabled(false);
	app_history_capture_at(T0 + 180, true);
	zassert_false(app_history_take_seq(&ord, true), "history off: no seq");
	app_history_set_enabled(true);
}

/* #554: req_history seq_from resolves to the newest record with those low 7
 * bits, across the 127 -> 0 wrap. */
ZTEST(history, test_seq_range)
{
	setup();
	g_app_config.interval_report = 60;

	size_t cap = app_history_capacity();
	uint32_t n_rec = MIN(cap, 200);

	for (uint32_t i = 0; i < n_rec; i++) {
		set_th((float)i, 50.0f);
		app_history_capture_at(T0 + i * 60, true);
	}

	uint32_t first, end, s, e;

	app_history_span(&first, &end);
	uint32_t newest = end - 1;

	/* The newest record by its own seq. */
	zassert_ok(app_history_seq_range(newest & 0x7F, 1, &s, &e));
	zassert_equal(s, newest);
	zassert_equal(e, end);

	/* Two records back, three wanted: clamped to the newest. */
	zassert_ok(app_history_seq_range((newest - 2) & 0x7F, 3, &s, &e));
	zassert_equal(s, newest - 2);
	zassert_equal(e, end);
	zassert_ok(app_history_seq_range((newest - 2) & 0x7F, 10, &s, &e));
	zassert_equal(e, end, "count clamped to the newest record");

	/* The seq right after the newest one names the record 127 back. */
	int ret = app_history_seq_range((newest + 1) & 0x7F, 1, &s, &e);

	if (end - first >= 128) {
		zassert_ok(ret);
		zassert_equal(s, newest - 127);
	} else {
		zassert_equal(ret, -ENODATA, "older than the stored span");
	}

	zassert_equal(app_history_seq_range(128, 1, &s, &e), -EINVAL);
	zassert_equal(app_history_seq_range(0, 0, &s, &e), -EINVAL);
	zassert_equal(app_history_seq_range(0, 129, &s, &e), -EINVAL);

	app_history_clear();
	zassert_equal(app_history_seq_range(0, 1, &s, &e), -ENODATA, "empty");
}

/* #554: the first packed record's ordinal is reported for HistoryFrame.first_ord. */
ZTEST(history, test_export_abs_first_ord)
{
	setup();
	g_app_config.interval_report = 60;
	for (int i = 0; i < 6; i++) {
		set_th((float)i, 50.0f);
		app_history_capture_at(T0 + i * 60, true);
	}

	uint32_t first, end, t0, next, fo = 0;
	uint8_t buf[64];
	uint16_t n;

	app_history_span(&first, &end);
	zassert_equal(app_history_export_abs(0, UINT32_MAX, first + 2, first + 4, buf, sizeof(buf),
					     &t0, NULL, &n, &next, &fo),
		      6);
	zassert_equal(n, 2);
	zassert_equal(fo, first + 2);
	zassert_within(rec_temp(buf, 0), 2.0, 0.01);
	zassert_equal(app_history_count_frames_abs(0, UINT32_MAX, first + 2, first + 4, 64), 1);
	zassert_equal(app_history_count_frames_abs(0, UINT32_MAX, end, end + 5, 64), 0);
}

ZTEST_SUITE(history, NULL, NULL, NULL, NULL, NULL);

/* #552: settle/flush are harmless on the RAM ring (nothing to remount or
 * commit) and keep the buffer appendable. */
ZTEST(history, test_ram_settle_flush_noop)
{
	setup();
	app_history_capture();
	app_history_settle();
	app_history_flush();
	zassert_equal(app_history_count(), 1);
	app_history_capture();
	zassert_equal(app_history_count(), 2);
}
