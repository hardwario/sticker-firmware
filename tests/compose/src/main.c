/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host unit tests for app_compose (telemetry composition): capability gating,
 * per-group flags, budget fit and lossless multi-frame split.
 */

#include "app_compose.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_sensor.h"
#include "app_hall.h"
#include "app_input.h"
#include "app_radio.h"
#include "app_w1_slots.h"

#include <limits.h>

#include <pb_decode.h>
#include <pb_encode.h>
#include "src/app_config.pb.h"

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

#include <limits.h>
#include <math.h>
#include <string.h>

/* Seeded globals the module under test reads. */
struct app_config g_app_config;
struct app_sensor_data g_app_sensor_data;
K_MUTEX_DEFINE(g_app_sensor_data_lock);

/* Stub-controlled state (defined in stubs.c). */
extern uint8_t test_budget;
extern enum app_radio_kind test_radio_kind;
extern uint32_t test_alarm_flags;
extern bool test_evlog_active;
extern uint32_t test_evlog_seq;
extern uint32_t test_evlog_lost;
extern struct app_hall_data test_hall;
extern struct app_input_data test_input;
extern enum app_w1_slot_type test_w1_types[APP_W1_SLOT_COUNT];
extern enum app_w1_slot_state test_w1_states[APP_W1_SLOT_COUNT];

#define SYSTEM_FLAG_BOOT 0x1

static void set_clean(void)
{
	memset(&g_app_config, 0, sizeof(g_app_config));
	g_app_config.cap_sht = true; /* #465: the yml default */
	memset(&test_hall, 0, sizeof(test_hall));
	memset(&test_input, 0, sizeof(test_input));
	memset(test_w1_types, 0, sizeof(test_w1_types));   /* all slots empty */
	memset(test_w1_states, 0, sizeof(test_w1_states)); /* = OK */
	test_budget = 200;
	test_radio_kind = APP_RADIO_LORAWAN;
	test_alarm_flags = 0;

	g_app_sensor_data = (struct app_sensor_data){0};
	APP_SENSOR_MB_F(&g_app_sensor_data, ACCEL_ORIENTATION) = NAN; /* absent */
	/* Analog scalars: NaN = absent. */
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = NAN;
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = NAN;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = NAN;
	APP_SENSOR_MB_F(&g_app_sensor_data, ILLUMINANCE) = NAN;
	APP_SENSOR_MB_F(&g_app_sensor_data, ALTITUDE) = NAN;
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = NAN;
	for (int s = 0; s < APP_W1_SLOT_COUNT; s++) {
		app_sensor_w1_clear(&g_app_sensor_data.w1[s], APP_SENSOR_TYPE_NONE);
	}
}

/* Bind 1-Wire slot `slot` (0-based) to `type` (expected and read) with no values. */
static void w1_bind(int slot, uint8_t type)
{
	test_w1_types[slot] = (enum app_w1_slot_type)type;
	app_sensor_w1_clear(&g_app_sensor_data.w1[slot], type);
	g_app_sensor_data.w1[slot].present = true;
}

/* Store a reading on channel `ch` of slot `slot` through the registry. */
static void w1_put(int slot, uint8_t ch, float v)
{
	struct app_sensor_w1 *w = &g_app_sensor_data.w1[slot];

	app_sensor_put_f(w->type, w->v, &w->valid, ch, v);
}

static Telemetry decode(const uint8_t *buf, size_t len)
{
	Telemetry t = Telemetry_init_zero;

	/* buf[0] is the APP_PROTO_VERSION prefix (#55); decode the protobuf after it. */
	zassert_true(len >= 1, "missing version byte");
	zassert_equal(buf[0], APP_PROTO_VERSION, "bad version 0x%02x", buf[0]);
	pb_istream_t is = pb_istream_from_buffer(buf + 1, len - 1);

	zassert_true(pb_decode(&is, Telemetry_fields, &t), "pb_decode failed");
	return t;
}

/* Drive one full report to completion; return the frames and their count.
 * `oversized_ok` allows frames over the budget (a single unit sent alone). */
static void run_report_ex(Telemetry *frames, size_t max, size_t *n, bool oversized_ok)
{
	uint8_t buf[256];
	bool more = true;
	*n = 0;

	while (more) {
		size_t len = 0;
		int ret = app_compose(buf, sizeof(buf), &len, &more);

		zassert_equal(ret, 0, "app_compose ret %d", ret);
		zassert_true(oversized_ok || len <= test_budget, "frame %zuB > budget %uB", len,
			     test_budget);
		if (len == 0) {
			break; /* nothing-to-report case */
		}
		zassert_true(*n < max, "too many frames");
		frames[(*n)++] = decode(buf, len);
	}
}

static void run_report(Telemetry *frames, size_t max, size_t *n)
{
	run_report_ex(frames, max, n, false);
}

/* #425: every frame of a multi-frame report is numbered 0..n-1 of n; a
 * single-frame report carries no page fields. */
static void assert_pages(const Telemetry *fr, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		zassert_equal(fr[i].page_count, n > 1 ? n : 0, "frame %zu page_count %u", i,
			      fr[i].page_count);
		zassert_equal(fr[i].page_index, n > 1 ? i : 0, "frame %zu page_index %u", i,
			      fr[i].page_index);
	}
}

/* Collect the channels of slot `slot` (1-based) over all frames: the reading
 * must come exactly once, every channel once, in ascending order. */
static uint32_t merge_slot(const Telemetry *fr, size_t n, uint32_t slot, int32_t *values)
{
	uint32_t seen = 0;
	int last = -1;

	for (size_t i = 0; i < n; i++) {
		for (pb_size_t j = 0; j < fr[i].w1_sensors_count; j++) {
			const SensorReading *r = &fr[i].w1_sensors[j];
			pb_size_t k = 0;

			if (r->slot != slot) {
				continue;
			}
			for (int ch = 0; ch < 32; ch++) {
				if (!(r->valid & BIT(ch))) {
					continue;
				}
				zassert_false(seen & BIT(ch), "channel %d sent twice", ch);
				zassert_true(ch > last, "channel %d out of order", ch);
				seen |= BIT(ch);
				last = ch;
				values[ch] = r->value[k++];
			}
			zassert_equal(k, r->value_count, "valid bits vs values");
		}
	}
	return seen;
}

/* NOTE: tests run in source order. test_debug_probe_before_first_uplink_preserves_boot_flag
 * must come before test_boot_internal (it deliberately drains a report via
 * app_compose_ex() first, simulating a bench tech running `ats radio compose`
 * before the real first post-boot uplink); test_boot_internal must then still
 * see the one-shot boot flag on the real app_compose() path. */

ZTEST(compose, test_debug_probe_before_first_uplink_preserves_boot_flag)
{
	uint8_t buf[256];
	bool more = true;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.5f;

	/* Mirrors `ats radio compose` (app_ats.c): drains a full report via
	 * app_compose_ex(), the same entry point the debug shell command uses. */
	while (more) {
		size_t len = 0;
		int ret = app_compose_ex(buf, sizeof(buf), &len, &more, test_budget);
		zassert_equal(ret, 0, "app_compose_ex ret %d", ret);
		if (len == 0) {
			break;
		}
	}
}

ZTEST(compose, test_boot_internal)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.5f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 50.0f;

	run_report(fr, 8, &n);

	zassert_equal(n, 1, "expected one frame, got %zu", n);
	zassert_true(fr[0].has_temperature, "temperature missing");
	zassert_equal(fr[0].temperature, 2350, "temp scaled wrong: %d", fr[0].temperature);
	zassert_true(fr[0].has_humidity, "humidity missing");
	zassert_equal(fr[0].humidity, 100, "hum scaled wrong: %u", fr[0].humidity);
	/* #80: the system group is always present; an absent (NaN) voltage is
	 * sent as a 0 sentinel rather than omitted. */
	zassert_true(fr[0].has_voltage, "system voltage must always be present");
	zassert_equal(fr[0].voltage, 0, "absent voltage -> 0 sentinel, got %u", fr[0].voltage);
	zassert_true(fr[0].has_system_flags, "boot system_flags missing");
	zassert_equal(fr[0].system_flags, SYSTEM_FLAG_BOOT, "boot flag wrong");

	/* #553 R-7: no frame of that report left (dropped): the next one still
	 * carries the boot flag; once a frame went, the flag is consumed. */
	run_report(fr, 8, &n);
	zassert_equal(fr[0].system_flags, SYSTEM_FLAG_BOOT, "boot flag lost with a dropped report");
	app_compose_note_sent();
	run_report(fr, 8, &n);
	zassert_equal(fr[0].system_flags, 0, "boot flag not consumed by a sent frame");
}

extern bool test_seq_valid;
extern uint32_t test_seq_ord;

/* #554: the report carries the low 7 bits of its history record's ordinal in
 * the first (system) frame, once; a report without a fresh record sends none. */
ZTEST(compose, test_record_seq)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.5f;
	test_seq_valid = true;
	test_seq_ord = 0x1234; /* low 7 bits 0x34 */
	run_report(fr, 8, &n);
	zassert_true(n >= 1);
	zassert_true(fr[0].has_record_seq, "record_seq missing");
	zassert_equal(fr[0].record_seq, 0x34, "record_seq %u", fr[0].record_seq);
	zassert_false(test_seq_valid, "the report takes the seq");

	/* A forced report with no new record: no seq. */
	run_report(fr, 8, &n);
	zassert_false(fr[0].has_record_seq, "no fresh record, no seq");
}

ZTEST(compose, test_capability_gating)
{
	Telemetry fr[8];
	size_t n;

	/* barometer capability OFF -> pressure dropped even with valid data */
	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 10000.0f; /* hPa */
	g_app_config.cap_barometer = false;
	run_report(fr, 8, &n);
	for (size_t i = 0; i < n; i++) {
		zassert_false(fr[i].has_pressure, "pressure leaked with cap off");
	}

	/* barometer capability ON -> pressure present, scaled to hPa x10 (#92).
	 * The pressure channel is hPa (#430), so 10000 hPa -> 100000. */
	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 10000.0f; /* hPa */
	g_app_config.cap_barometer = true;
	run_report(fr, 8, &n);
	bool seen = false;
	for (size_t i = 0; i < n; i++) {
		if (fr[i].has_pressure) {
			seen = true;
			zassert_equal(fr[i].pressure, 100000, "pressure scale");
		}
	}
	zassert_true(seen, "pressure missing with cap on");
}

/* An enabled but absent/failed scalar sensor (NaN) is sent as the NA sentinel
 * (decoded to null), so "enabled, no sample" differs from "capability off"
 * (field absent). Reverts #483's omission. */
ZTEST(compose, test_na_sentinel_absent_analog)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = NAN;
	APP_SENSOR_MB_F(&g_app_sensor_data, ALTITUDE) = NAN;
	g_app_config.cap_sht = true;
	g_app_config.cap_barometer = true;
	g_app_config.cap_light_sensor = true;
	g_app_config.cap_accelerometer = true;
	run_report(fr, 8, &n);

	bool t = false, h = false, p = false, a = false, l = false, o = false;

	for (size_t i = 0; i < n; i++) {
		if (fr[i].has_temperature) {
			t = true;
			zassert_equal(fr[i].temperature, INT32_MIN, "temperature %d",
				      fr[i].temperature);
		}
		if (fr[i].has_humidity) {
			h = true;
			zassert_equal(fr[i].humidity, UINT32_MAX, "humidity %u", fr[i].humidity);
		}
		if (fr[i].has_pressure) {
			p = true;
			zassert_equal(fr[i].pressure, UINT32_MAX, "pressure %u", fr[i].pressure);
		}
		if (fr[i].has_altitude) {
			a = true;
			zassert_equal(fr[i].altitude, INT32_MIN, "altitude %d", fr[i].altitude);
		}
		if (fr[i].has_illuminance) {
			l = true;
			zassert_equal(fr[i].illuminance, UINT32_MAX, "illuminance %u",
				      fr[i].illuminance);
		}
		if (fr[i].has_orientation) {
			o = true;
			zassert_equal(fr[i].orientation, UINT32_MAX, "orientation %u",
				      fr[i].orientation);
		}
	}
	zassert_true(t && h && p && a && l && o, "NA field missing: t%d h%d p%d a%d l%d o%d", t, h,
		     p, a, l, o);
}

/* #465: cap_sht off drops the onboard temperature/humidity from the wire, even
 * with a valid reading; the system group still goes out. */
ZTEST(compose, test_cap_sht_gating)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.5f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 50.0f;
	g_app_config.cap_sht = false;
	run_report(fr, 8, &n);

	zassert_equal(n, 1, "expected one frame, got %zu", n);
	zassert_true(fr[0].has_voltage, "system group must stay");
	zassert_false(fr[0].has_temperature, "temperature leaked with cap_sht off");
	zassert_false(fr[0].has_humidity, "humidity leaked with cap_sht off");
}

/* Store a motherboard channel reading through the registry (range + valid bit). */
static void mb_put(uint8_t ch, float v)
{
	struct app_sensor_mb *mb = &g_app_sensor_data.mb;

	app_sensor_put_f(APP_SENSOR_TYPE_MOTHERBOARD, mb->v, &mb->valid, ch, v);
}

/* #396: input A/B analog voltage — cap-gated, mV on the wire (registry wire
 * scale, rounded), the NA sentinel without a valid sample. The test name must
 * sort after test_boot_internal (ztest runs a suite alphabetically). */
ZTEST(compose, test_input_analog_voltage)
{
	Telemetry fr[8];
	size_t n;

	/* cap off -> dropped even with a valid reading */
	set_clean();
	mb_put(APP_SENSOR_CH_MOTHERBOARD_INPUT_A_VOLTAGE, 1.65f);
	run_report(fr, 8, &n);
	for (size_t i = 0; i < n; i++) {
		zassert_false(fr[i].has_input_a_voltage, "input_a_voltage leaked with cap off");
	}

	/* cap on -> mV; 4.113 V must not truncate to 4112 */
	set_clean();
	g_app_config.cap_gpio_mode = APP_CONFIG_GPIO_MODE_INPUTS;
	g_app_config.cap_gpio_input_a = APP_CONFIG_GPIO_INPUT_ANALOG;
	g_app_config.cap_gpio_input_b = APP_CONFIG_GPIO_INPUT_ANALOG;
	mb_put(APP_SENSOR_CH_MOTHERBOARD_INPUT_A_VOLTAGE, 4.113f);
	mb_put(APP_SENSOR_CH_MOTHERBOARD_INPUT_B_VOLTAGE, 24.0f);
	run_report(fr, 8, &n);
	bool seen_a = false, seen_b = false;
	for (size_t i = 0; i < n; i++) {
		if (fr[i].has_input_a_voltage) {
			seen_a = true;
			zassert_equal(fr[i].input_a_voltage, 4113, "input_a_voltage %u",
				      fr[i].input_a_voltage);
		}
		if (fr[i].has_input_b_voltage) {
			seen_b = true;
			zassert_equal(fr[i].input_b_voltage, 24000, "input_b_voltage %u",
				      fr[i].input_b_voltage);
		}
	}
	zassert_true(seen_a, "input_a_voltage missing with cap on");
	zassert_true(seen_b, "input_b_voltage missing with cap on");

	/* cap on: NaN -> NA sentinel, over range -> saturated */
	set_clean();
	g_app_config.cap_gpio_mode = APP_CONFIG_GPIO_MODE_INPUTS;
	g_app_config.cap_gpio_input_a = APP_CONFIG_GPIO_INPUT_ANALOG;
	g_app_config.cap_gpio_input_b = APP_CONFIG_GPIO_INPUT_ANALOG;
	mb_put(APP_SENSOR_CH_MOTHERBOARD_INPUT_A_VOLTAGE, NAN);
	mb_put(APP_SENSOR_CH_MOTHERBOARD_INPUT_B_VOLTAGE, 100.0f);
	run_report(fr, 8, &n);
	zassert_equal(n, 1, "expected one frame, got %zu", n);
	zassert_true(fr[0].has_input_a_voltage && fr[0].input_a_voltage == UINT32_MAX,
		     "absent input_a_voltage must be the NA sentinel");
	/* Analog inputs saturate (#553): over range reports full scale, not NA. */
	zassert_true(fr[0].has_input_b_voltage && fr[0].input_b_voltage == 30000,
		     "over-range input_b_voltage must saturate at 30 V");
}

ZTEST(compose, test_counter_flags)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	g_app_config.cap_hall_left = true;
	test_hall.left_count = 7;
	test_hall.left_is_active = true;
	run_report(fr, 8, &n);

	bool seen = false;
	for (size_t i = 0; i < n; i++) {
		if (fr[i].has_hall_left_count) {
			seen = true;
			zassert_equal(fr[i].hall_left_count, 7, "hall count");
			zassert_true(fr[i].has_hall_left_flags, "flags missing");
			/* notify bits 0/1 retired (dynamic-alarms); ACTIVE(bit2) = 0x4 */
			zassert_equal(fr[i].hall_left_flags, 0x4, "flags %u",
				      fr[i].hall_left_flags);
		}
	}
	zassert_true(seen, "hall_left missing");
}

ZTEST(compose, test_multiframe_split)
{
	Telemetry fr[16];
	size_t n;

	set_clean();
	/* Enable several independent groups with data. */
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 20.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 40.0f;
	g_app_config.cap_barometer = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 9900.0f; /* hPa */
	g_app_config.cap_light_sensor = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, ILLUMINANCE) = 300.0f;
	g_app_config.cap_w1_sensors = true;
	w1_bind(0, APP_SENSOR_TYPE_DALLAS);
	w1_put(0, APP_SENSOR_CH_DALLAS_TEMPERATURE, 11.0f);
	g_app_config.cap_hall_left = true;
	test_hall.left_count = 42;

	/* Small budget forces several frames, but must still hold the largest
	 * single unit alone (a dallas SensorReading 13 B + 6 B page fields + the
	 * version byte); smaller would trip the oversized-unit stall-guard rather
	 * than test the split. */
	test_budget = 20;
	run_report(fr, 16, &n);

	zassert_true(n > 1, "expected a multi-frame split, got %zu", n);

	/* Lossless + disjoint: each field/reading appears in exactly one frame. */
	int temp = 0, hum = 0, press = 0, illum = 0, w1 = 0, hall = 0;
	for (size_t i = 0; i < n; i++) {
		temp += fr[i].has_temperature;
		hum += fr[i].has_humidity;
		press += fr[i].has_pressure;
		illum += fr[i].has_illuminance;
		w1 += fr[i].w1_sensors_count; /* one slot reading total */
		hall += fr[i].has_hall_left_count;
	}
	zassert_equal(temp, 1, "temperature not exactly once (%d)", temp);
	zassert_equal(hum, 1, "humidity not exactly once");
	zassert_equal(press, 1, "pressure not exactly once");
	zassert_equal(illum, 1, "illuminance not exactly once");
	zassert_equal(w1, 1, "w1 reading not exactly once (%d)", w1);
	zassert_equal(hall, 1, "hall_left not exactly once");
	assert_pages(fr, n);
}

static void fill_machine_probe(int slot)
{
	w1_bind(slot, APP_SENSOR_TYPE_MACHINE_PROBE);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE, 23.65f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY, 54.0f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE_AUX, 22.5f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_ILLUMINANCE, 27.0f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_MAGNETIC_FIELD, 0.062f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_TILT, 1.0f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_X, 0.38f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Y, -9.35f);
	w1_put(slot, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Z, -0.54f);
}

/* A machine-probe reading bigger than an empty page is never split and never
 * sent over the budget (the MAC would reject it): it is skipped (#503), the
 * other content goes out on numbered pages within the budget. */
ZTEST(compose, test_w1_reading_bigger_than_page_skipped)
{
	Telemetry fr[16];
	size_t n;
	int32_t v[32];

	set_clean();
	g_app_config.cap_w1_sensors = true;
	fill_machine_probe(1);
	w1_bind(3, APP_SENSOR_TYPE_DALLAS);
	w1_put(3, APP_SENSOR_CH_DALLAS_TEMPERATURE, 21.5f);
	test_budget = 24;

	run_report(fr, 16, &n);

	assert_pages(fr, n);
	zassert_equal(merge_slot(fr, n, 2, v), 0, "an unfittable probe must be skipped");
	zassert_equal(merge_slot(fr, n, 4, v), BIT(0), "dallas channel");
	zassert_equal(v[0], 2150);
}

/* A reading that fits one page is never split, even when it does not fit
 * beside the groups of the first page: it moves to the next page whole. */
ZTEST(compose, test_w1_reading_moves_whole_when_it_fits_a_page)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 20.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 40.0f;
	g_app_config.cap_barometer = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 990.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, ALTITUDE) = 250.0f;
	g_app_config.cap_light_sensor = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, ILLUMINANCE) = 300.0f;
	g_app_config.cap_w1_sensors = true;
	fill_machine_probe(0);
	test_budget = 40;

	run_report(fr, 8, &n);

	zassert_equal(n, 2, "expected two pages, got %zu", n);
	assert_pages(fr, n);
	zassert_equal(fr[0].w1_sensors_count, 0, "probe packed beside the groups");
	zassert_equal(fr[1].w1_sensors_count, 1);
	zassert_equal(fr[1].w1_sensors[0].valid, 0x1FF);
}

/* 11 B tier (US915 DR0 / AU915 DR2): the reading does not fit even an empty
 * page, so it is skipped (#503) instead of being handed to the MAC over the
 * budget; the report still ends and no frame exceeds the budget. */
ZTEST(compose, test_w1_at_11_byte_tier)
{
	Telemetry fr[24];
	size_t n;
	int32_t v[32];

	set_clean();
	g_app_config.cap_sht = false;
	g_app_config.cap_w1_sensors = true;
	fill_machine_probe(0);
	test_budget = 11;
	test_radio_kind = APP_RADIO_P2P; /* LoRaWAN uses compact frames below 20 B */

	run_report(fr, 24, &n);

	assert_pages(fr, n);
	zassert_true(n >= 1, "the system group must still go out");
	zassert_true(fr[0].has_system_flags, "system_flags missing");
	zassert_equal(merge_slot(fr, n, 1, v), 0, "an unfittable reading must be skipped");
}

/* #503 defect 3: two NA sentinels (6 B each) in the internal group exceed the
 * 10 B protobuf room of the 11 B tier. No frame may go over the budget, and
 * the system group (battery + alarm bits) leads the first page. */
ZTEST(compose, test_na_sentinels_at_11_byte_tier)
{
	Telemetry fr[8];
	size_t n;

	set_clean(); /* cap_sht on, temperature + humidity NaN */
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.0f;
	test_alarm_flags = 0x03;
	test_budget = 11;
	test_radio_kind = APP_RADIO_P2P; /* LoRaWAN uses compact frames below 20 B */

	run_report(fr, 8, &n);

	assert_pages(fr, n);
	zassert_true(n >= 1, "no frame");
	zassert_true(fr[0].has_system_flags, "system_flags must lead the report");
	zassert_equal(fr[0].system_flags >> 1, 0x03, "alarm bits lost");
	test_alarm_flags = 0;
}

/* #503: a group bigger than the room left on a page is sent field by field
 * instead of being dropped; every value arrives exactly once, numbered pages,
 * none over the budget. */
ZTEST(compose, test_group_split_at_11_byte_tier)
{
	Telemetry fr[12];
	size_t n;
	bool t = false, h = false, p = false, a = false;

	set_clean();
	g_app_config.cap_barometer = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.5f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 50.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 1013.2f;
	APP_SENSOR_MB_F(&g_app_sensor_data, ALTITUDE) = 250.0f;
	test_budget = 11;
	test_radio_kind = APP_RADIO_P2P; /* LoRaWAN uses compact frames below 20 B */

	run_report(fr, 12, &n);

	assert_pages(fr, n);
	zassert_true(n >= 4, "expected the groups split over pages, got %zu", n);
	zassert_true(fr[0].has_system_flags, "system group not on the first page");
	for (size_t i = 0; i < n; i++) {
		zassert_false(t && fr[i].has_temperature, "temperature sent twice");
		zassert_false(h && fr[i].has_humidity, "humidity sent twice");
		zassert_false(p && fr[i].has_pressure, "pressure sent twice");
		zassert_false(a && fr[i].has_altitude, "altitude sent twice");
		t |= fr[i].has_temperature;
		h |= fr[i].has_humidity;
		p |= fr[i].has_pressure;
		a |= fr[i].has_altitude;
		if (fr[i].has_temperature) {
			zassert_equal(fr[i].temperature, 2350);
		}
		if (fr[i].has_pressure) {
			zassert_equal(fr[i].pressure, 10132);
		}
	}
	zassert_true(t && h && p && a, "a field was lost: t%d h%d p%d a%d", t, h, p, a);
}

ZTEST(compose, test_machine_probe_cluster)
{
	Telemetry fr[4];
	size_t n;

	set_clean();
	g_app_config.cap_w1_sensors = true;
	w1_bind(0, APP_SENSOR_TYPE_MACHINE_PROBE);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE, 23.65f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY, 54.0f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE_AUX, 22.5f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_ILLUMINANCE, 27.0f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_MAGNETIC_FIELD, 0.062f); /* mT */
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_TILT, 1.0f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_X, 0.38f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Y, -9.35f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Z, -0.54f);

	run_report(fr, 4, &n);

	/* One SensorReading carrying every channel, in one frame (ample budget):
	 * valid mask of all nine channels, values in ascending ch at wire scale. */
	zassert_equal(n, 1, "expected one frame, got %zu", n);
	zassert_equal(fr[0].w1_sensors_count, 1, "expected one w1 reading");
	const SensorReading *sr = &fr[0].w1_sensors[0];
	static const int32_t want[] = {2365, 108, 2250, 27, 62, 1, 38, -935, -54};

	zassert_equal(sr->slot, 1, "slot (1-based: internal slot 0 -> wire 1)");
	zassert_equal(sr->type, APP_SENSOR_TYPE_MACHINE_PROBE, "type");
	zassert_equal(sr->valid, 0x1FF, "valid 0x%x", sr->valid);
	zassert_equal(sr->value_count, ARRAY_SIZE(want), "value_count %u", sr->value_count);
	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		zassert_equal(sr->value[i], want[i], "value[%zu] %d", i, sr->value[i]);
	}
}

/* A partial mask: channels without a value (sub-sensor not responding, out of
 * range) have their bit clear and no entry, the rest stay in ch order. */
ZTEST(compose, test_machine_probe_partial_mask)
{
	Telemetry fr[4];
	size_t n;

	set_clean();
	g_app_config.cap_w1_sensors = true;
	w1_bind(0, APP_SENSOR_TYPE_MACHINE_PROBE);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE, -5.25f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY, 150.0f); /* out of range */
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_TILT, 0.0f);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Z, 9.81f);

	run_report(fr, 4, &n);

	const SensorReading *sr = &fr[0].w1_sensors[0];

	zassert_equal(sr->valid, BIT(0) | BIT(5) | BIT(8), "valid 0x%x", sr->valid);
	zassert_equal(sr->value_count, 3);
	zassert_equal(sr->value[0], -525);
	zassert_equal(sr->value[1], 0);
	zassert_equal(sr->value[2], 981);
}

ZTEST(compose, test_dallas_temperature_only)
{
	Telemetry fr[4];
	size_t n;

	set_clean();
	g_app_config.cap_w1_sensors = true;
	w1_bind(0, APP_SENSOR_TYPE_DALLAS);
	w1_put(0, APP_SENSOR_CH_DALLAS_TEMPERATURE, 21.5f);

	run_report(fr, 4, &n);

	zassert_equal(fr[0].w1_sensors_count, 1, "expected one w1 reading");
	const SensorReading *sr = &fr[0].w1_sensors[0];

	zassert_equal(sr->type, APP_SENSOR_TYPE_DALLAS);
	zassert_equal(sr->valid, BIT(0));
	zassert_equal(sr->value_count, 1);
	zassert_equal(sr->value[0], 2150);
}

/* A slot in mismatch (or with its probe absent) is still sent, with type = the
 * expected type and valid = 0, so the decoder emits null. The stale readings in
 * g_app_sensor_data must not leak into it. */
ZTEST(compose, test_mismatch_and_absent_slots_send_type_only)
{
	Telemetry fr[4];
	size_t n;

	set_clean();
	g_app_config.cap_w1_sensors = true;
	w1_bind(0, APP_SENSOR_TYPE_MACHINE_PROBE);
	w1_put(0, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE, 21.5f);
	test_w1_states[0] = APP_W1_SLOT_STATE_MISMATCH;
	w1_bind(2, APP_SENSOR_TYPE_DALLAS);
	w1_put(2, APP_SENSOR_CH_DALLAS_TEMPERATURE, 19.0f);
	test_w1_states[2] = APP_W1_SLOT_STATE_ABSENT;

	run_report(fr, 4, &n);

	zassert_equal(fr[0].w1_sensors_count, 2, "expected two w1 readings");
	const SensorReading *a = &fr[0].w1_sensors[0];
	const SensorReading *b = &fr[0].w1_sensors[1];

	zassert_equal(a->slot, 1);
	zassert_equal(a->type, 3, "expected type = machine-probe registry id");
	zassert_true(a->valid == 0 && a->value_count == 0, "mismatched slot carries values");
	zassert_equal(b->slot, 3);
	zassert_equal(b->type, 2, "expected type = dallas registry id");
	zassert_true(b->valid == 0 && b->value_count == 0, "absent slot carries values");
}

/* Byte cost of the encoded readings incl. the 3 B field-27 tag + length (plan
 * D2 table): a mismatched slot 7 B, dallas 13 B, a full machine-probe <= 30 B.
 * A reading does not fit the 11 B tier (US915 DR0 / AU915 DR2) with the
 * version byte; the composer then skips it (#503). */
ZTEST(compose, test_sensor_reading_size)
{
	SensorReading sr = SensorReading_init_zero;
	size_t sz;

	sr.slot = 1;
	sr.type = APP_SENSOR_TYPE_MACHINE_PROBE;
	zassert_true(pb_get_encoded_size(&sz, SensorReading_fields, &sr));
	zassert_equal(sz + 3, 7, "mismatch %zu B", sz + 3);

	sr.type = APP_SENSOR_TYPE_DALLAS;
	sr.valid = 1;
	sr.value[sr.value_count++] = 2345;
	zassert_true(pb_get_encoded_size(&sz, SensorReading_fields, &sr));
	zassert_equal(sz + 3, 13, "dallas %zu B", sz + 3);

	static const int32_t mp[] = {2345, 90, 2210, 300, 62, 0, 38, -981, -54};

	sr.type = APP_SENSOR_TYPE_MACHINE_PROBE;
	sr.valid = 0x1FF;
	sr.value_count = 0;
	for (size_t i = 0; i < ARRAY_SIZE(mp); i++) {
		sr.value[sr.value_count++] = mp[i];
	}
	zassert_true(pb_get_encoded_size(&sz, SensorReading_fields, &sr));
	zassert_true(sz + 3 <= 30, "machine-probe %zu B", sz + 3);
}

ZTEST(compose, test_system_always_present)
{
	Telemetry fr[8];
	size_t n;

	set_clean(); /* all NaN, boot flag already consumed by test_boot_internal */
	run_report(fr, 8, &n);

	/* #80: the system group is always emitted, so a report is never empty even
	 * when every sensor reading is absent. boot was consumed earlier -> flags 0. */
	zassert_equal(n, 1, "expected one frame, got %zu", n);
	zassert_true(fr[0].has_voltage, "system voltage must always be present");
	zassert_equal(fr[0].voltage, 0, "absent voltage -> 0 sentinel, got %u", fr[0].voltage);
	zassert_true(fr[0].has_system_flags, "system_flags must always be present");
	zassert_equal(fr[0].system_flags, 0, "boot consumed -> flags 0, got %u",
		      fr[0].system_flags);
	/* An absent (NaN) reading of an enabled sensor (cap_sht) is the NA
	 * sentinel, decoded to null. */
	zassert_true(fr[0].has_temperature && fr[0].temperature == INT32_MIN,
		     "absent temperature must be the NA sentinel");
	zassert_true(fr[0].has_humidity && fr[0].humidity == UINT32_MAX,
		     "absent humidity must be the NA sentinel");
	/* Capability-gated / external groups still don't leak in when absent. */
	zassert_false(fr[0].has_hall_left_count, "hall_left leaked");
}

/* #409 A5a: the device_status alarm byte rides in system_flags bits 1..8, so the
 * alarm state reaches the LNS in every telemetry frame — including at the 11 B
 * budget tier, where no fPort 3 AlarmReport fits. Masks bit 0 (boot) since its
 * state depends on test order. */
ZTEST(compose, test_system_flags_carry_alarm_bits)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	/* Real readings keep the internal group in the frame next to the flags. */
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.5f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 50.0f;
	test_alarm_flags = 0x03; /* ALARM_ANY | ALARM_THRESHOLD */
	test_budget = 11;
	test_radio_kind = APP_RADIO_P2P; /* LoRaWAN uses compact frames below 20 B */
	run_report(fr, 8, &n);

	zassert_true(n >= 1, "no frame");
	zassert_true(fr[0].has_system_flags, "system_flags must always be present");
	zassert_equal(fr[0].system_flags >> 1, 0x03, "alarm bits wrong: flags 0x%x",
		      fr[0].system_flags);
	test_alarm_flags = 0;
}

ZTEST(compose, test_budget_unknown_pre_join)
{
	uint8_t buf[64];
	size_t len = 0;
	bool more = false;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 20.0f;
	test_budget = 0; /* app_radio_lrw_get_max_payload() == 0 -> pre-join */
	int ret = app_compose(buf, sizeof(buf), &len, &more);

	zassert_equal(ret, -EAGAIN, "expected -EAGAIN, got %d", ret);
}

ZTEST(compose, test_reset_after_abandon_forces_fresh_snapshot)
{
	Telemetry fr[16];
	size_t n;
	uint8_t buf[256];
	size_t len;
	bool more;

	/* #340 M6: app_radio_lrw.c's tx_telemetry_frame() abandons a telemetry frame
	 * after FRAME_MAX_RETRIES failed lorawan_send() attempts. Before the fix
	 * it cleared only its own m_frame_* state and left app_compose.c's
	 * in-progress snapshot (m_active/m_pending/m_w1_sent) untouched, so the
	 * NEXT report cycle resumed packing the abandoned cycle's stale sensor
	 * data instead of taking a fresh reading. The fix adds an
	 * app_compose_reset() call in that abandon branch (mirroring the
	 * existing rejoin-path call, #93.5). This test reproduces the abandon
	 * setup directly against app_compose.c/app_compose_reset() and confirms
	 * the reset actually forces a fresh snapshot on the next compose call. */
	set_clean();
	/* Same multi-group setup as test_multiframe_split: proven to leave a
	 * pending snapshot (more=true) after a single app_compose() call at this
	 * budget. */
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 20.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 40.0f;
	g_app_config.cap_barometer = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 9900.0f; /* hPa */
	g_app_config.cap_light_sensor = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, ILLUMINANCE) = 300.0f;
	g_app_config.cap_w1_sensors = true;
	w1_bind(0, APP_SENSOR_TYPE_DALLAS);
	w1_put(0, APP_SENSOR_CH_DALLAS_TEMPERATURE, 11.0f);
	g_app_config.cap_hall_left = true;
	test_hall.left_count = 42; /* "abandoned cycle" value */

	test_budget = 20;
	int ret = app_compose(buf, sizeof(buf), &len, &more);
	zassert_equal(ret, 0, "app_compose ret %d", ret);
	zassert_true(more, "setup must leave a pending multi-frame snapshot; "
			   "hall_left (low priority) should still be unpacked");

	/* This is the fix under test. Without it, app_compose.c's m_active stays
	 * true and the next app_compose() call below would resume packing the
	 * leftover pending groups from the stale snapshot above (hall_left=42)
	 * instead of taking a fresh reading. */
	app_compose_reset();

	/* Fresh sensor state for the next report cycle. */
	test_hall.left_count = 100; /* "current" value, distinct from 42 */
	test_budget = 200;          /* ample: the whole fresh report fits in one frame */
	run_report(fr, 16, &n);

	zassert_equal(n, 1, "expected one fresh frame, got %zu", n);
	zassert_true(fr[0].has_hall_left_count, "hall_left missing from fresh report");
	zassert_equal(fr[0].hall_left_count, 100,
		      "stale snapshot reused after reset: got %u, expected the fresh count",
		      fr[0].hall_left_count);
}

/* ---- Compact 11 B tier (fPort 11) ---- */

static uint32_t ct_rd(const uint8_t *b, uint16_t *pos, uint8_t bits)
{
	uint32_t v = 0;

	for (uint8_t i = 0; i < bits; i++, (*pos)++) {
		if (b[*pos / 8] & BIT(*pos % 8)) {
			v |= BIT(i);
		}
	}
	return v;
}

static int32_t ct_rds(const uint8_t *b, uint16_t *pos, uint8_t bits)
{
	uint32_t v = ct_rd(b, pos, bits);

	return (v & BIT(bits - 1)) ? (int32_t)v - (int32_t)BIT(bits) : (int32_t)v;
}

/* Run one compact report; return the frames, their lengths and count. */
static size_t ct_run(uint8_t frames[][16], size_t *lens, size_t max)
{
	bool more = true;
	size_t n = 0;

	while (more) {
		zassert_true(n < max, "too many frames");
		int ret = app_compose(frames[n], 16, &lens[n], &more);

		zassert_equal(ret, 0, "app_compose ret %d", ret);
		zassert_equal(app_compose_port(), APP_COMPOSE_COMPACT_PORT, "port %u",
			      app_compose_port());
		zassert_true(lens[n] <= APP_COMPOSE_COMPACT_MAX_LEN, "frame %zu B", lens[n]);
		zassert_equal(frames[n][0] & 0x3, 0, "version");
		n++;
	}
	return n;
}

ZTEST(compose, test_compact_base_frame)
{
	uint8_t fr[4][16];
	size_t len[4];
	uint16_t pos = 8;

	set_clean();
	g_app_config.cap_barometer = true;
	g_app_config.cap_light_sensor = true;
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 23.45f;
	APP_SENSOR_MB_F(&g_app_sensor_data, HUMIDITY) = 50.0f;
	APP_SENSOR_MB_F(&g_app_sensor_data, PRESSURE) = 1013.2f;
	APP_SENSOR_MB_F(&g_app_sensor_data, ILLUMINANCE) = 300.0f;
	test_budget = 11;

	zassert_equal(ct_run(fr, len, 4), 1, "only the base frame expected");
	zassert_equal(len[0], 11);
	zassert_equal((fr[0][0] >> 2) & 0xF, 0, "type BASE");
	zassert_equal(ct_rd(fr[0], &pos, 7), 150 - 90, "battery");
	zassert_equal(ct_rd(fr[0], &pos, 5), BIT(0) | BIT(1) | BIT(2), "mask");
	uint32_t t = ct_rd(fr[0], &pos, 11);

	zassert_true(t == 784 || t == 785, "temperature code %u", t);
	zassert_equal(ct_rd(fr[0], &pos, 8), 100, "humidity");
	zassert_equal(ct_rd(fr[0], &pos, 13), 10132 - 3000, "pressure");
	uint32_t lux = ct_rd(fr[0], &pos, 8); /* 150 x 2 lx: v = 151, e = 7, m = 2 */

	zassert_equal(lux, 7 * 16 + 2, "lux code %u", lux);
	zassert_equal(ct_rd(fr[0], &pos, 3), 7, "orientation NA (accel off)");
}

ZTEST(compose, test_compact_na_codes)
{
	uint8_t fr[4][16];
	size_t len[4];
	uint16_t pos = 8;

	set_clean(); /* cap_sht on, every reading NaN, battery not sampled */
	test_budget = 11;

	zassert_equal(ct_run(fr, len, 4), 1);
	zassert_equal(ct_rd(fr[0], &pos, 7), 127, "battery NA");
	zassert_equal(ct_rd(fr[0], &pos, 5), BIT(0), "mask: internal only");
	zassert_equal(ct_rd(fr[0], &pos, 11), 2047, "temperature NA");
	zassert_equal(ct_rd(fr[0], &pos, 8), 255, "humidity NA");
}

ZTEST(compose, test_compact_full_report)
{
	uint8_t fr[12][16];
	size_t len[12];
	static const uint8_t types[] = {0, 1, 3, 4, 5};

	set_clean();
	g_app_config.cap_hall_left = true;
	g_app_config.cap_w1_sensors = true;
	test_hall.left_count = 70000; /* sent modulo 2^16 */
	test_hall.left_is_active = true;
	w1_bind(1, APP_SENSOR_TYPE_DALLAS);
	w1_put(1, APP_SENSOR_CH_DALLAS_TEMPERATURE, -12.3f);
	fill_machine_probe(2);
	test_budget = 11;

	size_t n = ct_run(fr, len, 12);

	zassert_equal(n, ARRAY_SIZE(types), "frames %zu", n);
	for (size_t i = 0; i < n; i++) {
		zassert_equal((fr[i][0] >> 2) & 0xF, types[i], "frame %zu type", i);
	}

	uint16_t pos = 8; /* counters */

	zassert_equal(ct_rd(fr[1], &pos, 4), BIT(0), "counter mask");
	zassert_equal(ct_rd(fr[1], &pos, 4), BIT(0), "hall left active");
	zassert_equal(ct_rd(fr[1], &pos, 16), 70000 & 0xFFFF);

	pos = 8; /* dallas: slot 2 only */
	zassert_equal(ct_rd(fr[2], &pos, 4), BIT(1), "dallas mask");
	zassert_equal(ct_rd(fr[2], &pos, 11), 2047, "slot 1 NA");
	zassert_equal(ct_rd(fr[2], &pos, 11), 550 - 123, "slot 2 temperature");

	pos = 8; /* MP-A */
	zassert_equal(ct_rd(fr[3], &pos, 2), 2, "slot index");
	uint32_t t = ct_rd(fr[3], &pos, 11);

	zassert_true(t == 786 || t == 787, "temperature %u", t);
	zassert_equal(ct_rd(fr[3], &pos, 8), 108, "humidity");
	zassert_equal(ct_rd(fr[3], &pos, 11), 775, "temperature-aux");
	zassert_equal(ct_rd(fr[3], &pos, 8), 3 * 16 + 12, "lux 27 lx");
	zassert_equal(ct_rd(fr[3], &pos, 2), 1, "tilt");

	pos = 8; /* MP-B */
	zassert_equal(ct_rd(fr[4], &pos, 2), 2, "slot index");
	zassert_equal(ct_rds(fr[4], &pos, 12), 1, "magnetic field 0.1 mT");
	zassert_equal(ct_rds(fr[4], &pos, 11), 2, "accel x");
	zassert_equal(ct_rds(fr[4], &pos, 11), -47, "accel y");
	zassert_equal(ct_rds(fr[4], &pos, 11), -3, "accel z");
}

/* Above the compact threshold and on P2P the report stays protobuf. */
ZTEST(compose, test_compact_only_lorawan_small_budget)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	APP_SENSOR_MB_F(&g_app_sensor_data, TEMPERATURE) = 20.0f;
	test_budget = APP_COMPOSE_COMPACT_BUDGET;
	run_report(fr, 8, &n);
	zassert_equal(app_compose_port(), 0, "protobuf at the threshold");

	test_budget = 11;
	test_radio_kind = APP_RADIO_P2P;
	run_report(fr, 8, &n);
	zassert_equal(app_compose_port(), 0, "P2P keeps protobuf");
}

/* #551 EL-9: the event log tail (last seq, lost) rides in telemetry while the
 * log is active; lost only when non-zero; nothing when the log is off. */
ZTEST(compose, test_event_log_tail)
{
	Telemetry fr[8];
	size_t n;

	set_clean();
	test_evlog_active = true;
	test_evlog_seq = 1234;
	test_evlog_lost = 0;
	run_report(fr, 8, &n);
	bool seq = false, lost = false;

	for (size_t i = 0; i < n; i++) {
		seq |= fr[i].has_event_seq && fr[i].event_seq == 1234;
		lost |= fr[i].has_event_lost;
	}
	zassert_true(seq);
	zassert_false(lost, "lost absent while 0");

	test_evlog_lost = 7;
	run_report(fr, 8, &n);
	lost = false;
	for (size_t i = 0; i < n; i++) {
		lost |= fr[i].has_event_lost && fr[i].event_lost == 7;
	}
	zassert_true(lost);

	test_evlog_active = false;
	run_report(fr, 8, &n);
	for (size_t i = 0; i < n; i++) {
		zassert_false(fr[i].has_event_seq || fr[i].has_event_lost, "log off");
	}
}

ZTEST_SUITE(compose, NULL, NULL, NULL, NULL, NULL);
