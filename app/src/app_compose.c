/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_compose.h"
#include "app_alarm.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_eventlog.h"
#include "app_hall.h"
#include "app_history.h"
#include "app_input.h"
#include "app_radio.h"
#include "app_sensor.h"

/* Nanopb includes */
#include <pb_encode.h>
#include "src/app_config.pb.h"

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(app_compose, LOG_LEVEL_DBG);

/* "Value not available" sentinels (mirrored in decoder.js -> null). An enabled
 * scalar sensor is always on the wire, so a missing key means "capability off"
 * and null means "enabled, no valid sample" (sensor absent, failed or out of
 * range) - no host state needed to tell them apart. The extreme of the wire
 * type, as the Bluetooth SIG "value is not known" values: 5-6 B per field, paid
 * only while the reading is missing. Reverts #483 (which omitted the field);
 * 1-Wire keeps its per-channel `valid` mask, which decodes to the same null. */
/* sint32 fields: temperature, altitude */
#define TM_S32_NA INT32_MIN
/* uint32 fields: humidity, pressure, illuminance, orientation, input_a/b_voltage */
#define TM_U32_NA UINT32_MAX

/* Per-group flag bit positions (mirrored in decoder.js). */
#define SYSTEM_FLAG_BOOT        BIT(0)
/* Bits 1..8: the device_status alarm byte (APP_DEVICE_STATUS_ALARM_*, bits 0..7)
 * shifted up by one (#409 A5a). Telemetry is the only uplink that still gets
 * through at the 11 B budget tier, where no fPort 3 AlarmReport fits, so the
 * alarm state rides here. Bits 1..6 are in use today (varint stays 1 B). */
#define SYSTEM_FLAG_ALARM_SHIFT 1
#define SYSTEM_FLAG_ALARM_MASK  0xFFu
/* Counter flag bits 0/1 (notify act/deact) retired with the dynamic-alarms
 * migration — notify is now an alarm rule, not a per-counter telemetry flag.
 * ACTIVE stays at bit 2 to keep the wire bit position stable. */
#define CNT_FLAG_ACTIVE         BIT(2)

/* Sensor groups, in priority order (packed into frames first → last). A group
 * is the unit of consistency: all its fields go into one frame when they fit
 * one. G_SYSTEM leads so battery + alarm bits (the only alarm state that gets
 * through the 11 B tier, #409 A5a) always ride on the first page (#503). */
enum tlm_group {
	G_SYSTEM = 0, /* voltage, system_flags, record_seq */
	G_INTERNAL,   /* temperature, humidity */
	G_BAROMETER,  /* pressure, altitude */
	G_LIGHT,      /* illuminance */
	G_ACCEL,      /* orientation, accel_motion_count */
	G_PIR,        /* motion_count */
	G_HALL_L,     /* hall_left_count, hall_left_flags */
	G_HALL_R,     /* hall_right_count, hall_right_flags */
	G_INPUT_A,    /* input_a_count, input_a_flags, input_a_voltage */
	G_INPUT_B,    /* input_b_count, input_b_flags, input_b_voltage */
	G_EVLOG,      /* event_seq, event_lost (#551 EL-9) */
	G_COUNT,
};

/* Telemetry fields of all groups, in group order; every one is a 32-bit
 * scalar with a has_ flag, so a field is just two offsets. Table-driven to
 * keep the per-field code out of flash (#503). */
struct tlm_field {
	uint16_t val;
	uint16_t has;
};

#define TLM_FIELD(_f) {offsetof(Telemetry, _f), offsetof(Telemetry, has_##_f)}

static const struct tlm_field m_fields[] = {
	TLM_FIELD(voltage),          TLM_FIELD(system_flags), /* G_SYSTEM */
	TLM_FIELD(record_seq),       TLM_FIELD(temperature),
	TLM_FIELD(humidity),                                        /* G_INTERNAL */
	TLM_FIELD(pressure),         TLM_FIELD(altitude),           /* G_BAROMETER */
	TLM_FIELD(illuminance),                                     /* G_LIGHT */
	TLM_FIELD(orientation),      TLM_FIELD(accel_motion_count), /* G_ACCEL */
	TLM_FIELD(motion_count),                                    /* G_PIR */
	TLM_FIELD(hall_left_count),  TLM_FIELD(hall_left_flags),    /* G_HALL_L */
	TLM_FIELD(hall_right_count), TLM_FIELD(hall_right_flags),   /* G_HALL_R */
	TLM_FIELD(input_a_count),    TLM_FIELD(input_a_flags),      /* G_INPUT_A */
	TLM_FIELD(input_a_voltage),  TLM_FIELD(input_b_count),
	TLM_FIELD(input_b_flags), /* G_INPUT_B */
	TLM_FIELD(input_b_voltage),  TLM_FIELD(event_seq),
	TLM_FIELD(event_lost), /* G_EVLOG */
};

/* Index of each group's first field in m_fields[]; [G_COUNT] closes the last. */
static const uint8_t m_group_first[G_COUNT + 1] = {0, 3, 5, 7, 8, 10, 11, 13, 15, 18, 21, 23};

BUILD_ASSERT(ARRAY_SIZE(m_fields) == 23, "m_group_first out of sync with m_fields");
BUILD_ASSERT(sizeof(((Telemetry *)0)->voltage) == sizeof(uint32_t) &&
		     sizeof(((Telemetry *)0)->temperature) == sizeof(uint32_t),
	     "apply_field() copies 32-bit fields");

#define GROUP_FIELDS(_g) (m_group_first[(_g) + 1] - m_group_first[_g])

/* Copy (on=true) or clear (on=false) field `fi` of group `g` from src into dst.
 * With a frozen snapshot src this both selects a field into a frame and
 * reverts it. Returns whether the snapshot holds the field. */
static bool apply_field(Telemetry *dst, const Telemetry *src, enum tlm_group g, uint8_t fi, bool on)
{
	const struct tlm_field *f = &m_fields[m_group_first[g] + fi];
	bool has = *((const bool *)((const uint8_t *)src + f->has));

	*((bool *)((uint8_t *)dst + f->has)) = on && has;
	if (on) {
		memcpy((uint8_t *)dst + f->val, (const uint8_t *)src + f->val, sizeof(uint32_t));
	}

	return has;
}

/* apply_field() over every field of group `g` not in `skip` (fields already
 * sent by a split group, see pack_split()). */
static void apply_group(Telemetry *dst, const Telemetry *src, enum tlm_group g, bool on,
			uint8_t skip)
{
	for (uint8_t fi = 0; fi < GROUP_FIELDS(g); fi++) {
		if (!(skip & BIT(fi))) {
			(void)apply_field(dst, src, g, fi, on);
		}
	}
}

/* True if a group carries any data in the snapshot (any of its fields present). */
static bool group_present(const Telemetry *s, enum tlm_group g)
{
	/* Compose runs solely on the radio work queue; static keeps this large struct off the
	 * tight work-queue stack (it grew with the w1_sensors array). */
	static Telemetry probe;

	memset(&probe, 0, sizeof(probe));
	apply_group(&probe, s, g, true, 0);

	/* Re-encode the probe: empty (no has_ set) → 0 bytes. */
	size_t sz = 0;
	pb_get_encoded_size(&sz, Telemetry_fields, &probe);
	return sz > 0;
}

/* Snapshot held across the frames of one report (consistency). */
static Telemetry m_snapshot;

/* Packing cursor of a report: what is still to send. */
/* Upper bound of page_index / page_count while laying pages out: keeps both
 * varints at one byte, so the real values never make a page grow. */
#define PAGE_COUNT_BOUND 127

struct tlm_cursor {
	uint16_t pending;   /* bitmask of enum tlm_group still to send */
	pb_size_t w1;       /* next w1_sensors reading of the snapshot */
	uint8_t split_g;    /* group being sent field by field + 1 (0 = none) */
	uint8_t split_sent; /* its fields already sent (or skipped) */
};

static struct tlm_cursor m_cur;
static bool m_active;
static uint8_t m_cap;        /* protobuf budget captured at the report start */
static uint8_t m_page_index; /* next page to send */
static uint8_t m_page_count; /* pages of this report (1 = not paged) */

/* Map the current sensor + counter readings into `t`. Pure mapping with no
 * compose state-machine side effects, so it backs both the LoRaWAN snapshot
 * (fill_snapshot) and the synchronous Sample response (app_compose_snapshot).
 * `boot` sets the one-shot system boot flag. */
#if defined(CONFIG_W1)
BUILD_ASSERT(ARRAY_SIZE(((SensorReading *)0)->value) >= APP_SENSOR_W1_CH_MAX,
	     "SensorReading.value max_count must cover APP_SENSOR_W1_CH_MAX");

/* A slot's reading as the channel model on the wire (#430, D2 = c): bit ch of
 * `valid` per channel holding a value, and the values of those channels in
 * ascending ch order, each scaled by its registry wire scale. */
static void encode_sensor_reading(SensorReading *sr, const struct app_sensor_w1 *r)
{
	const struct app_sensor_type *type = app_sensor_type_get(sr->type);

	if (type == NULL || r->type != sr->type) {
		return;
	}
	for (uint8_t ch = 0; ch < type->channel_count && ch < ARRAY_SIZE(sr->value); ch++) {
		const struct app_sensor_channel *c = &type->channels[ch];

		if (!(r->valid & BIT(ch)) || (c->flags & APP_SENSOR_F_RETIRED)) {
			continue;
		}
		sr->valid |= BIT(ch);
		sr->value[sr->value_count++] = app_sensor_wire_value(c, r->v[ch]);
	}
}
#endif /* defined(CONFIG_W1) */

static void fill_telemetry(Telemetry *t, bool boot)
{
	memset(t, 0, sizeof(*t));
	uint32_t system_flags = boot ? SYSTEM_FLAG_BOOT : 0;

	system_flags |= (app_alarm_status_flags() & SYSTEM_FLAG_ALARM_MASK)
			<< SYSTEM_FLAG_ALARM_SHIFT;

	struct app_hall_data hall;
	struct app_input_data input;
	app_hall_get_data(&hall);
	app_input_get_data(&input);

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	struct app_sensor_data d = g_app_sensor_data;
	k_mutex_unlock(&g_app_sensor_data_lock);

	const float voltage = APP_SENSOR_MB_F(&d, BATTERY_VOLTAGE);
	const float temperature = APP_SENSOR_MB_F(&d, TEMPERATURE);
	const float humidity = APP_SENSOR_MB_F(&d, HUMIDITY);
	const float pressure = APP_SENSOR_MB_F(&d, PRESSURE); /* hPa */
	const float altitude = APP_SENSOR_MB_F(&d, ALTITUDE);
	const float illuminance = APP_SENSOR_MB_F(&d, ILLUMINANCE);
	const float orientation = APP_SENSOR_MB_F(&d, ACCEL_ORIENTATION);

	/* system — always sent as one group; boot=false is encoded explicitly.
	 * voltage uses 0 as a "no sample" sentinel (only the pre-sample case). */
	t->has_voltage = true;
	t->voltage = isnan(voltage) ? 0 : (uint32_t)CLAMP(voltage * 50.0f, 0.0f, 255.0f);
	t->has_system_flags = true;
	t->system_flags = system_flags;

	/* internal — onboard SHT4x, sent whenever enabled (#465 cap_sht); a NaN
	 * reading as the sentinel. */
	if (g_app_config.cap_sht) {
		t->has_temperature = true;
		t->temperature = isnan(temperature) ? TM_S32_NA : (int32_t)(temperature * 100.0f);
		t->has_humidity = true;
		/* Clamp before the unsigned cast: the SHT4x formula can yield a
		 * slightly negative %RH, and a negative float->uint cast is UB. */
		t->humidity = isnan(humidity) ? TM_U32_NA
					      : (uint32_t)CLAMP(humidity * 2.0f, 0.0f, 200.0f);
	}

	/* barometer — sent whenever enabled (sentinel on NaN). */
	if (g_app_config.cap_barometer) {
		t->has_pressure = true;
		/* The pressure channel is hPa; the wire unit is hPa x10 (0.1 hPa). */
		t->pressure = isnan(pressure) ? TM_U32_NA
					      : (uint32_t)CLAMP(pressure * 10.0f, 0.0f, 200000.0f);
		t->has_altitude = true;
		t->altitude = isnan(altitude) ? TM_S32_NA
					      : (int32_t)CLAMP(altitude * 10.0f, (float)INT16_MIN,
							       (float)INT16_MAX);
	}

	/* light — sent whenever enabled (sentinel on NaN). */
	if (g_app_config.cap_light_sensor) {
		t->has_illuminance = true;
		t->illuminance = isnan(illuminance)
					 ? TM_U32_NA
					 : (uint32_t)CLAMP(illuminance / 2.0f, 0.0f, 1000000.0f);
	}

	/* accel (gated by the accelerometer capability); sentinel on NaN */
	if (g_app_config.cap_accelerometer) {
		t->has_orientation = true;
		t->orientation =
			isnan(orientation) ? TM_U32_NA : (uint32_t)((int)orientation & 0xf);
	}
	/* Always send the count when the accelerometer is enabled (0 included) —
	 * the #78/#80 "whole group every report" policy that the other digital
	 * counters already follow; this was the lone holdout. */
	if (g_app_config.cap_accelerometer) {
		t->has_accel_motion_count = true;
		t->accel_motion_count = APP_SENSOR_MB_U(&d, ACCEL_COUNT);
	}

	/* pir — whole group sent whenever the detector is enabled (0 is valid) */
	if (app_sensor_gpio_pir()) {
		t->has_motion_count = true;
		t->motion_count = APP_SENSOR_MB_U(&d, PIR_COUNT);
	}

	/* 1-wire ROM-bound slots → one repeated SensorReading per slot with an
	 * expected type (sensorN_type, #430): the valid mask plus the values of the
	 * present channels, scaled by the registry (encode_sensor_reading), so
	 * adding a sensor type needs no change here. A slot whose probe is absent
	 * or mismatched is still sent with valid = 0, so the decoder emits null.
	 * The composer may split the list across frames (each reading is
	 * indivisible). */
#if defined(CONFIG_W1)
	if (g_app_config.cap_w1_sensors) {
		for (int i = 0; i < APP_W1_SLOT_COUNT; i++) {
			uint8_t type = app_w1_slot_get_expected_type(i);
			if (type == APP_W1_SLOT_EMPTY) {
				continue; /* unconfigured slot → no reading */
			}
			SensorReading *sr = &t->w1_sensors[t->w1_sensors_count];
			*sr = (SensorReading)SensorReading_init_zero;
			/* 1-based on the wire to match the sensorN config keys and
			 * `w1 list` (which both number slots from 1); the array index i
			 * stays 0-based internally. */
			sr->slot = i + 1;
			sr->type = type;
			if (app_w1_slot_get_state(i) == APP_W1_SLOT_STATE_OK) {
				encode_sensor_reading(sr, &d.w1[i]);
			}
			t->w1_sensors_count++;
		}
	}
#endif /* defined(CONFIG_W1) */

	/* hall left / right */
	if (g_app_config.cap_hall_left) {
		uint32_t f = 0;
		if (hall.left_is_active) {
			f |= CNT_FLAG_ACTIVE;
		}
		t->has_hall_left_count = true;
		t->hall_left_count = hall.left_count;
		t->has_hall_left_flags = true;
		t->hall_left_flags = f;
	}
	if (g_app_config.cap_hall_right) {
		uint32_t f = 0;
		if (hall.right_is_active) {
			f |= CNT_FLAG_ACTIVE;
		}
		t->has_hall_right_count = true;
		t->hall_right_count = hall.right_count;
		t->has_hall_right_flags = true;
		t->hall_right_flags = f;
	}

	/* input A / B — digital or S0 (#498). An S0 pin's level is not a state,
	 * so it never sets the active flag. */
	if (app_sensor_gpio_is_input(g_app_config.cap_gpio_input_a)) {
		uint32_t f = 0;
		if (g_app_config.cap_gpio_input_a == APP_CONFIG_GPIO_INPUT_DIGITAL &&
		    input.input_a_is_active) {
			f |= CNT_FLAG_ACTIVE;
		}
		t->has_input_a_count = true;
		t->input_a_count = input.input_a_count;
		t->has_input_a_flags = true;
		t->input_a_flags = f;
	}
	if (app_sensor_gpio_is_input(g_app_config.cap_gpio_input_b)) {
		uint32_t f = 0;
		if (g_app_config.cap_gpio_input_b == APP_CONFIG_GPIO_INPUT_DIGITAL &&
		    input.input_b_is_active) {
			f |= CNT_FLAG_ACTIVE;
		}
		t->has_input_b_count = true;
		t->input_b_count = input.input_b_count;
		t->has_input_b_flags = true;
		t->input_b_flags = f;
	}

	/* input A / B analog voltage (#396) — sent whenever enabled, scaled by the
	 * registry (mV); the sentinel when the sample is missing or out of range. */
	if (g_app_config.cap_gpio_input_a == APP_CONFIG_GPIO_INPUT_ANALOG) {
		t->has_input_a_voltage = true;
		t->input_a_voltage =
			(d.mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_INPUT_A_VOLTAGE))
				? (uint32_t)app_sensor_wire_value(
					  app_sensor_channel_get(
						  APP_SENSOR_TYPE_MOTHERBOARD,
						  APP_SENSOR_CH_MOTHERBOARD_INPUT_A_VOLTAGE),
					  d.mb.v[APP_SENSOR_CH_MOTHERBOARD_INPUT_A_VOLTAGE])
				: TM_U32_NA;
	}
	if (g_app_config.cap_gpio_input_b == APP_CONFIG_GPIO_INPUT_ANALOG) {
		t->has_input_b_voltage = true;
		t->input_b_voltage =
			(d.mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_INPUT_B_VOLTAGE))
				? (uint32_t)app_sensor_wire_value(
					  app_sensor_channel_get(
						  APP_SENSOR_TYPE_MOTHERBOARD,
						  APP_SENSOR_CH_MOTHERBOARD_INPUT_B_VOLTAGE),
					  d.mb.v[APP_SENSOR_CH_MOTHERBOARD_INPUT_B_VOLTAGE])
				: TM_U32_NA;
	}

	/* event log tail (#551 EL-9): only while it records and uploads */
	if (app_eventlog_active()) {
		/* Absent while no edge was logged yet (log always on since #597:
		 * 3 B on every report otherwise) */
		t->event_seq = app_eventlog_last_seq();
		t->has_event_seq = t->event_seq != 0;
		t->event_lost = app_eventlog_lost();
		t->has_event_lost = t->event_lost != 0;
	}
}

/* #340 M16: the one-shot "first uplink after boot" marker. Module-level (not a
 * fill_snapshot()-local static) so app_compose_ex()'s debug/test callers (e.g.
 * `ats radio compose`) can read it without being the ones who clear it — only a
 * real report (app_compose(), consume_boot=true below) may consume it. Without
 * this split, a bench tech running `ats radio compose` before the real first
 * post-boot cycle silently stole the marker: the debug dump got
 * SYSTEM_FLAG_BOOT and the real first uplink went out with system_flags=0. */
static bool m_boot_pending = true;
/* #553 R-7: the real snapshot carries the boot flag; it is consumed only when
 * one of its frames left (app_compose_note_sent()), so a report dropped
 * before any frame went keeps the flag for the next one. */
static bool m_snapshot_boot;

/* True while the in-progress snapshot belongs to the shell's debug probe
 * (app_compose_ex()) rather than the real TX path. Both paths run their
 * multi-frame sessions as separate per-frame work items on the radio work queue, so they
 * can interleave — without this tag the real report would silently drain the
 * remainder of a debug session's snapshot over the air (and vice versa). */
static bool m_active_debug;

/* Take a fresh snapshot into m_snapshot and arm the multi-frame packer. Runs
 * solely on the radio work queue. `consume_boot` is true only for the real report path
 * (app_compose()) — a debug/test probe (app_compose_ex()) must not clear the
 * one-shot marker for the real uplink that hasn't happened yet. */
static void fill_snapshot(bool consume_boot)
{
	fill_telemetry(&m_snapshot, m_boot_pending);

	/* #554: the history record this report's measurement was stored as. The
	 * real report takes it, so a forced report in between sends none. */
	uint32_t ord;

	if (app_history_take_seq(&ord, consume_boot)) {
		m_snapshot.has_record_seq = true;
		m_snapshot.record_seq = ord & APP_HISTORY_SEQ_MASK;
	}

	m_cur = (struct tlm_cursor){0};
	for (enum tlm_group g = 0; g < G_COUNT; g++) {
		if (group_present(&m_snapshot, g)) {
			m_cur.pending |= BIT(g);
		}
	}
	m_active = true;
	if (consume_boot) {
		m_snapshot_boot = m_boot_pending;
	}
}

void app_compose_note_sent(void)
{
	if (m_snapshot_boot) {
		m_snapshot_boot = false;
		m_boot_pending = false;
	}
}

void app_compose_reset(void)
{
	/* Drop the in-progress snapshot; the next app_compose() takes a fresh one.
	 * These run solely on the radio work queue (as does the join path that calls this), so
	 * no lock is needed. */
	m_active = false;
	m_cur = (struct tlm_cursor){0};
}

void app_compose_snapshot(Telemetry *out)
{
	if (!out) {
		return;
	}
	/* Full reading (all groups) for a synchronous response — e.g. the Sample
	 * command over NFC, where the whole Telemetry fits in one frame and
	 * there is no DR budget to bin-pack against. Pure mapping: it neither
	 * disturbs the in-progress LoRaWAN snapshot nor consumes the boot flag. */
	fill_telemetry(out, false);
}

static bool cursor_done(const struct tlm_cursor *c)
{
	return c->pending == 0 && c->w1 >= m_snapshot.w1_sensors_count;
}

static bool frame_fits(const Telemetry *f, size_t cap)
{
	size_t sz = 0;

	pb_get_encoded_size(&sz, Telemetry_fields, f);
	return sz <= cap;
}

/* Fields of group `g` already sent by a split, i.e. not to add again. */
static uint8_t split_skip(const struct tlm_cursor *c, enum tlm_group g)
{
	return c->split_g == g + 1 ? c->split_sent : 0;
}

/* Last resort when no whole group and no 1-Wire reading fits the page: send
 * the first pending group field by field (#503). A field that does not fit an
 * otherwise empty page can never be sent at this budget (e.g. a 6 B NA
 * sentinel next to the 6 B of page fields at the 11 B tier): it is skipped,
 * so the radio is never handed a frame over the budget and page_count stays
 * the number of pages that actually go out. Only the first pending group can
 * be split: every group before it is done. Returns true if `f` got a field. */
static bool pack_split(Telemetry *f, struct tlm_cursor *c, size_t cap)
{
	for (enum tlm_group g = 0; g < G_COUNT; g++) {
		if (!(c->pending & BIT(g))) {
			continue;
		}

		uint8_t sent = split_skip(c, g);
		bool added = false;

		for (uint8_t fi = 0; fi < GROUP_FIELDS(g); fi++) {
			if (sent & BIT(fi)) {
				continue;
			}
			if (!apply_field(f, &m_snapshot, g, fi, true)) {
				sent |= BIT(fi); /* not in the snapshot */
				continue;
			}
			if (frame_fits(f, cap)) {
				sent |= BIT(fi);
				added = true;
				continue;
			}
			(void)apply_field(f, &m_snapshot, g, fi, false);
			if (!added) {
				LOG_WRN("Group %d field %u exceeds budget %zuB, skipped", (int)g,
					(unsigned)fi, cap);
				sent |= BIT(fi);
			}
		}

		if (sent == BIT_MASK(GROUP_FIELDS(g))) {
			c->pending &= ~BIT(g);
			c->split_g = 0;
			c->split_sent = 0;
		} else {
			c->split_g = g + 1;
			c->split_sent = sent;
		}
		if (added) {
			return true;
		}
	}
	return false;
}

/* Fill `f` with the next page from cursor `c` and advance it: whole pending
 * groups first (highest priority first), then whole 1-Wire readings in order.
 * A reading that does not fit beside other content waits for the next page.
 * When nothing fits whole, a group is split (pack_split()); a 1-Wire reading
 * bigger than an empty page is skipped, never sent over the budget (#503).
 * `paged` reserves the page_index / page_count fields (index exact, count at
 * its one-byte bound) so the layout matches the frames sent later. Returns
 * false if the page stayed empty (everything left was skipped). */
static bool pack_page(Telemetry *f, struct tlm_cursor *c, size_t cap, bool paged, uint8_t index)
{
	memset(f, 0, sizeof(*f));
	if (paged) {
		f->page_index = index;
		f->page_count = PAGE_COUNT_BOUND;
	}

	while (!cursor_done(c)) {
		uint16_t frame_groups = 0;
		pb_size_t w1_added = 0;

		for (enum tlm_group g = 0; g < G_COUNT; g++) {
			if (!(c->pending & BIT(g))) {
				continue;
			}
			uint8_t skip = split_skip(c, g);

			apply_group(f, &m_snapshot, g, true, skip); /* tentatively add */
			if (frame_fits(f, cap)) {
				frame_groups |= BIT(g);
			} else {
				apply_group(f, &m_snapshot, g, false, skip); /* revert */
			}
		}
		c->pending &= ~frame_groups;
		if (c->split_g != 0 && (frame_groups & BIT(c->split_g - 1))) {
			c->split_g = 0;
			c->split_sent = 0;
		}

		while (c->w1 < m_snapshot.w1_sensors_count) {
			pb_size_t at = f->w1_sensors_count;

			f->w1_sensors[at] = m_snapshot.w1_sensors[c->w1];
			f->w1_sensors_count = at + 1;
			if (frame_fits(f, cap)) {
				c->w1++;
				w1_added++;
				continue;
			}
			f->w1_sensors_count = at; /* revert; keep order */
			break;
		}

		if (frame_groups != 0 || w1_added != 0 || pack_split(f, c, cap)) {
			return true;
		}
		if (c->pending == 0 && c->w1 < m_snapshot.w1_sensors_count) {
			LOG_WRN("w1 slot=%u exceeds budget %zuB, skipped",
				(unsigned)m_snapshot.w1_sensors[c->w1].slot, cap);
			c->w1++;
		}
	}
	return false;
}

/* Lay the report out for `cap` (#425 paging, as AlarmReport / Response): the
 * number of pages, 1 when everything fits one frame without page fields, or 0
 * when nothing fits at all. `probe` is scratch space for the trial pages. */
static uint8_t layout_pages(Telemetry *probe, size_t cap)
{
	struct tlm_cursor c = m_cur;
	bool any = pack_page(probe, &c, cap, false, 0);

	if (cursor_done(&c)) {
		return any ? 1 : 0;
	}

	uint8_t pages = 0;

	c = m_cur;
	while (!cursor_done(&c) && pages < PAGE_COUNT_BOUND) {
		if (pack_page(probe, &c, cap, true, pages)) {
			pages++;
		}
	}
	return pages;
}

/* ------------------------------------------------------------------------ */
/* Compact bit-packed telemetry for the 11 B tier (US915 DR0, AU915 / AS923  */
/* DR2 with dwell). Analysis: prod-sticker analyzy/2026-11-13-compact-11b-   */
/* telemetry.md. Below APP_COMPOSE_COMPACT_BUDGET the report goes out as a   */
/* series of self-contained fixed-layout frames on APP_COMPOSE_COMPACT_PORT  */
/* (no protobuf, no paging). Every frame: 1 B header + <= 80 bits, LSB-first. */
/* Header: bits 0-1 version, 2-5 frame type, 6 boot, 7 reserved.            */
/* A field without a valid sample holds its all-ones NA code (signed fields:  */
/* the most negative value). Mirrored in ttn.js (fPort 11).                 */
/* ------------------------------------------------------------------------ */

#define CT_VERSION 0

enum ct_type {
	CT_BASE = 0,     /* system + motherboard sensors, always sent */
	CT_COUNTERS = 1, /* hall L/R, input A/B pulse counters */
	CT_ANALOG = 2,   /* input A/B analog voltage */
	CT_DALLAS = 3,   /* all dallas slots */
	CT_MP_A = 4,     /* one machine probe: temp, hum, temp-aux, lux, tilt */
	CT_MP_B = 5,     /* one machine probe: magnetic field, accel x/y/z */
};

/* BASE group mask bits (presence = capability on) */
#define CT_BASE_INTERNAL  BIT(0)
#define CT_BASE_BAROMETER BIT(1)
#define CT_BASE_LIGHT     BIT(2)
#define CT_BASE_ACCEL     BIT(3)
#define CT_BASE_PIR       BIT(4)

/* Frames of one report: type in bits 0-3, slot index (0-based) in bits 4-5. */
#define CT_MAX_FRAMES (4 + 2 * APP_W1_SLOT_COUNT)

static bool m_compact;
static uint8_t m_ct_frames[CT_MAX_FRAMES];
static uint8_t m_ct_count;
static uint8_t m_ct_index;
static uint8_t m_port; /* fPort of the last composed frame, 0 = the default */

struct ct_writer {
	uint8_t *buf;
	uint16_t bit;
};

static void ct_put(struct ct_writer *w, uint32_t v, uint8_t bits)
{
	for (uint8_t i = 0; i < bits; i++, w->bit++) {
		if (v & BIT(i)) {
			w->buf[w->bit / 8] |= BIT(w->bit % 8);
		}
	}
}

/* Unsigned field: clamp to [0, NA - 1], NA = all ones. */
static void ct_put_u(struct ct_writer *w, bool valid, int32_t v, uint8_t bits)
{
	int32_t na = (int32_t)BIT_MASK(bits);

	ct_put(w, valid ? (uint32_t)CLAMP(v, 0, na - 1) : (uint32_t)na, bits);
}

/* Signed two's complement field: clamp to +-(2^(bits-1) - 1), NA = minimum. */
static void ct_put_s(struct ct_writer *w, bool valid, int32_t v, uint8_t bits)
{
	int32_t lim = (int32_t)BIT(bits - 1) - 1;

	ct_put(w, (uint32_t)(valid ? CLAMP(v, -lim, lim) : -lim - 1) & BIT_MASK(bits), bits);
}

/* Integer division rounding half away from zero. */
static int32_t ct_div(int32_t v, int32_t d)
{
	return v >= 0 ? (v + d / 2) / d : -((-v + d / 2) / d);
}

/* Temperature: wire degC x100 -> (t + 55) x 10 in 11 bits (-55.0 .. +149.6). */
static void ct_put_temp(struct ct_writer *w, bool valid, int32_t wire)
{
	ct_put_u(w, valid, ct_div(wire, 10) + 550, 11);
}

/* Illuminance in 2 lx units -> 8-bit log code: 4-bit exponent, 4-bit mantissa
 * of (v + 1); <= 6.25 % step, 0 .. ~127 klx (code 254; 255 = NA). */
static void ct_put_lux(struct ct_writer *w, bool valid, uint32_t half_lux)
{
	uint32_t v = MIN(half_lux, 0xFFFFu) + 1;
	uint8_t e = 31 - __builtin_clz(v);
	uint8_t m = e >= 4 ? (v >> (e - 4)) & 0xF : (v << (4 - e)) & 0xF;

	ct_put_u(w, valid, e * 16 + m, 8);
}

/* Counter modulo 2^bits (the host unwraps; a lost frame loses no pulses). */
static void ct_put_cnt(struct ct_writer *w, uint32_t v, uint8_t bits)
{
	ct_put(w, v & BIT_MASK(bits), bits);
}

static bool ct_tm_valid_s(int32_t v)
{
	return v != TM_S32_NA;
}

static bool ct_tm_valid_u(uint32_t v)
{
	return v != TM_U32_NA;
}

/* Channel `ch` of a SensorReading (values packed in ascending set-bit order). */
static bool ct_sr_get(const SensorReading *sr, uint8_t ch, int32_t *out)
{
	if (sr == NULL || !(sr->valid & BIT(ch))) {
		*out = 0;
		return false;
	}
	uint8_t k = (uint8_t)__builtin_popcount(sr->valid & BIT_MASK(ch));

	*out = k < sr->value_count ? sr->value[k] : 0;
	return k < sr->value_count;
}

static void ct_base(struct ct_writer *w, const Telemetry *t)
{
	const uint8_t mask = (t->has_temperature ? CT_BASE_INTERNAL : 0) |
			     (t->has_pressure ? CT_BASE_BAROMETER : 0) |
			     (t->has_illuminance ? CT_BASE_LIGHT : 0) |
			     (t->has_orientation ? CT_BASE_ACCEL : 0) |
			     (t->has_motion_count ? CT_BASE_PIR : 0);

	/* battery: (V - 1.8) / 0.02 in 7 bits; wire is V x50, 0 = no sample */
	ct_put_u(w, t->voltage != 0, (int32_t)t->voltage - 90, 7);
	ct_put(w, mask, 5);
	ct_put_temp(w, t->has_temperature && ct_tm_valid_s(t->temperature), t->temperature);
	ct_put_u(w, t->has_humidity && ct_tm_valid_u(t->humidity), (int32_t)t->humidity, 8);
	/* pressure: wire hPa x10 -> (p - 300 hPa) x10 in 13 bits */
	ct_put_u(w, t->has_pressure && ct_tm_valid_u(t->pressure), (int32_t)t->pressure - 3000, 13);
	ct_put_lux(w, t->has_illuminance && ct_tm_valid_u(t->illuminance), t->illuminance);
	ct_put_u(w, t->has_orientation && ct_tm_valid_u(t->orientation), (int32_t)t->orientation,
		 3);
	ct_put_cnt(w, t->accel_motion_count, 12);
	ct_put_cnt(w, t->motion_count, 12);
}

static void ct_counters(struct ct_writer *w, const Telemetry *t)
{
	ct_put(w,
	       (t->has_hall_left_count ? BIT(0) : 0) | (t->has_hall_right_count ? BIT(1) : 0) |
		       (t->has_input_a_count ? BIT(2) : 0) | (t->has_input_b_count ? BIT(3) : 0),
	       4);
	ct_put(w,
	       ((t->hall_left_flags & CNT_FLAG_ACTIVE) ? BIT(0) : 0) |
		       ((t->hall_right_flags & CNT_FLAG_ACTIVE) ? BIT(1) : 0) |
		       ((t->input_a_flags & CNT_FLAG_ACTIVE) ? BIT(2) : 0) |
		       ((t->input_b_flags & CNT_FLAG_ACTIVE) ? BIT(3) : 0),
	       4);
	ct_put_cnt(w, t->hall_left_count, 16);
	ct_put_cnt(w, t->hall_right_count, 16);
	ct_put_cnt(w, t->input_a_count, 16);
	ct_put_cnt(w, t->input_b_count, 16);
}

static void ct_analog(struct ct_writer *w, const Telemetry *t)
{
	ct_put(w, (t->has_input_a_voltage ? BIT(0) : 0) | (t->has_input_b_voltage ? BIT(1) : 0), 2);
	/* mV -> 10 mV in 12 bits (0 .. 40.94 V) */
	ct_put_u(w, t->has_input_a_voltage && ct_tm_valid_u(t->input_a_voltage),
		 ct_div((int32_t)MIN(t->input_a_voltage, (uint32_t)INT32_MAX), 10), 12);
	ct_put_u(w, t->has_input_b_voltage && ct_tm_valid_u(t->input_b_voltage),
		 ct_div((int32_t)MIN(t->input_b_voltage, (uint32_t)INT32_MAX), 10), 12);
}

static const SensorReading *ct_slot(const Telemetry *t, uint8_t slot)
{
	for (pb_size_t i = 0; i < t->w1_sensors_count; i++) {
		if (t->w1_sensors[i].slot == slot + 1u) {
			return &t->w1_sensors[i];
		}
	}
	return NULL;
}

static void ct_dallas(struct ct_writer *w, const Telemetry *t)
{
	uint8_t mask = 0;

	for (uint8_t s = 0; s < APP_W1_SLOT_COUNT; s++) {
		const SensorReading *sr = ct_slot(t, s);

		if (sr && sr->type == APP_SENSOR_TYPE_DALLAS) {
			mask |= BIT(s);
		}
	}
	ct_put(w, mask, APP_W1_SLOT_COUNT);
	for (uint8_t s = 0; s < APP_W1_SLOT_COUNT; s++) {
		const SensorReading *sr = ct_slot(t, s);
		int32_t v = 0;
		bool ok = (mask & BIT(s)) && ct_sr_get(sr, APP_SENSOR_CH_DALLAS_TEMPERATURE, &v);

		ct_put_temp(w, ok, v);
	}
}

static void ct_mp(struct ct_writer *w, const Telemetry *t, uint8_t slot, bool part_b)
{
	const SensorReading *sr = ct_slot(t, slot);
	int32_t v;
	bool ok;

	ct_put(w, slot, 2);
	if (!part_b) {
		ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE, &v);
		ct_put_temp(w, ok, v);
		ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY, &v);
		ct_put_u(w, ok, v, 8);
		ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE_AUX, &v);
		ct_put_temp(w, ok, v);
		ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_ILLUMINANCE, &v);
		ct_put_lux(w, ok, (uint32_t)MAX(v, 0) / 2);
		ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_TILT, &v);
		ct_put_u(w, ok, v ? 1 : 0, 2);
		return;
	}
	/* magnetic field: wire mT x1000 -> 0.1 mT in 12 bits */
	ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_MAGNETIC_FIELD, &v);
	ct_put_s(w, ok, ct_div(v, 100), 12);
	/* accel: wire m/s2 x100 -> 0.2 m/s2 in 11 bits */
	ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_X, &v);
	ct_put_s(w, ok, ct_div(v, 20), 11);
	ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Y, &v);
	ct_put_s(w, ok, ct_div(v, 20), 11);
	ok = ct_sr_get(sr, APP_SENSOR_CH_MACHINE_PROBE_ACCEL_Z, &v);
	ct_put_s(w, ok, ct_div(v, 20), 11);
}

/* The frames of the report in m_snapshot: BASE always, then each group the
 * snapshot holds. */
static void ct_layout(void)
{
	const Telemetry *t = &m_snapshot;
	bool dallas = false;

	m_ct_count = 0;
	m_ct_index = 0;
	m_ct_frames[m_ct_count++] = CT_BASE;
	if (t->has_hall_left_count || t->has_hall_right_count || t->has_input_a_count ||
	    t->has_input_b_count) {
		m_ct_frames[m_ct_count++] = CT_COUNTERS;
	}
	if (t->has_input_a_voltage || t->has_input_b_voltage) {
		m_ct_frames[m_ct_count++] = CT_ANALOG;
	}
	for (pb_size_t i = 0; i < t->w1_sensors_count; i++) {
		dallas |= t->w1_sensors[i].type == APP_SENSOR_TYPE_DALLAS;
	}
	if (dallas) {
		m_ct_frames[m_ct_count++] = CT_DALLAS;
	}
	for (pb_size_t i = 0; i < t->w1_sensors_count; i++) {
		const SensorReading *sr = &t->w1_sensors[i];

		if (sr->type == APP_SENSOR_TYPE_MACHINE_PROBE && sr->slot >= 1 &&
		    sr->slot <= APP_W1_SLOT_COUNT && m_ct_count + 2 <= CT_MAX_FRAMES) {
			m_ct_frames[m_ct_count++] = CT_MP_A | ((sr->slot - 1) << 4);
			m_ct_frames[m_ct_count++] = CT_MP_B | ((sr->slot - 1) << 4);
		}
	}
}

/* Encode the next compact frame of the report into buf. */
static int ct_compose(uint8_t *buf, size_t size, size_t *len, bool *more)
{
	uint8_t f = m_ct_frames[m_ct_index++];
	uint8_t type = f & 0xF;
	struct ct_writer w = {.buf = buf};

	if (size < APP_COMPOSE_COMPACT_MAX_LEN) {
		return -EMSGSIZE;
	}
	memset(buf, 0, APP_COMPOSE_COMPACT_MAX_LEN);
	ct_put(&w, CT_VERSION, 2);
	ct_put(&w, type, 4);
	ct_put(&w, (m_snapshot.system_flags & SYSTEM_FLAG_BOOT) ? 1 : 0, 1);
	ct_put(&w, 0, 1);

	switch (type) {
	case CT_BASE:
		ct_base(&w, &m_snapshot);
		break;
	case CT_COUNTERS:
		ct_counters(&w, &m_snapshot);
		break;
	case CT_ANALOG:
		ct_analog(&w, &m_snapshot);
		break;
	case CT_DALLAS:
		ct_dallas(&w, &m_snapshot);
		break;
	default:
		ct_mp(&w, &m_snapshot, f >> 4, type == CT_MP_B);
		break;
	}
	__ASSERT_NO_MSG(w.bit <= APP_COMPOSE_COMPACT_MAX_LEN * 8);

	*len = DIV_ROUND_UP(w.bit, 8);
	*more = m_ct_index < m_ct_count;
	if (!*more) {
		m_active = false;
	}
	m_port = APP_COMPOSE_COMPACT_PORT;

	LOG_INF("TX compact: type=%u, frame=%zuB, %u/%u", type, *len, m_ct_index, m_ct_count);
	LOG_HEXDUMP_DBG(buf, *len, "Compact frame:");
	return 0;
}

uint8_t app_compose_port(void)
{
	return m_port;
}

static int compose_ex_impl(uint8_t *buf, size_t size, size_t *len, bool *more, uint8_t budget,
			   bool consume_boot)
{
	/* Static: app_compose runs solely on the radio work queue and the struct
	 * is too big for that stack. Also the layout pass's scratch frame. */
	static Telemetry frame;

	if (budget == 0) {
		return -EAGAIN;
	}
	m_port = 0;

	bool debug_probe = !consume_boot;

	/* Cross-session guard: the real path drops a leftover debug snapshot and
	 * composes fresh (the debug probe simply restarts on its next call); the
	 * debug probe must never steal frames from an in-flight real report. */
	if (m_active && m_active_debug != debug_probe) {
		if (debug_probe) {
			return -EBUSY;
		}
		app_compose_reset();
	}

	if (!m_active) {
		fill_snapshot(consume_boot);
		m_active_debug = debug_probe;
		if (cursor_done(&m_cur)) {
			/* Nothing to report (e.g. all sensors NaN pre-sample). */
			*len = 0;
			*more = false;
			m_active = false;
			return 0;
		}
		/* Reserve 1 byte for the version prefix (buf[0]); the protobuf is
		 * encoded from buf+1. The pages are laid out once, for the budget at
		 * the report start, so page_count stays exact for every frame. */
		m_cap = (uint8_t)(MIN(size, (size_t)budget) - 1);
		m_page_index = 0;
		/* The format is fixed for the whole report, chosen by the budget at
		 * its start. P2P (Hub) keeps protobuf at any budget. */
		m_compact = budget < APP_COMPOSE_COMPACT_BUDGET &&
			    app_radio_get_kind() == APP_RADIO_LORAWAN;
		if (m_compact) {
			ct_layout();
		} else {
			m_page_count = layout_pages(&frame, m_cap);
		}
	}

	if (m_compact) {
		return ct_compose(buf, size, len, more);
	}

	bool paged = m_page_count > 1;

	if (!pack_page(&frame, &m_cur, m_cap, paged, m_page_index)) {
		/* Whatever was left exceeds the budget on its own and was skipped. */
		*len = 0;
		*more = false;
		m_active = false;
		return 0;
	}
	if (paged) {
		frame.page_index = m_page_index;
		frame.page_count = m_page_count;
	}

	buf[0] = APP_PROTO_VERSION;
	pb_ostream_t os = pb_ostream_from_buffer(buf + 1, size - 1);
	if (!pb_encode(&os, Telemetry_fields, &frame)) {
		LOG_ERR("pb_encode failed: %s", PB_GET_ERROR(&os));
		m_active = false;
		return -EMSGSIZE;
	}

	m_page_index++;
	*len = os.bytes_written + 1;
	/* The layout is final: what it could not place (skipped units) never gets
	 * an extra frame, which would also break the page numbering. */
	*more = m_page_index < m_page_count && !cursor_done(&m_cur);
	if (!*more) {
		m_active = false;
	}

	LOG_INF("TX: budget=%uB, frame=%zuB, page %u/%u, w1=%u/%u, more=%d", budget, *len,
		(unsigned)m_page_index, (unsigned)m_page_count, (unsigned)m_cur.w1,
		(unsigned)m_snapshot.w1_sensors_count, (int)*more);
	LOG_HEXDUMP_DBG(buf, *len, "Telemetry frame:");

	return 0;
}

int app_compose(uint8_t *buf, size_t size, size_t *len, bool *more)
{
	return compose_ex_impl(buf, size, len, more, app_radio_get_max_payload(), true);
}

int app_compose_ex(uint8_t *buf, size_t size, size_t *len, bool *more, uint8_t budget)
{
	return compose_ex_impl(buf, size, len, more, budget, false);
}

int app_compose_budget(uint8_t *buf, size_t size, size_t *len, bool *more, uint8_t budget)
{
	return compose_ex_impl(buf, size, len, more, budget, true);
}
