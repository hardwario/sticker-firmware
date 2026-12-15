/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host tests for the debug sensor simulation (app_sensor_sim.c): the override
 * table and its application to one sweep's channel vectors.
 */

#include "app_config.h"
#include "app_sensor.h"
#include "app_sensor_sim.h"
#include "app_sensor_types.h"

#include <math.h>

#include <zephyr/ztest.h>

struct app_config g_app_config;

static struct app_sensor_mb mb;
static struct app_sensor_w1 w1[APP_W1_SLOT_COUNT];

/* A sweep as app_sensor_sample() builds it: SHT4x 21.5 °C, unbound slots. */
static void sweep(void)
{
	mb.valid = 0;
	for (int ch = 0; ch < APP_SENSOR_CH_MOTHERBOARD_COUNT; ch++) {
		mb.v[ch].f = NAN;
	}
	app_sensor_put_f(APP_SENSOR_TYPE_MOTHERBOARD, mb.v, &mb.valid,
			 APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, 21.5f);
	for (int s = 0; s < APP_W1_SLOT_COUNT; s++) {
		app_sensor_w1_clear(&w1[s], APP_SENSOR_TYPE_NONE);
	}
}

static void before(void *f)
{
	ARG_UNUSED(f);
	app_sensor_sim_clear_all();
	sweep();
}

ZTEST(sensor_sim, test_no_override_is_passthrough)
{
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f, 21.5f);
	zassert_true(mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE));
	zassert_false(w1[0].present);
}

ZTEST(sensor_sim, test_mb_value_override)
{
	zassert_ok(app_sensor_sim_set(0, APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, 35.25f, 0));
	zassert_ok(app_sensor_sim_set(0, APP_SENSOR_CH_MOTHERBOARD_HUMIDITY, 80.0f, 0));
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f, 35.25f);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_HUMIDITY].f, 80.0f);
	zassert_true(mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_HUMIDITY));

	/* The override sticks across sweeps until cleared. */
	sweep();
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f, 35.25f);

	zassert_ok(app_sensor_sim_clear(0, APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE));
	sweep();
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f, 21.5f);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_HUMIDITY].f, 80.0f);
}

ZTEST(sensor_sim, test_out_of_range_reads_absent)
{
	/* SHT4x range is [-45, 130]: like a real implausible reading. */
	zassert_ok(app_sensor_sim_set(0, APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, 200.0f, 0));
	app_sensor_sim_apply(&mb, w1);
	zassert_true(isnan(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f));
	zassert_false(mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE));
}

ZTEST(sensor_sim, test_counter_override)
{
	zassert_ok(app_sensor_sim_set(0, APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_COUNT, 1234.0f, 0));
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_COUNT].u, 1234);
	zassert_true(mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_COUNT));
}

ZTEST(sensor_sim, test_mb_channel_absent)
{
	zassert_ok(app_sensor_sim_absent_ch(0, APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE));
	zassert_equal(app_sensor_sim_get(0, APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, NULL),
		      APP_SENSOR_SIM_ABSENT);
	app_sensor_sim_apply(&mb, w1);
	zassert_true(isnan(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f));
	zassert_false(mb.valid & BIT(APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE));

	/* A later set replaces the absent mode. */
	zassert_ok(app_sensor_sim_set(0, APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE, 10.0f, 0));
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(mb.v[APP_SENSOR_CH_MOTHERBOARD_TEMPERATURE].f, 10.0f);
}

ZTEST(sensor_sim, test_w1_unbound_slot_defaults_to_dallas)
{
	zassert_ok(app_sensor_sim_set(2, 0, 4.5f, APP_SENSOR_TYPE_NONE));
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(w1[1].type, APP_SENSOR_TYPE_DALLAS);
	zassert_true(w1[1].present);
	zassert_equal(w1[1].v[0].f, 4.5f);
	zassert_true(w1[1].valid & BIT(0));
	zassert_false(w1[0].present);
}

ZTEST(sensor_sim, test_w1_type_override_replaces_bus_reading)
{
	/* The bus has a dallas in slot 1; the sim asks for a machine probe. */
	app_sensor_w1_clear(&w1[0], APP_SENSOR_TYPE_DALLAS);
	w1[0].present = true;
	app_sensor_put_f(APP_SENSOR_TYPE_DALLAS, w1[0].v, &w1[0].valid, 0, 20.0f);

	zassert_ok(app_sensor_sim_set(1, 1, 55.0f, APP_SENSOR_TYPE_MACHINE_PROBE));
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(w1[0].type, APP_SENSOR_TYPE_MACHINE_PROBE);
	zassert_equal(w1[0].v[1].f, 55.0f);
	zassert_true(isnan(w1[0].v[0].f), "bus value of the other type dropped");
	zassert_equal(w1[0].valid, BIT(1));
}

ZTEST(sensor_sim, test_w1_bound_slot_keeps_other_channels)
{
	app_sensor_w1_clear(&w1[0], APP_SENSOR_TYPE_MACHINE_PROBE);
	w1[0].present = true;
	app_sensor_put_f(APP_SENSOR_TYPE_MACHINE_PROBE, w1[0].v, &w1[0].valid, 0, 20.0f);

	zassert_ok(app_sensor_sim_set(1, 1, 60.0f, APP_SENSOR_TYPE_NONE));
	app_sensor_sim_apply(&mb, w1);
	zassert_equal(w1[0].type, APP_SENSOR_TYPE_MACHINE_PROBE);
	zassert_equal(w1[0].v[0].f, 20.0f);
	zassert_equal(w1[0].v[1].f, 60.0f);
}

ZTEST(sensor_sim, test_w1_slot_absent)
{
	app_sensor_w1_clear(&w1[2], APP_SENSOR_TYPE_DALLAS);
	w1[2].present = true;
	app_sensor_put_f(APP_SENSOR_TYPE_DALLAS, w1[2].v, &w1[2].valid, 0, 20.0f);

	zassert_ok(app_sensor_sim_absent_slot(3));
	app_sensor_sim_apply(&mb, w1);
	zassert_false(w1[2].present);
	zassert_equal(w1[2].valid, 0);
	zassert_true(isnan(w1[2].v[0].f));
	zassert_equal(w1[2].type, APP_SENSOR_TYPE_DALLAS, "binding kept");

	/* A set brings the slot back. */
	zassert_ok(app_sensor_sim_set(3, 0, 7.0f, 0));
	zassert_false(app_sensor_sim_slot_absent(3));
	sweep();
	app_sensor_sim_apply(&mb, w1);
	zassert_true(w1[2].present);
	zassert_equal(w1[2].v[0].f, 7.0f);
}

ZTEST(sensor_sim, test_invalid_args)
{
	zassert_equal(app_sensor_sim_set(0, APP_SENSOR_CH_MOTHERBOARD_COUNT, 1.0f, 0), -EINVAL);
	zassert_equal(app_sensor_sim_set(APP_W1_SLOT_COUNT + 1, 0, 1.0f, 0), -EINVAL);
	zassert_equal(app_sensor_sim_set(1, APP_SENSOR_W1_CH_MAX, 1.0f, 0), -EINVAL);
	zassert_equal(app_sensor_sim_absent_slot(0), -EINVAL);
}

ZTEST(sensor_sim, test_ramp_next)
{
	float v = 20.0f, n;
	int steps = 0;

	while (app_sensor_sim_ramp_next(v, 23.0f, 1.25f, &n)) {
		v = n;
		steps++;
	}
	zassert_equal(steps, 3);
	zassert_equal(v, 23.0f, "clamped at to");

	/* Downwards, step sign ignored. */
	zassert_true(app_sensor_sim_ramp_next(30.0f, 25.0f, 2.0f, &n));
	zassert_equal(n, 28.0f);
	zassert_true(app_sensor_sim_ramp_next(30.0f, 25.0f, -2.0f, &n));
	zassert_equal(n, 28.0f);
	zassert_false(app_sensor_sim_ramp_next(25.0f, 25.0f, 1.0f, &n));
	zassert_false(app_sensor_sim_ramp_next(20.0f, 25.0f, 0.0f, &n));
}

ZTEST_SUITE(sensor_sim, NULL, NULL, before, NULL, NULL);
