/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * app_radio_lrw.c (the LoRaWAN backend of app_radio) against a fake Zephyr
 * LoRaWAN API and LoRaMac MIB (src/stubs.c): the TX path of one frame
 * (struct app_radio_backend.send), the link check, the join state machine and
 * the rejoin backoff. Timers and the radio work queue are real; waits run in
 * simulated time.
 */

#include "stubs.h"

#include "app_config.h"
#include "app_radio.h"
#include "app_radio_lrw.h"

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <errno.h>
#include <string.h>

static int m_preinit_join_ret;
static int m_init_ret;
static enum app_radio_state m_state_after_init;
static int m_first_join_deinit_calls;
static int m_first_join_start_calls;
static enum app_radio_state m_state_after_first_join;

static void ready_cb(void)
{
	g_app.ready_cb_calls++;
}

static void config_defaults(void)
{
	memset(&g_app_config, 0, sizeof(g_app_config));
	g_app_config.radio_mode = APP_CONFIG_RADIO_MODE_LORAWAN;
	g_app_config.lrw_region = APP_CONFIG_LRW_REGION_EU868;
	g_app_config.lrw_activation = APP_CONFIG_LRW_ACTIVATION_OTAA;
	g_app_config.lrw_network = APP_CONFIG_LRW_NETWORK_PUBLIC;
	g_app_config.lrw_adr = true;
	g_app_config.lrw_datarate = APP_CONFIG_LRW_DATARATE_AUTO;
	g_app_config.radio_link_check_interval = 10;
	g_app_config.radio_link_check_fail_rejoin = 3;
}

static bool wait_state(enum app_radio_state want, int timeout_ms)
{
	for (int t = 0; t <= timeout_ms; t += 50) {
		if (app_radio_lrw_get_state() == want) {
			return true;
		}
		k_msleep(50);
	}
	return app_radio_lrw_get_state() == want;
}

static int send_frame(uint8_t kind, uint8_t port, uint8_t flags, uint16_t len,
		      struct app_radio_tx_result *res)
{
	static uint8_t buf[64];
	struct app_radio_frame f = {
		.kind = kind,
		.port = port,
		.flags = flags,
		.len = len,
		.buf = buf,
	};

	memset(res, 0, sizeof(*res));
	return app_radio_lrw_backend.send(&f, res);
}

/* Submit a join and let the radio work queue pick it up. */
static void request_join(void)
{
	zassert_ok(app_radio_lrw_join());
	k_msleep(10);
}

/* (Re)join through the public API and wait for HEALTHY. */
static void join_healthy(void)
{
	int calls = g_fake.join_calls;

	zassert_ok(app_radio_lrw_join());
	/* Already HEALTHY: wait for the join work to run first. */
	for (int t = 0; t < 1000 && g_fake.join_calls == calls; t += 10) {
		k_msleep(10);
	}
	zassert_true(g_fake.join_calls > calls, "join work did not run");
	zassert_true(wait_state(APP_RADIO_STATE_HEALTHY, 2000), "state %d",
		     app_radio_lrw_get_state());
}

static void *suite_setup(void)
{
	config_defaults();
	stubs_reset();

	/* #548: the shell may call join before radio init ran. */
	m_preinit_join_ret = app_radio_lrw_join();

	m_init_ret = app_radio_lrw_init();
	m_state_after_init = app_radio_lrw_get_state();
	app_radio_lrw_register_ready_cb(ready_cb);

	zassert_ok(app_radio_lrw_join());
	wait_state(APP_RADIO_STATE_HEALTHY, 2000);
	m_state_after_first_join = app_radio_lrw_get_state();
	m_first_join_deinit_calls = g_fake.deinit_calls;
	m_first_join_start_calls = g_fake.start_calls;
	return NULL;
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);
	struct app_radio_tx_result res;

	config_defaults();
	stubs_reset();
	join_healthy();

	/* A plain frame clears the per-frame flush / LC-rode memory. */
	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 4, &res));
	stubs_reset();
}

ZTEST_SUITE(radio_lrw, NULL, suite_setup, before_each, NULL, NULL);

/* ---- Init and join ------------------------------------------------------ */

ZTEST(radio_lrw, test_join_before_init_eagain)
{
	zassert_equal(m_preinit_join_ret, -EAGAIN, "pre-init join %d (#548)", m_preinit_join_ret);
	zassert_ok(m_init_ret);
	zassert_equal(m_state_after_init, APP_RADIO_STATE_IDLE);
	zassert_not_null(g_fake.dl_cb);
	zassert_not_null(g_fake.lc_cb);
	zassert_not_null(g_fake.dr_cb);
	/* The first join after boot uses the MAC lorawan_start() brought up at
	 * init: no deinit / restart. */
	zassert_equal(m_state_after_first_join, APP_RADIO_STATE_HEALTHY);
	zassert_equal(m_first_join_deinit_calls, 0);
	zassert_equal(m_first_join_start_calls, 1, "init's lorawan_start() only");
}

ZTEST(radio_lrw, test_rejoin_success_enters_healthy)
{
	g_app_config.lrw_network = APP_CONFIG_LRW_NETWORK_PRIVATE;
	join_healthy();

	zassert_equal(g_fake.join_calls, 1);
	zassert_equal(g_fake.join_mode, LORAWAN_ACT_OTAA);
	/* A rejoin re-initialises the MAC. */
	zassert_equal(g_fake.deinit_calls, 1);
	zassert_equal(g_fake.start_calls, 1);
	/* #545: the network type is set before the JoinRequest. */
	zassert_false(g_fake.public_network);
	zassert_true(g_fake.adr);
	zassert_equal(g_app.compose_reset_calls, 1);
	zassert_equal(g_app.link_up_calls, 1);
	zassert_equal(g_app.announce_calls, 1);
	zassert_equal(g_app.tx_kick_calls, 1);
	zassert_equal(g_app.ready_cb_calls, 1);
	zassert_equal(g_app.join_attempts, 0);
	zassert_equal(g_app.count[APP_RADIO_CNT_JOIN], 1);
	zassert_true(app_radio_lrw_is_ready());
	zassert_equal(app_radio_lrw_get_max_payload(), 51);
}

ZTEST(radio_lrw, test_join_failure_rejoin_backoff)
{
	g_fake.join_ret = -EINVAL; /* no JoinAccept */
	request_join();
	zassert_true(wait_state(APP_RADIO_STATE_RECONNECT, 1000));
	zassert_false(app_radio_lrw_is_ready());
	zassert_equal(g_app.join_attempts, 1);
	zassert_equal(g_fake.join_calls, 1);

	/* Attempt 1: 60 s +/- 25 % -> not before 45 s, by 75 s. */
	k_sleep(K_SECONDS(44));
	zassert_equal(g_fake.join_calls, 1, "rejoined before the backoff");
	k_sleep(K_SECONDS(32));
	zassert_equal(g_fake.join_calls, 2, "no rejoin after the backoff");
	zassert_equal(app_radio_lrw_get_state(), APP_RADIO_STATE_RECONNECT);
	zassert_equal(g_app.join_attempts, 2);

	/* Attempt 2: 120 s +/- 25 % -> not before 90 s, by 150 s. */
	g_fake.join_ret = 0;
	k_sleep(K_SECONDS(89));
	zassert_equal(g_fake.join_calls, 2, "backoff did not double");
	k_sleep(K_SECONDS(62));
	zassert_equal(g_fake.join_calls, 3);
	zassert_equal(app_radio_lrw_get_state(), APP_RADIO_STATE_HEALTHY);
	zassert_equal(g_app.join_attempts, 0, "HEALTHY resets the attempts");
}

ZTEST(radio_lrw, test_join_mac_busy_timeout)
{
	g_fake.mac_busy_forever = true;
	request_join();
	k_sleep(K_SECONDS(14));
	zassert_equal(app_radio_lrw_get_state(), APP_RADIO_STATE_JOINING);
	/* A second request while JOINING is ignored (MED-10). */
	request_join();
	k_sleep(K_MSEC(100));
	zassert_equal(g_fake.join_calls, 1);
	zassert_true(wait_state(APP_RADIO_STATE_RECONNECT, 2000), "MAC busy timeout (15 s)");
}

ZTEST(radio_lrw, test_join_mac_busy_then_ready)
{
	g_fake.mac_busy_polls = 5;
	request_join();
	zassert_true(wait_state(APP_RADIO_STATE_HEALTHY, 5000));
}

ZTEST(radio_lrw, test_join_not_activated)
{
	g_fake.activation = 0; /* ACTIVATION_TYPE_NONE */
	request_join();
	zassert_true(wait_state(APP_RADIO_STATE_RECONNECT, 2000));
}

ZTEST(radio_lrw, test_join_invalid_activation_idle)
{
	g_app_config.lrw_activation = (enum app_config_lrw_activation)7;
	request_join();
	zassert_true(wait_state(APP_RADIO_STATE_IDLE, 1000));
	zassert_equal(g_fake.join_calls, 0);
	zassert_false(app_radio_lrw_is_ready());
}

ZTEST(radio_lrw, test_radio_mode_off_disabled)
{
	g_app_config.radio_mode = APP_CONFIG_RADIO_MODE_OFF;
	request_join();
	zassert_true(wait_state(APP_RADIO_STATE_DISABLED, 1000));
	zassert_equal(g_fake.join_calls, 0);
}

/* ---- Rejoin / ABP ---------------------------------------------------------- */

ZTEST(radio_lrw, test_rejoin_abp)
{
	g_app_config.lrw_activation = APP_CONFIG_LRW_ACTIVATION_ABP;
	zassert_equal(app_radio_lrw_backend.rejoin(false), -ENOTSUP);
	zassert_equal(app_radio_lrw_get_state(), APP_RADIO_STATE_HEALTHY);

	/* M-2's forced rejoin re-activates ABP too. */
	zassert_ok(app_radio_lrw_backend.rejoin(true));
	zassert_equal(app_radio_lrw_get_state(), APP_RADIO_STATE_RECONNECT);
	zassert_equal(g_app.join_attempts, 1);
}

/* ---- Send path --------------------------------------------------------------- */

ZTEST(radio_lrw, test_send_port_per_kind)
{
	struct app_radio_tx_result res;

	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 10, &res));
	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 11, 0, 10, &res)); /* compact tier */
	zassert_ok(send_frame(APP_RADIO_FRAME_ALARM, 0, 0, 10, &res));
	zassert_ok(send_frame(APP_RADIO_FRAME_ALARM, 9, 0, 10, &res)); /* port ignored */
	zassert_ok(send_frame(APP_RADIO_FRAME_ANSWER, 0, 0, 10, &res));
	zassert_ok(send_frame(APP_RADIO_FRAME_ANSWER, 4, 0, 10, &res)); /* event log */
	zassert_ok(send_frame(APP_RADIO_FRAME_HISTORY, 0, 0, 10, &res));

	static const uint8_t want[] = {2, 11, 3, 3, 85, 4, 85};

	zassert_equal(g_fake.send_calls, ARRAY_SIZE(want));
	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		zassert_equal(g_fake.send_port[i], want[i], "frame %u port %u", i,
			      g_fake.send_port[i]);
		zassert_equal(g_fake.send_len[i], 10);
		zassert_equal(g_fake.send_type[i], LORAWAN_MSG_UNCONFIRMED);
	}
	zassert_equal(res.budget, 51);
	zassert_equal(g_app.count[APP_RADIO_CNT_TX], ARRAY_SIZE(want));
	zassert_equal(g_app.duty_charge_calls, ARRAY_SIZE(want));
	zassert_equal(g_fake.link_check_calls, 0);
}

ZTEST(radio_lrw, test_flush_then_too_big)
{
	struct app_radio_tx_result res;

	/* 20 B over an 11 B budget: an empty uplink drains FOpts first. */
	g_fake.max_next = 11;
	zassert_equal(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 20, &res), -EAGAIN);
	zassert_equal(g_fake.send_calls, 1);
	zassert_equal(g_fake.send_len[0], 0, "flush must be empty");
	zassert_equal(res.wait_ms, 1000);
	zassert_equal(res.budget, 11);
	zassert_false(res.held);

	/* Still over after the flush: TOO_BIG, nothing sent. */
	zassert_equal(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 20, &res), -EMSGSIZE);
	zassert_equal(g_fake.send_calls, 1);

	/* The memory is cleared: the next over-budget frame flushes again. */
	zassert_equal(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 20, &res), -EAGAIN);
	zassert_equal(g_fake.send_calls, 2);
}

ZTEST(radio_lrw, test_flush_budget_zero)
{
	struct app_radio_tx_result res;

	/* MAC answers fill the frame (budget 0): the empty uplink goes, the frame
	 * waits the default retry. */
	g_fake.max_next = 0;
	zassert_equal(send_frame(APP_RADIO_FRAME_ALARM, 0, 0, 8, &res), -EAGAIN);
	zassert_equal(g_fake.send_calls, 1);
	zassert_equal(g_fake.send_len[0], 0);
	zassert_equal(g_fake.send_port[0], 3);
	zassert_equal(res.wait_ms, 15000);

	/* Budget back: the frame goes. */
	g_fake.max_next = 51;
	zassert_ok(send_frame(APP_RADIO_FRAME_ALARM, 0, 0, 8, &res));
	zassert_equal(g_fake.send_len[1], 8);
}

ZTEST(radio_lrw, test_flush_lc_and_lc_timeout)
{
	struct app_radio_tx_result res;

	/* #552 R-1: an 11 B frame at an 11 B budget leaves no room for the
	 * LinkCheckReq: it rides an empty frame alone. */
	g_fake.max_next = 11;
	zassert_equal(
		send_frame(APP_RADIO_FRAME_TELEMETRY, 11, APP_RADIO_FRAME_LINK_CHECK, 11, &res),
		-EAGAIN);
	zassert_equal(g_fake.link_check_calls, 1);
	zassert_equal(g_fake.send_calls, 1);
	zassert_equal(g_fake.send_len[0], 0);
	zassert_equal(res.wait_ms, 1000);
	/* Pending: no new LC on the next report. */
	zassert_equal(app_radio_lrw_backend.report_flags(true), 0);

	/* The frame goes next, without a second LinkCheckReq. */
	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 11, APP_RADIO_FRAME_LINK_CHECK, 11, &res));
	zassert_equal(g_fake.link_check_calls, 1);
	zassert_equal(g_fake.send_len[1], 11);

	/* No LinkCheckAns: the 10 s timeout reports a failed link check. */
	k_sleep(K_SECONDS(9));
	zassert_equal(g_app.link_result_false, 0);
	k_sleep(K_SECONDS(2));
	zassert_equal(g_app.link_result_false, 1);
	zassert_equal(g_app.link_result_true, 0);
	zassert_equal(app_radio_lrw_backend.report_flags(true), APP_RADIO_FRAME_LINK_CHECK);
}

ZTEST(radio_lrw, test_send_lc_answer_success)
{
	struct app_radio_tx_result res;

	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, APP_RADIO_FRAME_LINK_CHECK, 10, &res));
	zassert_equal(g_fake.link_check_calls, 1);
	zassert_equal(g_fake.send_len[0], 10);

	g_fake.lc_cb(12, 2);
	k_msleep(10);
	zassert_equal(g_app.link_result_true, 1);
	zassert_equal(g_app.margin_calls, 1);
	zassert_equal(g_app.margin_gw, 2);

	/* Resolved: the timeout finds nothing pending. */
	k_sleep(K_SECONDS(11));
	zassert_equal(g_app.link_result_false, 0);
	zassert_equal(g_app.link_result_true, 1);
}

ZTEST(radio_lrw, test_lc_answer_no_gateway_fails)
{
	struct app_radio_tx_result res;

	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, APP_RADIO_FRAME_LINK_CHECK, 10, &res));
	g_fake.lc_cb(0, 0);
	k_msleep(10);
	zassert_equal(g_app.link_result_false, 1);
	zassert_equal(g_app.link_result_true, 0);

	/* A late answer with nothing pending is ignored. */
	g_fake.lc_cb(10, 1);
	k_msleep(10);
	zassert_equal(g_app.link_result_true, 0);
}

ZTEST(radio_lrw, test_downlink_command_and_implicit_lc)
{
	struct app_radio_tx_result res;
	static const uint8_t cmd[] = {0x0a, 0x02, 0x08, 0x01};

	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, APP_RADIO_FRAME_LINK_CHECK, 10, &res));

	g_fake.dl_cb->cb(85, 0, -60, 7, sizeof(cmd), cmd);
	k_msleep(10);
	zassert_equal(g_app.downlink_calls, 1);
	zassert_equal(g_app.downlink_len, sizeof(cmd));
	zassert_mem_equal(g_app.downlink_buf, cmd, sizeof(cmd));
	/* Any downlink proves the link and resolves the pending check... */
	zassert_equal(g_app.link_result_true, 1);

	/* ...so its late LinkCheckAns is not counted twice (#340 M13). */
	g_fake.lc_cb(10, 1);
	k_msleep(10);
	zassert_equal(g_app.link_result_true, 1);

	/* A downlink on another port is not a command. */
	g_fake.dl_cb->cb(1, 0, -60, 7, sizeof(cmd), cmd);
	k_msleep(10);
	zassert_equal(g_app.downlink_calls, 1);
	zassert_equal(g_app.link_result_true, 2);
}

ZTEST(radio_lrw, test_send_emsgsize_from_mac)
{
	struct app_radio_tx_result res;
	static const int rets[] = {-EMSGSIZE};

	/* The DR fell between the budget query and the send. */
	fake_send_script(rets, 1);
	zassert_equal(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 40, &res), -EMSGSIZE);
	zassert_equal(res.budget, 51);
	zassert_equal(g_app.count[APP_RADIO_CNT_TX_ERR], 1);
	zassert_equal(g_app.duty_charge_calls, 0);
}

ZTEST(radio_lrw, test_duty_cycle_refused_held)
{
	struct app_radio_tx_result res;
	static const int rets[] = {-ECONNREFUSED, -ECONNREFUSED};

	fake_send_script(rets, 2);
	g_fake.duty_wait_ms = 5000;
	zassert_equal(
		send_frame(APP_RADIO_FRAME_TELEMETRY, 0, APP_RADIO_FRAME_LINK_CHECK, 10, &res),
		-EAGAIN);
	zassert_true(res.held);
	zassert_equal(res.wait_ms, 5100, "MAC wait + margin, got %u", res.wait_ms);
	zassert_equal(g_app.duty_hold_ms, 5100);
	zassert_equal(g_app.duty_held_true, 1);
	zassert_true(g_app.note_send_last_held);
	zassert_false(g_app.note_send_last_sent);
	zassert_equal(g_app.duty_charge_calls, 0);
	/* #553: the LinkCheckReq stays queued in LoRaMac, so it stays pending
	 * (no second request) and rides the next sent uplink. */
	zassert_equal(app_radio_lrw_backend.report_flags(true), 0);

	/* No wait from the MAC: the default retry, not held. */
	g_fake.duty_wait_ms = 0;
	zassert_equal(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 10, &res), -EAGAIN);
	zassert_false(res.held);
	zassert_equal(res.wait_ms, 15000);
}

ZTEST(radio_lrw, test_confirmed_timeout)
{
	struct app_radio_tx_result res;
	static const int rets[] = {-ETIMEDOUT};

	fake_send_script(rets, 1);
	zassert_equal(send_frame(APP_RADIO_FRAME_ALARM, 0, APP_RADIO_FRAME_CONFIRMED, 10, &res),
		      -ETIMEDOUT);
	zassert_equal(g_fake.send_type[0], LORAWAN_MSG_CONFIRMED);
	/* It went out all the same. */
	zassert_equal(g_app.count[APP_RADIO_CNT_TX], 1);
	zassert_equal(g_app.count[APP_RADIO_CNT_TX_ERR], 0);
	zassert_true(g_app.note_send_last_sent);
	zassert_equal(g_app.duty_charge_calls, 1);
}

ZTEST(radio_lrw, test_send_mac_error_eio)
{
	struct app_radio_tx_result res;
	static const int rets[] = {-EBUSY};

	fake_send_script(rets, 1);
	zassert_equal(
		send_frame(APP_RADIO_FRAME_TELEMETRY, 0, APP_RADIO_FRAME_LINK_CHECK, 10, &res),
		-EIO);
	zassert_equal(g_app.count[APP_RADIO_CNT_TX_ERR], 1);
	zassert_equal(g_app.duty_charge_calls, 0);
	/* #553: the LC stays queued (pending, no second request); its timeout
	 * starts only with the next sent uplink, not on the failed one. */
	zassert_equal(app_radio_lrw_backend.report_flags(true), 0);
	k_sleep(K_SECONDS(11));
	zassert_equal(g_app.link_result_false, 0);
}

/* ---- Recovery ladder ---------------------------------------------------------- */

ZTEST(radio_lrw, test_warning_step_and_dr_restore)
{
	g_app_config.lrw_adr = false;
	g_fake.tx_power = 4;
	g_fake.def_tx_power = 1;
	g_fake.dr = 3;

	/* Rung 1: default TX power back and one DR down. */
	zassert_true(app_radio_lrw_backend.warning_step());
	zassert_equal(g_fake.tx_power, 1);
	zassert_equal(g_fake.dr, 2);
	zassert_true(app_radio_lrw_backend.warning_step());
	zassert_equal(g_fake.dr, 1);
	zassert_true(app_radio_lrw_backend.warning_step());
	zassert_equal(g_fake.dr, 0);
	/* Floor: default power, minimum DR. */
	zassert_false(app_radio_lrw_backend.warning_step());

	/* #552 R-3: ADR off, the link is back -> the DR before the first rung. */
	g_fake.lc_cb(10, 1); /* nothing pending: ignored */
	k_msleep(10);
	zassert_equal(g_fake.dr, 0);
	g_fake.dl_cb->cb(0, 0, -60, 7, 0, NULL);
	k_msleep(10);
	zassert_equal(g_app.link_result_true, 1);
	zassert_equal(g_fake.dr, 3, "DR not restored: DR%d", g_fake.dr);
}

ZTEST(radio_lrw, test_warning_step_adr_on_sets_mib)
{
	g_fake.dr = 5;
	zassert_true(app_radio_lrw_backend.warning_step());
	zassert_equal(g_fake.dr, 4);
	zassert_equal(g_fake.set_dr_calls, 0, "ADR on: the MIB, not lorawan_set_datarate()");

	/* ADR on: the network restores the DR, not the backend. */
	g_fake.dl_cb->cb(0, 0, -60, 7, 0, NULL);
	k_msleep(10);
	zassert_equal(g_fake.dr, 4);
}

/* ---- DeviceTime retry (#608) ------------------------------------------- */

/* Send one plain frame; the MAC accepts it (it drains a queued request). */
static void send_ok(void)
{
	struct app_radio_tx_result res;

	zassert_ok(send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 4, &res));
}

ZTEST(radio_lrw, test_time_request_retry_backoff)
{
	struct app_radio_tx_result res;

	/* Clear the cooldown of any earlier request. */
	k_sleep(K_SECONDS(61));
	g_app.time_wanted = true;
	app_radio_lrw_backend.time_request();
	zassert_equal(g_fake.device_time_calls, 1);

	/* The first uplink carries it; no second request inside 60 s. */
	send_ok();
	k_sleep(K_SECONDS(30));
	send_ok();
	zassert_equal(g_fake.device_time_calls, 1);

	/* Unanswered after 60 s: asked again ahead of the uplink. */
	k_sleep(K_SECONDS(31));
	send_ok();
	zassert_equal(g_fake.device_time_calls, 2);

	/* Then the spacing doubles: 120 s. */
	k_sleep(K_SECONDS(61));
	send_ok();
	zassert_equal(g_fake.device_time_calls, 2);
	k_sleep(K_SECONDS(60));
	send_ok();
	zassert_equal(g_fake.device_time_calls, 3);

	/* A DeviceTimeAns lands: app_radio no longer wants a time. */
	g_fake.dl_cb->cb(0, LORAWAN_TIME_UPDATED, -60, 7, 0, NULL);
	k_msleep(10);
	zassert_equal(g_app.time_event_calls, 1);
	g_app.time_wanted = false;
	k_sleep(K_SECONDS(300));
	send_ok();
	zassert_equal(g_fake.device_time_calls, 3);

	/* Wanted again (weekly re-sync): the spacing starts at 60 s again. */
	g_app.time_wanted = true;
	app_radio_lrw_backend.time_request();
	zassert_equal(g_fake.device_time_calls, 4);
	send_ok();
	k_sleep(K_SECONDS(61));
	send_ok();
	zassert_equal(g_fake.device_time_calls, 5);

	/* Not sent (MAC refuses the uplink): the request stays queued in
	 * LoRaMac, so no second one is added next to it. */
	g_fake.send_ret_default = -EIO;
	k_sleep(K_SECONDS(130));
	(void)send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 4, &res);
	zassert_equal(g_fake.device_time_calls, 6);
	k_sleep(K_SECONDS(300));
	(void)send_frame(APP_RADIO_FRAME_TELEMETRY, 0, 0, 4, &res);
	zassert_equal(g_fake.device_time_calls, 6);
	g_fake.send_ret_default = 0;
	g_app.time_wanted = false;
}
