/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host unit tests for app_cmd: command dispatch, real range validation, and the
 * deferred-action contract. Vectors are current-schema DownlinkCommand frames.
 */

#include <setjmp.h>

#include "app_cmd.h"
#include "app_version.h"
#include "app_config.h"
#include "app_config_ingest.h"
#include "app_history.h"
#include "app_nfc.h"
#include "app_sensor.h"

#include <pb_common.h>
#include <pb_decode.h>
#include <pb_encode.h>
#include <pb_encode.h>
#include "src/app_config.pb.h"

#include <zephyr/ztest.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern struct app_config g_app_config;
extern bool test_clock_has;
extern uint32_t test_clock_unix;
extern uint32_t test_radio_clock_sync_calls;
extern uint32_t test_radio_clock_sync_seq;
extern float test_battery_v;
extern int test_battery_ret;
extern void test_set_lrw_dirty(bool v);
extern void test_set_active_alarm_count(size_t n);
extern int g_claim_done_calls;
extern int g_claim_active_calls;
extern int g_claim_active_saves_before;
extern uint8_t g_claim_state;
extern bool test_dl_valid;
extern int16_t test_dl_rssi;
extern int8_t test_dl_snr;
extern uint32_t test_dl_age_s;
extern bool test_radio_full;
extern int g_buzzer_play_calls;
extern uint32_t g_buzzer_play_last_kind;
extern uint16_t g_buzzer_play_last_repeat_s;
extern int test_buzzer_play_ret;
extern int test_alarm_reload_dropped;
extern uint32_t test_alarm_invalid_mask;
extern uint32_t test_alarm_stale_mask_after;
extern uint32_t test_alarm_stale_mask_before;
extern bool test_alarm_reloaded;

static size_t unhex(const char *hex, uint8_t *out, size_t cap)
{
	size_t n = 0;
	for (; hex[0] && hex[1] && n < cap; hex += 2, n++) {
		char b[3] = {hex[0], hex[1], 0};
		out[n] = (uint8_t)strtoul(b, NULL, 16);
	}
	return n;
}

/* Run app_cmd_handle on a hex command over `transport`; decode the Response. */
extern int g_history_replay_start_calls;
extern uint32_t g_history_replay_start_seq;
extern int test_history_replay_start_ret;
extern int g_history_replay_priority;
#include "app_radio.h"
extern struct app_radio_hist_range g_history_replay_ranges[];
extern size_t g_history_replay_nranges;
extern int g_history_replay_ranges_calls;
extern uint32_t test_hist_first;
extern uint32_t test_hist_end;

static enum app_cmd_action handle_via(enum app_cmd_transport transport, const char *hex,
				      Response *resp)
{
	uint8_t in[64], out[128];
	size_t in_len = unhex(hex, in, sizeof(in));
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	int ret = app_cmd_handle(transport, in, in_len, out, sizeof(out), &out_len, &action);
	zassert_equal(ret, 0, "app_cmd_handle ret %d", ret);

	/* out[0] is the APP_PROTO_VERSION prefix (#55); decode the protobuf after it. */
	zassert_true(out_len >= 1, "missing version byte");
	zassert_equal(out[0], APP_PROTO_VERSION, "bad version 0x%02x", out[0]);
	*resp = (Response)Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, resp), "Response decode failed");
	return action;
}

/* Like handle_via, but for commands that legitimately answer with NOTHING: a
 * started history replay emits no Response body, because the first HistoryFrame
 * uplink IS the reply (B8). Returns the emitted length so a test can assert on
 * the silence itself. */
static size_t handle_via_maybe_silent(enum app_cmd_transport transport, const char *hex,
				      Response *resp)
{
	uint8_t in[64], out[128];
	size_t in_len = unhex(hex, in, sizeof(in));
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	int ret = app_cmd_handle(transport, in, in_len, out, sizeof(out), &out_len, &action);
	zassert_equal(ret, 0, "app_cmd_handle ret %d", ret);

	*resp = (Response)Response_init_zero;
	if (out_len == 0) {
		return 0;
	}
	zassert_equal(out[0], APP_PROTO_VERSION, "bad version 0x%02x", out[0]);
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, resp), "Response decode failed");
	return out_len;
}

/* Most tests exercise the LoRaWAN transport. */
static enum app_cmd_action handle(const char *hex, Response *resp)
{
	return handle_via(APP_CMD_TRANSPORT_LRW, hex, resp);
}

static void reset_cfg(void)
{
	memset(&g_app_config, 0, sizeof(g_app_config));
	test_clock_has = false;
	test_alarm_invalid_mask = 0;
	test_alarm_stale_mask_after = 0;
	test_alarm_stale_mask_before = 0;
	test_alarm_reloaded = false;
	app_cmd_stream_cancel(); /* one stream at a time (F-HIL-6): none leaks into a test */
	test_set_lrw_dirty(false);
	test_set_active_alarm_count(0);
	g_claim_done_calls = 0;
	g_claim_active_calls = 0;
	g_claim_state = APP_NFC_CLAIM_ACTIVE;
	test_dl_valid = false;
	test_radio_full = false;
	g_buzzer_play_calls = 0;
	g_buzzer_play_last_kind = 0;
	g_buzzer_play_last_repeat_s = 0;
	test_buzzer_play_ret = 0;
	test_alarm_reload_dropped = 0;
}

ZTEST(cmd, test_set_param_applies_and_acks)
{
	Response r;

	reset_cfg();
	/* seq1 set_param{ application{interval_report=120}, sensors{cap_barometer=true} }
	 * over LRW — the non-identity groups stay remotely writable. The lorawan group is
	 * excluded here because it is LRW-write-blocked (H-3); see
	 * test_set_param_lorawan_rejected_over_lrw. */
	enum app_cmd_action a = handle("080112081202187822023001", &r);

	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action expected");
	zassert_equal(r.which_body, Response_ack_tag, "expected Ack, which=%d", r.which_body);
	zassert_equal(r.seq, 1, "seq");
	/* config applied through the real ingest path (submessages -> flat struct) */
	zassert_equal(g_app_config.interval_report, 120, "interval_report not applied");
	zassert_true(g_app_config.cap_barometer, "cap_barometer not applied");
}

/* M-3: a SetParam writing a lorawan provisioning/identity field is rejected over a
 * LoRaWAN downlink per-field (the network server must never be able to rewrite the
 * DevEUI / root keys / DevAddr), reported as NOT_WRITABLE with fault_field pointing
 * at the offending field; the whole batch rolls back. Accepted over NFC (writable
 * includes nfc). Enforcement is now generated from app_config.yml `writable`, not a
 * hand-coded group guard. */
ZTEST(cmd, test_set_param_lorawan_rejected_over_lrw)
{
	Response r;

	/* seq1 set_param{ lorawan.adr=true, application{interval_report=120},
	 *                 sensors{cap_barometer=true} }. lorawan is applied first, so
	 *  adr (tag 4) trips the write-transport reject → fault_field = 1*100 + 4. */
	const char *hex = "0801120c0a0220011202187822023001";

	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_LRW, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action expected");
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 104, "fault_field %u (want 104 = lorawan adr)",
		      r.body.error.fault_field);
	/* the whole message is rejected — nothing is applied */
	zassert_false(g_app_config.lrw_adr, "lorawan applied over LRW despite guard");
	zassert_not_equal(g_app_config.interval_report, 120,
			  "message applied over LRW despite guard");

	/* same payload over NFC is accepted and applies every group */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action expected");
	zassert_equal(r.which_body, Response_ack_tag, "expected Ack over NFC, which=%d",
		      r.which_body);
	zassert_true(g_app_config.lrw_adr, "lorawan.adr not applied over NFC");
	zassert_equal(g_app_config.interval_report, 120, "interval_report not applied over NFC");
	zassert_true(g_app_config.cap_barometer, "cap_barometer not applied over NFC");
}

ZTEST(cmd, test_set_param_out_of_range)
{
	Response r;

	reset_cfg();
	/* seq3 set_param{ application{ interval_report=10 } } — below min 60 */
	handle("080312041202180a", &r);

	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
	/* #196: fault_field encodes group*100 + tag (group 2 = application,
	 * interval_report tag 3) so the host can disambiguate the tag across groups. */
	zassert_equal(r.body.error.fault_field, 203, "fault_field %u", r.body.error.fault_field);
	/* invalid value must NOT be applied */
	zassert_not_equal(g_app_config.interval_report, 10, "out-of-range value leaked");
}

/* Regression coverage for the m_set_param_lock added around
 * app_cmd_handle_set_param()'s snapshot->apply->(rollback|commit) sequence
 * (cross-transport SetParam rollback race fix). This exercises the SECOND
 * rollback path (~line 380 in app_cmd.c: the alarm-shape check after
 * app_alarm_rules_reload_from_config()), which used to `return` directly and
 * is now a `goto out` into the shared unlock -- the exit point most at risk of
 * skipping the unlock.
 *
 * The real app_alarm_rules.c is not linked into this suite (stubs.c stands in
 * for it), so app_config_apply_alarms() never rejects a rule's shape by
 * itself -- test_alarm_reload_dropped forces the stubbed
 * app_alarm_rules_reload_from_config() to report a dropped rule, which is
 * exactly the signal app_cmd.c's rollback branch keys off of. */
ZTEST(cmd, test_set_param_alarm_rule_rollback_restores_snapshot)
{
	Response r;

	reset_cfg();
	/* seed a committed baseline: interval_report=120, cap_barometer=true */
	handle("080112081202187822023001", &r);
	zassert_equal(r.which_body, Response_ack_tag, "seed apply failed, which=%d", r.which_body);
	zassert_equal(g_app_config.interval_report, 120, "seed not applied");

	/* seq5 set_param{ application{interval_report=200}, alarms{alarm_0=<18
	 * packed rule bytes>} }. app_config_apply_alarms() just memcpy's the raw
	 * bytes (no shape validation at apply time), so rc==0 for the whole batch
	 * and interval_report=200 lands in the staging struct; the forced dropped
	 * count then rolls the whole batch back. */
	test_alarm_reload_dropped = 1;
	test_alarm_invalid_mask = BIT(0);
	const char *hex = "0805121b120318c8012a141a12010006"
			  "000000000000000000000000000000";
	enum app_cmd_action a = handle(hex, &r);

	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action expected");
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 403, "fault_field %u (want 403 = alarm_0)",
		      r.body.error.fault_field);
	/* whole batch rolled back: the application write that structurally
	 * succeeded before the alarm-shape check failed must NOT stick, and the
	 * pre-call seed must be restored intact */
	zassert_equal(g_app_config.interval_report, 120,
		      "interval_report leaked from a batch that rolled back on alarm shape");
	zassert_true(g_app_config.cap_barometer, "unrelated seeded field clobbered by rollback");
	uint8_t zero_alarm[sizeof(g_app_config.alarm_0)] = {0};
	zassert_mem_equal(g_app_config.alarm_0, zero_alarm, sizeof(zero_alarm),
			  "invalid alarm rule bytes leaked into config after rollback");
}

/* #494 HIL: a rejected alarm batch names the rule in fault_field (400 + the
 * alarm_N tag, alarm_0 = 3): the one it made invalid, else the one it made
 * stale; a rule that was stale before the batch is not blamed. */
ZTEST(cmd, test_set_param_alarm_fault_names_the_rule)
{
	Response r;
	const char *hex = "0805121b120318c8012a141a12010006"
			  "000000000000000000000000000000";

	reset_cfg();
	test_alarm_reload_dropped = 1;
	test_alarm_invalid_mask = BIT(2) | BIT(9);
	handle(hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.fault_field, 405, "invalid alarm_2 -> 405, got %u",
		      r.body.error.fault_field);

	reset_cfg();
	test_alarm_reload_dropped = 1;
	test_alarm_stale_mask_after = BIT(15);
	handle(hex, &r);
	zassert_equal(r.body.error.fault_field, 418, "stale alarm_15 -> 418, got %u",
		      r.body.error.fault_field);
	test_alarm_reload_dropped = 0;
}

/* #552 K-3: the fault check compares masks, not counts. A batch that clears a
 * rule stale before it and adds an invalid one keeps the fault count equal
 * (1 == 1) but must still be rejected; a rule that stays stale is not blamed. */
ZTEST(cmd, test_set_param_alarm_invalid_with_old_stale_rule_rejected)
{
	Response r;
	const char *hex = "0805121b120318c8012a141a12010006"
			  "000000000000000000000000000000";

	reset_cfg();
	test_alarm_reload_dropped = 1;
	test_alarm_stale_mask_before = BIT(4);
	test_alarm_invalid_mask = BIT(2);
	handle(hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "zeroed rule acked (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.fault_field, 405, "invalid alarm_2 -> 405, got %u",
		      r.body.error.fault_field);

	reset_cfg();
	test_alarm_reload_dropped = 1;
	test_alarm_stale_mask_before = BIT(4);
	test_alarm_stale_mask_after = BIT(4);
	handle(hex, &r);
	zassert_equal(r.which_body, Response_ack_tag, "old stale rule blamed (which=%d)",
		      r.which_body);
	test_alarm_reload_dropped = 0;
}

/* WP8: SetParam.alarms_replace (field 6) empties every alarm slot in staging
 * before the message's alarms group is applied, so one message rewrites the
 * whole table; a fault rolls the whole batch back, slots included. */
extern int test_alarm_clear_all_calls;

static void seed_alarm_slots(void)
{
	memset(g_app_config.alarm_1, 0x11, sizeof(g_app_config.alarm_1));
	memset(g_app_config.alarm_3, 0x33, sizeof(g_app_config.alarm_3));
	memset(g_app_config.alarm_7, 0x77, sizeof(g_app_config.alarm_7));
}

static bool slot_is(const uint8_t *slot, size_t n, uint8_t v)
{
	for (size_t i = 0; i < n; i++) {
		if (slot[i] != v) {
			return false;
		}
	}
	return true;
}

ZTEST(cmd, test_set_param_alarms_replace_keeps_only_sent_slots)
{
	Response r;
	static const uint8_t rule_a[18] = {0x01, 0x00, 0x06, 0x01};
	static const uint8_t rule_b[18] = {0x01, 0x02, 0x03};

	reset_cfg();
	seed_alarm_slots();
	test_alarm_clear_all_calls = 0;

	/* seq7 set_param{ alarms{ alarm_2=rule_a, alarm_5=rule_b }, alarms_replace } */
	enum app_cmd_action a = handle("0807122c2a282a12010006010000000000000000000000000000"
				       "4212010203000000000000000000000000000000"
				       "3001",
				       &r);

	zassert_equal(a, APP_CMD_ACTION_NONE, "no save requested");
	zassert_equal(r.which_body, Response_ack_tag, "which=%d", r.which_body);
	zassert_equal(test_alarm_clear_all_calls, 1, "slots must be cleared once");
	zassert_mem_equal(g_app_config.alarm_2, rule_a, 18, "alarm_2");
	zassert_mem_equal(g_app_config.alarm_5, rule_b, 18, "alarm_5");
	zassert_true(slot_is(g_app_config.alarm_1, 18, 0), "old alarm_1 must be gone");
	zassert_true(slot_is(g_app_config.alarm_3, 18, 0), "old alarm_3 must be gone");
	zassert_true(slot_is(g_app_config.alarm_7, 18, 0), "old alarm_7 must be gone");
}

ZTEST(cmd, test_set_param_alarms_replace_without_alarms_clears_all)
{
	Response r;

	reset_cfg();
	seed_alarm_slots();
	g_app_config.alarm_send_count = 30;

	handle("080812023001", &r); /* seq8 set_param{ alarms_replace } */
	zassert_equal(r.which_body, Response_ack_tag, "which=%d", r.which_body);
	zassert_true(slot_is(g_app_config.alarm_1, 18, 0), "alarm_1");
	zassert_true(slot_is(g_app_config.alarm_3, 18, 0), "alarm_3");
	zassert_true(slot_is(g_app_config.alarm_7, 18, 0), "alarm_7");
	zassert_equal(g_app_config.alarm_send_count, 30, "alarm_send_count is not a rule slot");
}

ZTEST(cmd, test_set_param_alarms_replace_rolls_back)
{
	Response r;

	reset_cfg();
	seed_alarm_slots();

	/* seq9 set_param{ alarms{ alarm_2 }, alarms_replace } with a rule the
	 * (stubbed) reload reports as invalid: the whole batch rolls back, so the
	 * cleared slots come back and the new rule does not stick. */
	test_alarm_reload_dropped = 1;
	test_alarm_invalid_mask = BIT(2);
	handle("080912182a142a120100060100000000000000000000000000003001", &r);
	test_alarm_reload_dropped = 0;

	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 405, "fault_field %u", r.body.error.fault_field);
	zassert_true(slot_is(g_app_config.alarm_1, 18, 0x11), "alarm_1 restored");
	zassert_true(slot_is(g_app_config.alarm_3, 18, 0x33), "alarm_3 restored");
	zassert_true(slot_is(g_app_config.alarm_7, 18, 0x77), "alarm_7 restored");
	zassert_true(slot_is(g_app_config.alarm_2, 18, 0), "rejected alarm_2 must not stick");
}

ZTEST(cmd, test_set_param_alarms_replace_refused_over_vendor)
{
	Response r;

	reset_cfg();
	seed_alarm_slots();
	test_alarm_clear_all_calls = 0;

	handle_via(APP_CMD_TRANSPORT_VENDOR, "080812023001", &r);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "code %d",
		      r.body.error.code);
	zassert_equal(test_alarm_clear_all_calls, 0, "vendor must not clear the table");
	zassert_true(slot_is(g_app_config.alarm_1, 18, 0x11), "alarm_1 intact");
}

/* Two back-to-back SetParam calls: the first fails and rolls back, the second
 * is a fresh valid call. If m_set_param_lock were left held on the first
 * call's rollback exit path, this second call would hang forever on
 * k_mutex_lock(K_FOREVER) instead of completing. This only guards the lock's
 * own bookkeeping (every exit path unlocks exactly once) -- the actual
 * cross-thread race the lock defends against needs a second thread, which
 * this single-threaded ztest run cannot provide. */
ZTEST(cmd, test_set_param_rollback_then_valid_succeeds)
{
	Response r;

	reset_cfg();
	/* first: out-of-range application.interval_report -> rollback path */
	handle("080312041202180a", &r);
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);

	/* second: fresh valid SetParam must still succeed normally */
	enum app_cmd_action a = handle("080112081202187822023001", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action expected");
	zassert_equal(r.which_body, Response_ack_tag, "expected Ack, which=%d", r.which_body);
	zassert_equal(g_app_config.interval_report, 120, "interval_report not applied");
	zassert_true(g_app_config.cap_barometer, "cap_barometer not applied");
}

ZTEST(cmd, test_get_param_config_dump)
{
	Response r;

	reset_cfg();
	g_app_config.lrw_adr = true;
	g_app_config.interval_report = 120;
	g_app_config.cap_barometer = true;

	/* seq2 get_param{ lorawan_field=[4 adr], application_field=[3 ireport],
	 *                 sensors_field=[6 cap_barometer] } */
	handle("08021a090a01041201031a0106", &r);

	zassert_equal(r.which_body, Response_config_dump_tag, "expected ConfigDump, which=%d",
		      r.which_body);
	zassert_true(r.body.config_dump.lorawan.has_adr, "adr not dumped");
	zassert_true(r.body.config_dump.lorawan.adr, "adr value");
	zassert_true(r.body.config_dump.application.has_interval_report, "ireport not dumped");
	zassert_equal(r.body.config_dump.application.interval_report, 120, "ireport value");
	zassert_true(r.body.config_dump.sensors.has_cap_barometer, "cap_barometer not dumped");
	zassert_true(r.body.config_dump.sensors.cap_barometer, "cap_barometer value");
}

/* get_param pages like get_config when the requested fields don't fit one DR0
 * response (#93.3). After #192 the byte-field dump estimate is the native
 * fixed_length size (deveui/joineui = 10 B, devaddr = 6 B), so the old
 * deveui+joineui+devaddr trio now fits a single 30 B page. To still exercise the
 * split we request deveui + joineui + five small lorawan fields (region…activation,
 * 2 B each) + devaddr, in that order: deveui(10)+joineui(10)+5×2 = 30 fills page 0,
 * devaddr(6) overflows to page 1 → page_count = 2. */
ZTEST(cmd, test_get_param_paging)
{
	Response r;

	/* seq2 get_param{ lorawan_field=[6 deveui, 7 joineui, 1,2,3,4,5, 10 devaddr] }, page 0. */
	reset_cfg();
	handle("08021a0a0a08060701020304050a", &r);
	zassert_equal(r.which_body, Response_config_dump_tag, "page0 which=%d", r.which_body);
	zassert_equal(r.page_index, 0, "page0 index");
	zassert_equal(r.page_count, 2, "page_count %u", r.page_count);
	zassert_equal(r.body.config_dump.page_count, 0,
		      "legacy ConfigDump.page_count must not be set");
	zassert_true(r.body.config_dump.lorawan.has_deveui, "deveui on page0");
	zassert_true(r.body.config_dump.lorawan.has_joineui, "joineui on page0");
	zassert_false(r.body.config_dump.lorawan.has_devaddr, "devaddr must not be on page0");

	/* Same request with page=1 (field 5 varint = 0x28 0x01). */
	reset_cfg();
	handle("08021a0c0a08060701020304050a2801", &r);
	zassert_equal(r.which_body, Response_config_dump_tag, "page1 which=%d", r.which_body);
	zassert_equal(r.page_index, 1, "page1 index");
	zassert_equal(r.page_count, 2, "page1 count");
	zassert_false(r.body.config_dump.lorawan.has_deveui, "deveui must not be on page1");
	zassert_true(r.body.config_dump.lorawan.has_devaddr, "devaddr on page1");

	/* Out-of-range page → Error. */
	reset_cfg();
	handle("08021a0c0a08060701020304050a2805", &r);
	zassert_equal(r.which_body, Response_error_tag, "oob page should Error, which=%d",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
}

/* #267: a duplicate field id in one get_param must not be counted twice against
 * the page budget. deveui (tag 6, 10 B) requested 4× would be 40 B > the ~30 B DR0
 * page budget and split into 2 pages before the dedup fix; deduped it is a single
 * 10 B field on one page. */
ZTEST(cmd, test_get_param_duplicate_field_deduped)
{
	Response r;

	reset_cfg();
	/* seq2 get_param{ lorawan_field=[6, 6, 6, 6] }, page 0. */
	handle("08021a060a0406060606", &r);
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	/* #425: a single page carries no paging fields (absent = one frame). */
	zassert_true(r.page_count <= 1, "duplicates inflated page_count to %u", r.page_count);
	zassert_true(r.body.config_dump.lorawan.has_deveui, "deveui not dumped");
}

/* The LoRaWAN crypto keys are read-back over NFC only — never over LoRaWAN
 * (the fPort-85 payload is plain protobuf). A get_param requesting nwkkey (tag 8)
 * must dump it over NFC and omit it over LoRaWAN. (#162) */
ZTEST(cmd, test_get_param_keys_nfc_only)
{
	Response r;

	reset_cfg();
	g_app_config.lrw_nwkkey[0] = 0xAB;
	g_app_config.lrw_nwkkey[15] = 0xCD;

	/* seq3 get_param{ lorawan_field=[8 nwkkey] } */
	const char *cmd = "08031a030a0108";

	/* NFC: key is dumped. */
	handle_via(APP_CMD_TRANSPORT_NFC, cmd, &r);
	zassert_equal(r.which_body, Response_config_dump_tag, "NFC which=%d", r.which_body);
	zassert_true(r.body.config_dump.has_lorawan, "NFC: lorawan section missing");
	zassert_true(r.body.config_dump.lorawan.has_nwkkey, "NFC: nwkkey not dumped");
	zassert_equal(r.body.config_dump.lorawan.nwkkey[0], 0xAB, "NFC: nwkkey[0]");
	zassert_equal(r.body.config_dump.lorawan.nwkkey[15], 0xCD, "NFC: nwkkey[15]");

	/* LoRaWAN: key must NOT be dumped (omitted entirely → empty lorawan section). */
	handle_via(APP_CMD_TRANSPORT_LRW, cmd, &r);
	zassert_equal(r.which_body, Response_config_dump_tag, "LRW which=%d", r.which_body);
	zassert_false(r.body.config_dump.lorawan.has_nwkkey, "LRW: nwkkey leaked over LoRaWAN!");
}

/* LoRaWAN↔P2P parity (doc/plan/439): p2p_frequency/spreading_factor/tx_power omit
 * `readable`, so they default to every transport like lrw_region/lrw_adr/
 * lrw_datarate — a GetParam(p2p_field) and a full GetConfig dump must return
 * them over NFC (and, unlike the LoRaWAN keys, over the radio transports too;
 * see test_set_param_p2p_rejected_over_radio for the write side, shell-only). */
ZTEST(cmd, test_get_param_and_get_config_p2p_over_nfc)
{
	Response r;

	reset_cfg();
	g_app_config.p2p_frequency = 868300000;
	g_app_config.p2p_spreading_factor = 9;
	g_app_config.p2p_tx_power = 12;

	/* seq2 get_param{ p2p_field=[1 frequency, 2 spreading_factor, 3 tx_power] } */
	const char *gp_hex = "08021a053203010203";

	handle_via(APP_CMD_TRANSPORT_NFC, gp_hex, &r);
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	zassert_true(r.body.config_dump.has_p2p, "p2p section missing");
	zassert_true(r.body.config_dump.p2p.has_frequency, "frequency not dumped");
	zassert_equal(r.body.config_dump.p2p.frequency, 868300000, "frequency value");
	zassert_true(r.body.config_dump.p2p.has_spreading_factor, "spreading_factor not dumped");
	zassert_equal(r.body.config_dump.p2p.spreading_factor, 9, "spreading_factor value");
	zassert_true(r.body.config_dump.p2p.has_tx_power, "tx_power not dumped");
	zassert_equal(r.body.config_dump.p2p.tx_power, 12, "tx_power value");

	/* A plain GetConfig{} dump (no field selection) covers the p2p group too.
	 * Walk every page at the NFC mailbox cap (as test_get_config_pages_fit_
	 * mailbox_frame does) — a full snapshot page can approach the 200 B NFC
	 * field budget, which would not fit handle_via()'s 128 B buffer. */
	const size_t mailbox_plain_cap = 256 - 1 - 8 - 16;
	uint8_t in[16], out[mailbox_plain_cap];
	bool found_p2p = false;
	uint32_t page = 0, page_count = 1;

	reset_cfg();
	g_app_config.p2p_frequency = 868300000;
	g_app_config.p2p_spreading_factor = 9;
	g_app_config.p2p_tx_power = 12;

	/* Bounded like test_get_config_pages_fit_mailbox_frame's page loop, so the
	 * compiler can prove %02x never truncates in the hex[] buffer below. */
	for (; page < page_count && page < 32; page++) {
		char hex[16];
		size_t out_len = 0;
		enum app_cmd_action action = APP_CMD_ACTION_NONE;

		/* seq9 get_config{page} */
		snprintf(hex, sizeof(hex), "08092a0208%02x", (unsigned)page);
		size_t in_len = unhex(hex, in, sizeof(in));

		zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_NFC, in, in_len, out, sizeof(out),
					     &out_len, &action),
			      0, "page %u: handle", page);
		r = (Response)Response_init_zero;
		pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
		zassert_true(pb_decode(&is, Response_fields, &r), "page %u: decode", page);
		zassert_equal(r.which_body, Response_config_dump_tag, "page %u: which=%d", page,
			      r.which_body);
		page_count = r.page_count ? r.page_count : 1;
		if (r.body.config_dump.has_p2p) {
			found_p2p = true;
			zassert_true(r.body.config_dump.p2p.has_frequency, "gc frequency missing");
			zassert_equal(r.body.config_dump.p2p.frequency, 868300000, "gc frequency");
		}
	}
	zassert_true(found_p2p, "GetConfig over NFC never dumped the p2p group");
}

/* #313: over NFC the reply travels in the 256 B ST25DV mailbox frame — 1 B
 * channel prefix + 8 B header + 16 B CCM tag leave 231 B of plaintext (version
 * byte + Response). Every get_config page must fit that when the caller passes
 * the mailbox capacity, and the pages must cover the whole snapshot. */
ZTEST(cmd, test_get_config_pages_fit_mailbox_frame)
{
	const size_t mailbox_plain_cap = 256 - 1 - 8 - 16;
	uint8_t in[16], out[mailbox_plain_cap];
	Response r;
	uint32_t page_count = 0;

	reset_cfg();
	g_app_config.interval_report = 900;
	g_app_config.interval_sample = 60;
	memset(g_app_config.lrw_nwkkey, 0xA5, sizeof(g_app_config.lrw_nwkkey));

	for (uint32_t page = 0; page < 32; page++) {
		/* seq1 get_config{ page } */
		char hex[16];
		snprintf(hex, sizeof(hex), "08012a0208%02x", (unsigned)page);
		size_t in_len = unhex(hex, in, sizeof(in));
		size_t out_len = 0;
		enum app_cmd_action action = APP_CMD_ACTION_NONE;

		int ret = app_cmd_handle(APP_CMD_TRANSPORT_NFC, in, in_len, out, sizeof(out),
					 &out_len, &action);
		zassert_equal(ret, 0, "page %u: ret %d", page, ret);
		zassert_true(out_len >= 1 && out_len <= mailbox_plain_cap, "page %u: %zu B", page,
			     out_len);

		r = (Response)Response_init_zero;
		pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
		zassert_true(pb_decode(&is, Response_fields, &r), "page %u: decode", page);
		zassert_equal(r.which_body, Response_config_dump_tag, "page %u: which=%d", page,
			      r.which_body);
		/* #425: the page number lives in the Response envelope (absent = one
		 * page); ConfigDump.page_index/page_count are no longer set. */
		zassert_equal(r.page_index, page, "page index");
		zassert_equal(r.body.config_dump.page_count, 0, "ConfigDump page fields unset");
		if (page == 0) {
			page_count = r.page_count ? r.page_count : 1;
		} else {
			zassert_equal(r.page_count, page_count, "page_count drift");
		}
		if (page + 1 >= page_count) {
			break;
		}
	}
	zassert_true(page_count >= 2, "the full snapshot should need more than one 231 B page");
}

ZTEST(cmd, test_build_info)
{
	uint8_t out[128];
	size_t out_len = 0;

	reset_cfg();
	g_app_config.serial_number = 1234567890;
	test_battery_v = 3.3f;
	test_battery_ret = 0;
	/* get_info reads the cached sample voltage, not a fresh ADC read. */
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.3f;

	bool more;
	int ret = app_cmd_build_info(out, sizeof(out), &out_len, &more);
	zassert_equal(ret, 0, "build_info ret %d", ret);

	/* Skip the APP_PROTO_VERSION prefix (#55). */
	zassert_equal(out[0], APP_PROTO_VERSION, "bad version 0x%02x", out[0]);
	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_equal(r.which_body, Response_info_tag, "expected Info");
	zassert_equal(r.body.info.serial_number, 1234567890, "serial");
	/* Battery (mV) from the cached sample voltage; 3.3 V -> 3300 mV. */
	zassert_equal(r.body.info.battery, 3300, "battery %u", r.body.info.battery);
	/* #170: uncommissioned device (all-zero claim_token) omits the field. */
	zassert_false(r.body.info.has_claim_token, "claim_token must be omitted when unset");
}

/* #412: the autonomous boot settings-info uplink is a single-page ConfigDump
 * carrying the key operating settings — application interval_sample/report +
 * history_enable, the sensor cap_* capabilities, and (on target) the detected
 * per-slot w1_slot_type. It must decode as a ConfigDump, report page 0 of 1,
 * echo the selected settings, and stay within the EU868 DR0 payload budget. */
ZTEST(cmd, test_build_config_status)
{
	uint8_t out[128];
	size_t out_len = 0;

	reset_cfg();
	g_app_config.interval_sample = 60;
	g_app_config.interval_report = 900;
	g_app_config.history_enable = true;
	g_app_config.cap_hall_left = true;
	g_app_config.cap_accelerometer = true;
	g_app_config.cap_sht = true;

	bool more;
	int ret = app_cmd_build_config_status(out, sizeof(out), &out_len, &more);
	zassert_false(more, "settings-info fits one frame here");
	zassert_equal(ret, 0, "build_config_status ret %d", ret);

	/* Fits the smallest EU868 application payload (DR0 = 51 B), incl. the
	 * APP_PROTO_VERSION prefix — so it is never dropped whole at a low DR. */
	zassert_true(out_len <= 51, "settings-info too large for DR0: %zu B", out_len);

	zassert_equal(out[0], APP_PROTO_VERSION, "bad version 0x%02x", out[0]);
	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");

	zassert_equal(r.which_body, Response_config_dump_tag, "expected ConfigDump, which=%d",
		      r.which_body);
	/* #425: one page -> no paging fields in the envelope, none in the body. */
	zassert_equal(r.page_count, 0, "page_count %u", r.page_count);
	zassert_equal(r.body.config_dump.page_count, 0, "legacy page_count must not be set");

	zassert_true(r.body.config_dump.has_application, "application section missing");
	zassert_true(r.body.config_dump.application.has_interval_sample, "interval_sample missing");
	zassert_equal(r.body.config_dump.application.interval_sample, 60, "interval_sample");
	zassert_true(r.body.config_dump.application.has_interval_report, "interval_report missing");
	zassert_equal(r.body.config_dump.application.interval_report, 900, "interval_report");
	zassert_true(r.body.config_dump.application.has_history_enable, "history_enable missing");
	zassert_true(r.body.config_dump.application.history_enable, "history_enable value");

	zassert_true(r.body.config_dump.has_sensors, "sensors section missing");
	/* All nine caps ship explicitly (even the false ones, via has_ flags) so the
	 * network sees the full capability picture. */
	zassert_true(r.body.config_dump.sensors.has_cap_hall_left, "cap_hall_left missing");
	zassert_true(r.body.config_dump.sensors.cap_hall_left, "cap_hall_left value");
	zassert_true(r.body.config_dump.sensors.has_cap_accelerometer, "cap_accelerometer missing");
	zassert_true(r.body.config_dump.sensors.cap_accelerometer, "cap_accelerometer value");
	zassert_true(r.body.config_dump.sensors.has_cap_barometer,
		     "cap_barometer must be explicit");
	zassert_false(r.body.config_dump.sensors.cap_barometer, "cap_barometer default false");
	/* #465/#498: cap_sht (22) and the GP pin use (27..29) complete the picture. */
	zassert_true(r.body.config_dump.sensors.has_cap_gpio_mode,
		     "cap_gpio_mode must be explicit");
	zassert_true(r.body.config_dump.sensors.has_cap_gpio_input_a, "cap_gpio_input_a missing");
	zassert_true(r.body.config_dump.sensors.has_cap_gpio_input_b, "cap_gpio_input_b missing");
	zassert_true(r.body.config_dump.sensors.has_cap_sht, "cap_sht missing");
	zassert_true(r.body.config_dump.sensors.cap_sht, "cap_sht value");

	/* This native build has no CONFIG_W1 (APP_CMD_HAVE_W1 undefined), so the
	 * runtime-only slot-type list is compiled out; the wire encoding of
	 * w1_slot_type is covered by the decoder regression test (decoder.test.js). */
	zassert_equal(r.body.config_dump.w1_slot_type_count, 0,
		      "w1_slot_type must be empty without CONFIG_W1");
}

/* #465: worst case of the boot settings-info — every cap_* true (a false bool
 * costs the same 2-3 B, so this is about values, not flags) and the widest
 * in-range interval varints — still fits one EU868 DR0 frame (51 B), so adding
 * cap_sht and the GP pin use (#498) does not make the boot dump page there. */
ZTEST(cmd, test_build_config_status_worst_case_dr0)
{
	uint8_t out[51];
	size_t out_len = 0;
	bool more = true;

	reset_cfg();
	g_app_config.interval_sample = 3600;  /* yml max */
	g_app_config.interval_report = 86400; /* yml max */
	g_app_config.history_enable = true;
	g_app_config.cap_hall_left = g_app_config.cap_hall_right = true;
	g_app_config.cap_light_sensor = g_app_config.cap_barometer = true;
	g_app_config.cap_gpio_mode = APP_CONFIG_GPIO_MODE_INPUTS;
	g_app_config.cap_gpio_input_a = g_app_config.cap_gpio_input_b = APP_CONFIG_GPIO_INPUT_PULSE;
	g_app_config.cap_w1_sensors = g_app_config.cap_accelerometer = true;
	g_app_config.cap_sht = true;

	zassert_equal(app_cmd_build_config_status(out, sizeof(out), &out_len, &more), 0, "build");
	TC_PRINT("settings-info worst case: %zu B\n", out_len);
	zassert_false(more, "worst-case settings-info pages at DR0 (%zu B)", out_len);
	zassert_true(out_len <= 51, "%zu B > DR0", out_len);
}

/* sample over NFC: the device answers synchronously with the fresh telemetry
 * snapshot (Response.sample) so the phone can show the readings. */
ZTEST(cmd, test_sample_over_nfc)
{
	Response r;

	reset_cfg();
	/* seq5 sample{} (field 21, empty message). */
	handle_via(APP_CMD_TRANSPORT_NFC, "0805aa0100", &r);

	zassert_equal(r.which_body, Response_sample_tag, "expected Sample, which=%d", r.which_body);
	zassert_equal(r.seq, 5, "seq");
	zassert_true(r.body.sample.has_temperature, "snapshot temperature missing");
	zassert_equal(r.body.sample.temperature, 2345, "temperature %d", r.body.sample.temperature);
	zassert_true(r.body.sample.has_voltage, "snapshot voltage missing");
}

/* sample over LoRaWAN: the fPort-2 telemetry uplink is the answer, so no
 * fPort-85 body is emitted (out_len == 0, like force_send / req_history). */
ZTEST(cmd, test_sample_over_lrw_emits_no_body)
{
	uint8_t in[16], out[128];
	size_t in_len = unhex("0805aa0100", in, sizeof(in));
	size_t out_len = 123;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	int ret = app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, sizeof(out), &out_len,
				 &action);

	zassert_equal(ret, 0, "app_cmd_handle ret %d", ret);
	zassert_equal(out_len, 0, "LoRaWAN sample must emit no fPort-85 body, out_len=%zu",
		      out_len);
	zassert_equal(action, APP_CMD_ACTION_NONE, "no deferred action");
}

/* LoRaWAN parity: over P2P force_send and sample answer exactly as over
 * LoRaWAN -- with their telemetry uplink only, no command-port body (the P2P
 * central retires them on the next uplink by itself, proximos PN-4). */
ZTEST(cmd, test_force_send_and_sample_emit_no_body_over_p2p)
{
	uint8_t in[16], out[128];
	size_t out_len;
	enum app_cmd_action action;
	const char *cmds[] = {"080f4a00", "0810aa0100"}; /* force_send seq 15, sample seq 16 */

	for (size_t i = 0; i < ARRAY_SIZE(cmds); i++) {
		size_t in_len = unhex(cmds[i], in, sizeof(in));

		reset_cfg();
		out_len = 123;
		action = APP_CMD_ACTION_NONE;
		zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_P2P, in, in_len, out, sizeof(out),
					     &out_len, &action),
			      0, "cmd %zu ret", i);
		zassert_equal(out_len, 0, "cmd %zu: P2P must emit no body, out_len=%zu", i,
			      out_len);
		zassert_equal(action, APP_CMD_ACTION_NONE, "cmd %zu: no deferred action", i);
	}
}

/* #170: claim_token is NFC-only. app_cmd_build_info() is the
 * device-info-on-join uplink and is hardcoded to APP_CMD_TRANSPORT_LRW, so it
 * must NOT carry the token — at 18 B it pushed the Info past the EU868 DR0
 * payload budget, and an over-budget Info is dropped whole (Info has no paging
 * fields). Keeping it out is what makes the LoRaWAN Info fit at every DR. */
ZTEST(cmd, test_build_info_claim_token_omitted_over_lrw)
{
	uint8_t out[128];
	size_t out_len = 0;
	const uint8_t token[16] = {0x15, 0x8a, 0x6a, 0x5d, 0x5b, 0x54, 0xc5, 0x11,
				   0x8e, 0x62, 0xa8, 0xf4, 0xaf, 0x0d, 0xe8, 0xd2};

	reset_cfg();
	memcpy(g_app_config.claim_token, token, sizeof(token));

	bool more;
	zassert_equal(app_cmd_build_info(out, sizeof(out), &out_len, &more), 0, "build_info");
	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_false(r.body.info.has_claim_token, "claim_token must not be emitted over LoRaWAN");

	/* And the whole join Info must fit the tightest budget it can face: EU868
	 * DR0 carries 51 B of application payload. */
	zassert_true(out_len <= 51, "join Info is %zu B, over the DR0 budget", out_len);
}

/* #170: over NFC the token is still emitted once commissioned — that is now the
 * only channel a backend can learn it from. */
ZTEST(cmd, test_get_info_claim_token_present_over_nfc)
{
	uint8_t out[256];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	const uint8_t token[16] = {0x15, 0x8a, 0x6a, 0x5d, 0x5b, 0x54, 0xc5, 0x11,
				   0x8e, 0x62, 0xa8, 0xf4, 0xaf, 0x0d, 0xe8, 0xd2};
	/* seq=1, get_info (field 4, empty body) */
	const uint8_t req[] = {0x08, 0x01, 0x22, 0x00};

	reset_cfg();
	memcpy(g_app_config.claim_token, token, sizeof(token));

	int ret = app_cmd_handle(APP_CMD_TRANSPORT_NFC, req, sizeof(req), out, sizeof(out),
				 &out_len, &action);
	zassert_equal(ret, 0, "app_cmd_handle ret %d", ret);
	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_true(r.body.info.has_claim_token, "claim_token must be present over NFC");
	zassert_mem_equal(r.body.info.claim_token, token, sizeof(token), "claim_token bytes");
}

static Response decode_resp(const uint8_t *out, size_t len);
static size_t get_radio_state(enum app_cmd_transport tp, bool with_page, uint32_t page,
			      uint8_t *out, size_t cap, enum app_cmd_action *act);

/* #446: the last-downlink group of get_radio_state appears only once a downlink
 * was received. */
ZTEST(cmd, test_get_radio_state_dl_group_after_downlink)
{
	uint8_t out[256];
	enum app_cmd_action act;
	Response r;

	reset_cfg();
	r = decode_resp(out,
			get_radio_state(APP_CMD_TRANSPORT_NFC, false, 0, out, sizeof(out), &act));
	zassert_equal(r.which_body, Response_radio_state_tag, "body %d", r.which_body);
	zassert_true(r.body.radio_state.has_state, "state");
	zassert_equal(r.body.radio_state.state, Response_RadioState_State_HEALTHY, "state %d",
		      r.body.radio_state.state);
	zassert_false(r.body.radio_state.has_dl_rssi, "rssi must be absent before a downlink");

	reset_cfg();
	test_dl_valid = true;
	test_dl_rssi = -97;
	test_dl_snr = -7;
	test_dl_age_s = 3600;
	r = decode_resp(out,
			get_radio_state(APP_CMD_TRANSPORT_NFC, false, 0, out, sizeof(out), &act));
	zassert_true(r.body.radio_state.has_dl_rssi && r.body.radio_state.has_dl_age_s, "dl group");
	zassert_equal(r.body.radio_state.dl_rssi, -97, "rssi %d", r.body.radio_state.dl_rssi);
	zassert_equal(r.body.radio_state.dl_age_s, 3600, "age %u", r.body.radio_state.dl_age_s);
}

/* get_radio_state = Command 32 (tag 0x82 0x02), seq 9, optional page. */
static size_t get_radio_state(enum app_cmd_transport tp, bool with_page, uint32_t page,
			      uint8_t *out, size_t cap, enum app_cmd_action *act)
{
	uint8_t req[16] = {0x08, 0x09, 0x82, 0x02, 0x00};
	size_t req_len = 5;
	size_t out_len = 0;

	if (with_page) {
		req[4] = 2;
		req[5] = 0x08;
		req[6] = (uint8_t)page;
		req_len = 7;
	}
	*act = APP_CMD_ACTION_NONE;
	zassert_equal(app_cmd_handle(tp, req, req_len, out, cap, &out_len, act), 0,
		      "get_radio_state ret");
	return out_len;
}

/* Merge the present fields of page `in` into `acc`, failing on a field that
 * arrives twice; returns the number of fields on the page. */
static int rs_merge(Response_RadioState *acc, const Response_RadioState *in)
{
	pb_field_iter_t a, b;
	int n = 0;

	zassert_true(pb_field_iter_begin(&a, Response_RadioState_fields, acc), "iter");
	zassert_true(pb_field_iter_begin_const(&b, Response_RadioState_fields, in), "iter");
	do {
		if (*(const bool *)b.pSize) {
			zassert_false(*(bool *)a.pSize, "field %u on two pages", b.tag);
			*(bool *)a.pSize = true;
			memcpy(a.pData, b.pData, b.data_size);
			n++;
		}
	} while (pb_field_iter_next(&a) && pb_field_iter_next(&b));
	return n;
}

/* #446: over NFC the whole RadioState is one frame; over a radio at a small
 * budget it is paged field by field from one snapshot, the seq on every page,
 * every field exactly once, the downlink group never split. */
ZTEST(cmd, test_get_radio_state_nfc_one_frame_radio_paged)
{
	uint8_t out[256];
	enum app_cmd_action act;
	Response r, full;
	Response_RadioState acc = Response_RadioState_init_zero;

	reset_cfg();
	test_dl_valid = true;
	test_dl_rssi = -97;
	test_dl_snr = -7;
	test_dl_age_s = 3600;
	test_radio_full = true;

	size_t len = get_radio_state(APP_CMD_TRANSPORT_NFC, false, 0, out, sizeof(out), &act);

	full = decode_resp(out, len);
	zassert_equal(full.which_body, Response_radio_state_tag, "body %d", full.which_body);
	zassert_equal(full.seq, 9, "seq");
	zassert_equal(full.page_count, 0, "NFC: one frame");
	zassert_equal(full.body.radio_state.fcnt_up, 2334, "fcnt_up");
	zassert_equal(full.body.radio_state.ul_rssi, -58, "ul_rssi");
	zassert_equal(full.body.radio_state.join_count, 105, "join_count");

	/* LoRaWAN at 24 B (EU868-DR0-like small budget): streamed pages. */
	len = get_radio_state(APP_CMD_TRANSPORT_LRW, false, 0, out, 24, &act);
	r = decode_resp(out, len);
	zassert_equal(act, APP_CMD_ACTION_PAGE_STREAM, "must stream (act %d)", act);
	zassert_true(r.page_count > 1, "paged (%u)", r.page_count);

	uint32_t count = r.page_count;
	int fields = 0;

	for (uint32_t p = 0; p < count; p++) {
		if (p > 0) {
			zassert_equal(app_cmd_stream_next(out, 24, &len), 0, "page %u", p);
			r = decode_resp(out, len);
		}
		zassert_equal(r.which_body, Response_radio_state_tag, "page %u body", p);
		zassert_equal(r.seq, 9, "page %u seq", p);
		zassert_equal(r.page_index, p, "page index");
		const Response_RadioState *in = &r.body.radio_state;

		zassert_true(in->has_dl_rssi == in->has_dl_age_s &&
				     in->has_dl_snr == in->has_dl_age_s,
			     "page %u: downlink group split", p);
		fields += rs_merge(&acc, in);
	}
	zassert_equal(app_cmd_stream_next(out, 24, &len), -ENODATA, "stream ends");
	zassert_equal(fields, 25, "all 25 fields once (%d)", fields);
	zassert_mem_equal(&acc, &full.body.radio_state, sizeof(acc), "pages == NFC frame");
}

/* #446: at the 11 B tier the groups do not fit and are left out, single fields
 * still arrive; host paging past the end answers OUT_OF_RANGE. */
ZTEST(cmd, test_get_radio_state_small_budget_and_out_of_range)
{
	uint8_t out[256];
	enum app_cmd_action act;
	Response r;

	reset_cfg();
	test_dl_valid = true;
	test_dl_rssi = -97;
	test_dl_snr = -7;
	test_dl_age_s = 3600;
	test_radio_full = true;

	size_t len = get_radio_state(APP_CMD_TRANSPORT_LRW, false, 0, out, 11, &act);

	r = decode_resp(out, len);
	zassert_equal(r.which_body, Response_radio_state_tag, "body %d", r.which_body);
	zassert_true(r.page_count > 1, "paged");
	app_cmd_stream_cancel();

	/* NFC host paging: page 1 of a one-frame answer does not exist. */
	len = get_radio_state(APP_CMD_TRANSPORT_NFC, true, 1, out, sizeof(out), &act);
	r = decode_resp(out, len);
	zassert_equal(r.which_body, Response_error_tag, "OUT_OF_RANGE expected (%d)", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
}

/* Count Response.Info.active_alarms (field 15) entries by walking the raw
 * wire bytes, rather than via a pb_decode callback: nanopb's oneof decoder
 * memsets the whole target submessage struct -- wiping out any pre-set field
 * callback -- whenever which_body does not already match the incoming tag,
 * and Response_init_zero has already zeroed which_body by the time a caller
 * could set it, so there is no window where both survive (pb_decode.c,
 * PB_HTYPE_ONEOF case: "We memset to zero so that any callbacks are set to
 * NULL..."). A minimal wire walk sidesteps that nanopb quirk entirely. */
struct wire_field {
	uint32_t number;
	uint32_t wire_type;
	size_t content_off; /* wire_type 2 (length-delimited) only */
	size_t content_len;
	size_t next_off;
};

static bool wire_next_field(const uint8_t *buf, size_t len, size_t pos, struct wire_field *out)
{
	if (pos >= len) {
		return false;
	}

	uint32_t tag = 0;
	int shift = 0;
	while (pos < len) {
		uint8_t b = buf[pos++];
		tag |= (uint32_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80)) {
			break;
		}
	}
	out->number = tag >> 3;
	out->wire_type = tag & 0x7;

	if (out->wire_type == 2) {
		uint32_t sublen = 0;
		shift = 0;
		while (pos < len) {
			uint8_t b = buf[pos++];
			sublen |= (uint32_t)(b & 0x7f) << shift;
			shift += 7;
			if (!(b & 0x80)) {
				break;
			}
		}
		out->content_off = pos;
		out->content_len = sublen;
		pos += sublen;
	} else if (out->wire_type == 0) {
		while (pos < len && (buf[pos] & 0x80)) {
			pos++;
		}
		pos++;
	} else if (out->wire_type == 5) {
		pos += 4;
	} else if (out->wire_type == 1) {
		pos += 8;
	}
	out->next_off = pos;
	return true;
}

static size_t count_wire_field(const uint8_t *buf, size_t len, uint32_t field_no)
{
	size_t pos = 0, count = 0;
	struct wire_field f;

	while (wire_next_field(buf, len, pos, &f)) {
		if (f.number == field_no) {
			count++;
		}
		pos = f.next_off;
	}
	return count;
}

static bool find_wire_submsg(const uint8_t *buf, size_t len, uint32_t field_no,
			     const uint8_t **content, size_t *content_len)
{
	size_t pos = 0;
	struct wire_field f;

	while (wire_next_field(buf, len, pos, &f)) {
		if (f.number == field_no && f.wire_type == 2) {
			*content = buf + f.content_off;
			*content_len = f.content_len;
			return true;
		}
		pos = f.next_off;
	}
	return false;
}

static size_t count_info_active_alarms(const uint8_t *out, size_t out_len)
{
	const uint8_t *info_content;
	size_t info_len;

	zassert_true(
		find_wire_submsg(out + 1, out_len - 1, Response_info_tag, &info_content, &info_len),
		"Response.info field not found");
	return count_wire_field(info_content, info_len, 15);
}

/* Decode one encoded Response (version byte + protobuf). */
static Response decode_resp(const uint8_t *out, size_t len)
{
	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, len - 1);

	zassert_true(len >= 1 && out[0] == APP_PROTO_VERSION, "version byte");
	zassert_true(pb_decode(&is, Response_fields, &r), "Response decode failed");
	return r;
}

/* #425: walk page 0 (already in `out`) and every streamed page; check the paging
 * invariants (same seq, fixed page_count, consecutive page_index, every page <=
 * cap) and hand each page's bytes to `visit`. Returns the page count. */
static uint32_t walk_pages(const uint8_t *out, size_t len, size_t cap, uint32_t seq,
			   void (*visit)(const uint8_t *buf, size_t len, const Response *r))
{
	uint8_t buf[128];
	Response r = decode_resp(out, len);
	uint32_t count = r.page_count;

	zassert_true(len <= cap, "page 0 is %zu B > %zu", len, cap);
	zassert_true(count > 1, "expected a paged answer, page_count %u", count);
	zassert_equal(r.page_index, 0, "page 0 index %u", r.page_index);
	zassert_equal(r.seq, seq, "page 0 seq %u", r.seq);
	visit(out, len, &r);
	for (uint32_t p = 1; p < count; p++) {
		size_t n = 0;

		zassert_equal(app_cmd_stream_next(buf, cap, &n), 0, "page %u", p);
		zassert_true(n <= cap, "page %u is %zu B > %zu", p, n, cap);
		r = decode_resp(buf, n);
		zassert_equal(r.seq, seq, "seq %u on page %u", r.seq, p);
		zassert_equal(r.page_index, p, "page_index %u, want %u", r.page_index, p);
		zassert_equal(r.page_count, count, "page_count drift on page %u", p);
		visit(buf, n, &r);
	}
	size_t n = 0;
	zassert_equal(app_cmd_stream_next(buf, cap, &n), -ENODATA, "stream must end");
	return count;
}

static size_t g_seen_alarms;
static bool g_seen_serial, g_seen_battery;

static void visit_info_page(const uint8_t *buf, size_t len, const Response *r)
{
	zassert_equal(r->which_body, Response_info_tag, "Info page expected, which=%d",
		      r->which_body);
	g_seen_alarms += count_info_active_alarms(buf, len);
	g_seen_serial |= r->body.info.serial_number == 1234567890;
	g_seen_battery |= r->body.info.battery == 3300;
}

static void visit_any_page(const uint8_t *buf, size_t len, const Response *r)
{
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	ARG_UNUSED(r);
}

/* #425 (was #335 alarm trimming): an Info that does not fit the budget is paged,
 * not trimmed — every field and every active alarm arrives on some page. */
ZTEST(cmd, test_build_info_pages_instead_of_trimming)
{
	uint8_t out[256];
	size_t full_len = 0, out_len = 0;
	bool more = false;

	reset_cfg();
	g_app_config.serial_number = 1234567890;
	test_battery_v = 3.3f;
	test_battery_ret = 0;
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.3f;
	test_set_active_alarm_count(5);

	/* Plenty of room: one frame, all 5 alarms, no stream. */
	zassert_equal(app_cmd_build_info(out, sizeof(out), &full_len, &more), 0, "baseline");
	zassert_false(more, "unpaged Info must not stream");
	zassert_equal(count_info_active_alarms(out, full_len), 5, "all 5 alarms unconstrained");
	zassert_equal(decode_resp(out, full_len).page_count, 0, "unpaged: no page fields");

	/* Budgets from one byte short down to EU868 DR0: paged, nothing lost. */
	const size_t caps[] = {full_len - 1, 51};

	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		zassert_equal(app_cmd_build_info(out, caps[c], &out_len, &more), 0, "cap %zu",
			      caps[c]);
		zassert_true(more, "cap %zu: expected more pages", caps[c]);
		g_seen_alarms = 0;
		g_seen_serial = g_seen_battery = false;
		walk_pages(out, out_len, caps[c], 0, visit_info_page);
		zassert_equal(g_seen_alarms, 5, "cap %zu: %zu of 5 alarms", caps[c], g_seen_alarms);
		zassert_true(g_seen_serial && g_seen_battery, "cap %zu: field lost", caps[c]);
	}

	/* 11 B tier: fields that do not fit even alone (serial 6 B, an alarm entry)
	 * are left out — the small ones (battery, reset cause, fw) still get through,
	 * one or two per page. */
	app_cmd_set_reset_cause(0x3);
	zassert_equal(app_cmd_build_info(out, 11, &out_len, &more), 0, "11 B");
	zassert_true(more, "11 B: expected more pages");
	g_seen_alarms = 0;
	g_seen_serial = g_seen_battery = false;
	walk_pages(out, out_len, 11, 0, visit_info_page);
	zassert_true(g_seen_battery, "11 B: battery must get through");

	/* A cap too small for any single field still fails. */
	zassert_equal(app_cmd_build_info(out, 2, &out_len, &more), -EMSGSIZE, "impossible cap");
	app_cmd_set_reset_cause(0);
}

/* F13: the deferred ClockSync answer is an Info with the command's seq, so the
 * host can pair it with its request; paged, every page carries it. The boot Info
 * (app_cmd_build_info) keeps seq 0. */
ZTEST(cmd, test_build_info_seq)
{
	uint8_t out[256];
	size_t out_len = 0;
	bool more = false;

	reset_cfg();
	g_app_config.serial_number = 1234567890;
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.3f;
	test_set_active_alarm_count(5);

	zassert_equal(app_cmd_build_info_seq(25, out, sizeof(out), &out_len, &more), 0, "full");
	zassert_false(more, "unpaged");
	Response r = decode_resp(out, out_len);
	zassert_equal(r.which_body, Response_info_tag, "which=%d", r.which_body);
	zassert_equal(r.seq, 25, "seq %u", r.seq);

	zassert_equal(app_cmd_build_info(out, sizeof(out), &out_len, &more), 0, "boot");
	zassert_equal(decode_resp(out, out_len).seq, 0, "boot Info keeps seq 0");

	zassert_equal(app_cmd_build_info_seq(25, out, 51, &out_len, &more), 0, "DR0");
	zassert_true(more, "expected pages at 51 B");
	g_seen_alarms = 0;
	g_seen_serial = g_seen_battery = false;
	walk_pages(out, out_len, 51, 25, visit_info_page);
	zassert_equal(g_seen_alarms, 5, "%zu of 5 alarms", g_seen_alarms);
	test_set_active_alarm_count(0);
}

/* F12: W1Scan on an image without 1-Wire answers NOT_SUPPORTED (not in this FW),
 * not NOT_READY (bus not ready) — the tests build without CONFIG_W1. */
ZTEST(cmd, test_w1_scan_not_built)
{
	Response r;

	(void)handle("08097200", &r); /* seq 9, w1_scan{} */
	zassert_equal(r.seq, 9, "seq %u", r.seq);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_SUPPORTED, "code %d",
		      r.body.error.code);
}

ZTEST(cmd, test_deferred_actions)
{
	Response r;

	reset_cfg();
	zassert_equal(handle("08043200", &r), APP_CMD_ACTION_SETTINGS_SAVE, "settings_save");
	zassert_equal(r.which_body, Response_ack_tag, "save acks");

	zassert_equal(handle("08083a00", &r), APP_CMD_ACTION_REBOOT, "reboot");
}

/* device_reset (field 8, same wire id as the old, single factory_reset,
 * renamed #299) is nfc/shell only (#340 L12): it was reachable over LoRaWAN
 * and the vendor channel with no transport guard at all (the generator's
 * "omitted transports: = all transports" rule), letting any device with a
 * valid LoRaWAN session have its whole non-LRW config silently wiped by a
 * single crafted downlink. Same session-destruction argument as
 * factory_reset below (a downlink triggering a config-wiping reset could
 * never confirm its own delivery), applied here too. */
ZTEST(cmd, test_device_reset_nfc_shell_only)
{
	Response r;

	reset_cfg();
	zassert_equal(handle("08094200", &r), APP_CMD_ACTION_NONE,
		      "device_reset rejected over lrw");
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);

	reset_cfg();
	zassert_equal(handle_via(APP_CMD_TRANSPORT_VENDOR, "08094200", &r), APP_CMD_ACTION_NONE,
		      "device_reset rejected over vendor");
	zassert_equal(r.which_body, Response_error_tag, "vendor should error (which=%d)",
		      r.which_body);

	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_NFC, "08094200", &r);
	zassert_equal(a, APP_CMD_ACTION_DEVICE_RESET, "device_reset over nfc");
	zassert_equal(r.which_body, Response_ack_tag, "device_reset acks (which=%d)", r.which_body);
}

/* Security review R-3 / C-1: lrw_reset wipes the OTAA DevNonce and
 * calibration mode uplinks under public ABP keys, so neither lrw_reset,
 * enter_calibration nor SetParam.application.calibration is accepted over a
 * radio; NFC (and the shell) still are. */
ZTEST(cmd, test_lrw_reset_and_calibration_not_over_radio)
{
	static const enum app_cmd_transport radio[] = {APP_CMD_TRANSPORT_LRW,
						       APP_CMD_TRANSPORT_P2P};
	Response r;

	for (size_t i = 0; i < ARRAY_SIZE(radio); i++) {
		/* lrw_reset (field 16) and enter_calibration (field 18), seq=1. */
		reset_cfg();
		zassert_equal(handle_via(radio[i], "0801820100", &r), APP_CMD_ACTION_NONE,
			      "lrw_reset acted over radio %d", radio[i]);
		zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
			      r.body.error.code);
		reset_cfg();
		zassert_equal(handle_via(radio[i], "0801920100", &r), APP_CMD_ACTION_NONE,
			      "enter_calibration acted over radio %d", radio[i]);
		zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);

		/* set_param{application{calibration=true}} */
		reset_cfg();
		g_app_config.calibration = false;
		handle_via(radio[i], "0801120412020801", &r);
		zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
		zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "code %d",
			      r.body.error.code);
		zassert_false(g_app_config.calibration, "calibration written over radio");
	}

	reset_cfg();
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "0801820100", &r), APP_CMD_ACTION_LRW_RESET,
		      "lrw_reset over nfc");
	reset_cfg();
	g_app_config.calibration = false;
	handle_via(APP_CMD_TRANSPORT_NFC, "0801120412020801", &r);
	zassert_equal(r.which_body, Response_ack_tag, "nfc set_param acks (which=%d)",
		      r.which_body);
	zassert_true(g_app_config.calibration, "calibration over nfc");
	g_app_config.calibration = false;
}

/* enter_calibration.duration (minutes, this run only): 0/absent = stored
 * calibration_duration, 1..840 kept as calibration_once, above = OUT_OF_RANGE. */
ZTEST(cmd, test_enter_calibration_duration)
{
#if defined(CONFIG_APP_CALIBRATION)
	Response r;

	reset_cfg();
	app_config()->calibration_once = 7;
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "0801920100", &r),
		      APP_CMD_ACTION_ENTER_CALIBRATION, "no duration");
	zassert_equal(app_config()->calibration_once, 0, "absent = stored");

	reset_cfg();
	/* duration = 1 */
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "08019201020801", &r),
		      APP_CMD_ACTION_ENTER_CALIBRATION, "1 min");
	zassert_equal(app_config()->calibration_once, 1, "once=%d", app_config()->calibration_once);

	reset_cfg();
	app_config()->calibration_duration = 120;
	/* duration = 840 (0x348 -> c8 06) */
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "080192010308c806", &r),
		      APP_CMD_ACTION_ENTER_CALIBRATION, "840 min");
	zassert_equal(app_config()->calibration_once, 840, "once=%d",
		      app_config()->calibration_once);
	zassert_equal(app_config()->calibration_duration, 120, "stored value untouched");

	reset_cfg();
	/* duration = 841 (c9 06) */
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "080192010308c906", &r),
		      APP_CMD_ACTION_NONE, "841 min");
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
	zassert_equal(app_config()->calibration_once, 0, "not stored on error");
#else
	ztest_test_skip();
#endif
}

/* factory_reset (field 23, NEW #299 tier — narrower than device_reset above, a
 * different command/id, not a renumbering of it) is nfc/shell only: a LoRaWAN
 * downlink triggering it would destroy the very session/keys carrying it, so
 * it could never even confirm delivery. */
ZTEST(cmd, test_factory_reset_nfc_shell_only)
{
	Response r;

	reset_cfg();
	zassert_equal(handle("080aba0100", &r), APP_CMD_ACTION_NONE,
		      "factory_reset rejected over lrw");
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);

	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_NFC, "080aba0100", &r);
	zassert_equal(a, APP_CMD_ACTION_FACTORY_RESET, "factory_reset over nfc");
	zassert_equal(r.which_body, Response_ack_tag, "factory_reset acks (which=%d)",
		      r.which_body);
}

/* A Command that fails to decode keeps its seq in the BAD_REQUEST when the seq
 * is readable before the damage, so the host can pair the error with its
 * request; without a readable seq the answer has seq 0. */
ZTEST(cmd, test_bad_request_keeps_seq)
{
	Response r;

	/* seq 123 set_param whose alarm blob has one byte too many (HIL typo). */
	handle("087b12172a1342110300010000000000000000484200000000003001", &r);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	zassert_equal(r.seq, 123, "seq %u", r.seq);

	/* A truncated frame: seq 45, then a length that runs past the end. */
	handle("082d12ff", &r);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	zassert_equal(r.seq, 45, "seq %u", r.seq);

	/* Garbage with no readable seq: seq 0. */
	handle("ff", &r);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	zassert_equal(r.seq, 0, "seq %u", r.seq);
}

/* #299 set_secret_key (field 24): nfc/shell only (rejected over lrw, like
 * force_send/req_history are rejected the other way in
 * test_lrw_only_commands_rejected_over_nfc); applies the new key to staging
 * immediately and defers the persist+reboot (#322 — the reboot is what makes the
 * new key live, since the NFC channel authenticates from g_app_config); missing
 * key -> BAD_REQUEST, no action; all-zero key -> BAD_REQUEST, no action (#322). */
ZTEST(cmd, test_set_secret_key)
{
	Response r;
	uint8_t expect_key[16];

	memset(expect_key, 0x11, sizeof(expect_key));

	reset_cfg();
	zassert_equal(handle("080bc201120a1011111111111111111111111111111111", &r),
		      APP_CMD_ACTION_NONE, "set_secret_key rejected over lrw");
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);

	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_NFC,
					   "080bc201120a1011111111111111111111111111111111", &r);
	zassert_equal(a, APP_CMD_ACTION_SECRET_KEY_SAVE, "set_secret_key over nfc");
	zassert_equal(r.which_body, Response_ack_tag, "set_secret_key acks (which=%d)",
		      r.which_body);
	zassert_mem_equal(g_app_config.secret_key, expect_key, sizeof(expect_key),
			  "secret_key not applied to staging");

	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_NFC, "080cc20100", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "missing key: no action");
	zassert_equal(r.which_body, Response_error_tag, "missing key should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);

	/* #322: an all-zero key is the "unprovisioned" sentinel that makes
	 * key_is_provisioned() refuse the encrypted NFC channel outright — accepting
	 * it would lock the caller out of the channel it just used (and, now that the
	 * deferred action reboots, immediately). Rejected, key left untouched. */
	uint8_t keep_key[16];
	memset(keep_key, 0x22, sizeof(keep_key));

	reset_cfg();
	memcpy(g_app_config.secret_key, keep_key, sizeof(keep_key));
	a = handle_via(APP_CMD_TRANSPORT_NFC, "080dc201120a1000000000000000000000000000000000", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "zero key: no action");
	zassert_equal(r.which_body, Response_error_tag, "zero key should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	/* seq echoed back proves the frame decoded and the handler rejected it, rather
	 * than a malformed frame failing to decode into the same BAD_REQUEST. */
	zassert_equal(r.seq, 13, "seq %u", r.seq);
	zassert_mem_equal(g_app_config.secret_key, keep_key, sizeof(keep_key),
			  "zero key must not overwrite the current secret_key");
}

/* #308/#415 claim_done (field 25, ex-clm_ack): nfc/shell only (rejected over
 * lrw, like factory_reset/set_secret_key above). The actual latch transition
 * lives in app_nfc.c (covered by tests/nfc_hw); here we only confirm the command
 * reaches app_nfc_claim_done() and acks, via the stub call counter
 * (g_claim_done_calls). Wire id 25 is unchanged by the rename, so the vectors
 * are byte-identical to the old clm_ack ones. */
ZTEST(cmd, test_claim_done)
{
	Response r;

	reset_cfg();
	zassert_equal(handle("080cca0100", &r), APP_CMD_ACTION_NONE,
		      "claim_done rejected over lrw");
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
	zassert_equal(g_claim_done_calls, 0, "must not call app_nfc_claim_done over lrw");

	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_NFC, "080cca0100", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "claim_done over nfc: no deferred action");
	zassert_equal(r.which_body, Response_ack_tag, "claim_done acks (which=%d)", r.which_body);
	zassert_equal(g_claim_done_calls, 1, "app_nfc_claim_done called exactly once");
}

/* #351/#415/#471 claim_active (field 27, ex-clm_rearm): nfc/shell only (rejected
 * over lrw, same pattern as claim_done/set_secret_key above). Every case defers
 * APP_CMD_ACTION_CLAIM_ACTIVE_SAVE the same way (restart-style: the answer is
 * delivered first, then main.c saves, flips the latch and reboots) and answers
 * Response.claim_info with the token that holds after the reboot: a non-zero
 * new_claim_token replaces it, otherwise the stored token is kept, and when none
 * is stored (vendor_reset wiped it) a new one comes from the CSPRNG. */
static bool buffer_is_zero_test(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != 0) {
			return false;
		}
	}
	return true;
}

static void expect_claim_info(const Response *r, const uint8_t *token)
{
	zassert_equal(r->which_body, Response_claim_info_tag,
		      "claim_active answers claim_info (%d)", r->which_body);
	zassert_equal(r->body.claim_info.serial_number, g_app_config.serial_number, "serial");
	zassert_mem_equal(r->body.claim_info.claim_token, token, 16, "claim_info token");
	zassert_mem_equal(g_app_config.claim_token, token, 16, "staged token");
}

ZTEST(cmd, test_claim_active)
{
	Response r;
	uint8_t token[16];
	uint8_t zero[16] = {0};

	reset_cfg();
	zassert_equal(handle("080dda0100", &r), APP_CMD_ACTION_NONE,
		      "claim_active rejected over lrw");
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
	zassert_mem_equal(g_app_config.claim_token, zero, sizeof(zero),
			  "a rejected claim_active must not generate a token");

	/* Stored token kept. */
	reset_cfg();
	g_app_config.serial_number = 2162190413U;
	memset(g_app_config.claim_token, 0x22, sizeof(g_app_config.claim_token));
	memset(token, 0x22, sizeof(token));
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_NFC, "080dda0100", &r);
	zassert_equal(a, APP_CMD_ACTION_CLAIM_ACTIVE_SAVE,
		      "claim_active without token also defers save+reboot");
	expect_claim_info(&r, token);
	zassert_equal(g_claim_active_calls, 0,
		      "app_nfc_claim_active must NOT run synchronously in the handler");

	/* new_claim_token replaces the stored one. */
	a = handle_via(APP_CMD_TRANSPORT_NFC, "080eda01120a1033333333333333333333333333333333", &r);
	zassert_equal(a, APP_CMD_ACTION_CLAIM_ACTIVE_SAVE,
		      "claim_active with token defers save+reboot");
	memset(token, 0x33, sizeof(token));
	expect_claim_info(&r, token);
	zassert_equal(g_claim_active_calls, 0,
		      "app_nfc_claim_active must NOT run synchronously when staging a new token");

	/* No stored token (after vendor_reset): a fresh one is generated. */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_NFC, "080dda0100", &r);
	zassert_equal(a, APP_CMD_ACTION_CLAIM_ACTIVE_SAVE, "generated token defers save+reboot");
	zassert_false(buffer_is_zero_test(g_app_config.claim_token, 16),
		      "a token must be generated when none is stored");
	memcpy(token, g_app_config.claim_token, sizeof(token));
	expect_claim_info(&r, token);

	/* A second generation differs from the first. */
	reset_cfg();
	(void)handle_via(APP_CMD_TRANSPORT_NFC, "080dda0100", &r);
	zassert_true(memcmp(g_app_config.claim_token, token, sizeof(token)) != 0,
		     "two generated tokens must differ");
}

/* #338 buzzer_play (field 28): lrw/nfc only (rejected over shell, like
 * clock_sync is radio/nfc-only too). app_cmd never validates
 * `kind` itself — it forwards the raw id to app_buzzer_play_repeating()
 * unchanged (stubbed here) and only turns -ENOENT into BAD_REQUEST; repeat_s
 * is the one field app_cmd DOES range-check (0-999) before forwarding. */
ZTEST(cmd, test_buzzer_play)
{
	Response r;

	/* seq1 buzzer_play{kind=2 (warning), repeat_s=15} over lrw -> forwarded
	 * as-is, acks. */
	reset_cfg();
	enum app_cmd_action a = handle("0801e201040802100f", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_ack_tag, "buzzer_play acks (which=%d)", r.which_body);
	zassert_equal(g_buzzer_play_calls, 1, "app_buzzer_play_repeating called exactly once");
	zassert_equal(g_buzzer_play_last_kind, 2, "kind not forwarded (%d)",
		      g_buzzer_play_last_kind);
	zassert_equal(g_buzzer_play_last_repeat_s, 15, "repeat_s not forwarded (%d)",
		      g_buzzer_play_last_repeat_s);

	/* kind=0 (the stop request) is forwarded like any other id — the
	 * dispatch layer does not special-case it; app_buzzer.c decides it
	 * means "silence + cancel repeat". */
	reset_cfg();
	a = handle("0801e201020800", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_ack_tag, "stop acks (which=%d)", r.which_body);
	zassert_equal(g_buzzer_play_calls, 1, "app_buzzer_play_repeating called for stop");
	zassert_equal(g_buzzer_play_last_kind, 0, "kind 0 not forwarded (%d)",
		      g_buzzer_play_last_kind);

	/* repeat_s=1000 (over the 0-999 range) -> BAD_REQUEST, never reaches
	 * app_buzzer.c. */
	reset_cfg();
	a = handle("0801e20105080110e807", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_error_tag, "out-of-range repeat_s -> error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	zassert_equal(g_buzzer_play_calls, 0, "must not call app_buzzer_play_repeating");

	/* kind=5 (reserved/unassigned) -> app_buzzer.c (stubbed) rejects with
	 * -ENOENT, app_cmd turns that into BAD_REQUEST. */
	reset_cfg();
	test_buzzer_play_ret = -ENOENT;
	a = handle("0801e201020805", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_error_tag, "unknown kind -> error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	zassert_equal(g_buzzer_play_calls, 1, "app_buzzer_play_repeating still called once");

	/* Rejected over shell (not in [lrw, nfc]). */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_SHELL_DEBUG, "0801e201040802100f", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "buzzer_play rejected over shell");
	zassert_equal(r.which_body, Response_error_tag, "shell should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
	zassert_equal(g_buzzer_play_calls, 0, "must not call app_buzzer_play_repeating over shell");
}

/* #316: vendor_reset is a generic Command reachable ONLY over the vendor
 * transport (NFC hio.stck:vnd). Its body reuses SetSecretKey (field 26 — 25 was
 * taken by claim_done, ex-clm_ack, #308) — the replacement secret_key, mandatory because
 * vendor_reset zeroes the old one. The handler stages the key + defers
 * APP_CMD_ACTION_VENDOR_RESET; a missing key is BAD_REQUEST (checked before the
 * allow gate). */
ZTEST(cmd, test_vendor_reset_command)
{
	Response r;
	uint8_t expect_key[16];

	memset(expect_key, 0x22, sizeof(expect_key));

	reset_cfg();
	g_app_config.vendor_reset_allow = true;
	/* seq1 vendor_reset{ key = 16x0x22 } */
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_VENDOR,
					   "0801d201120a1022222222222222222222222222222222", &r);
	zassert_equal(a, APP_CMD_ACTION_VENDOR_RESET, "vendor_reset over vendor acts");
	zassert_equal(r.which_body, Response_ack_tag, "vendor_reset acks (which=%d)", r.which_body);
	zassert_mem_equal(app_cmd_take_pending_vendor_secret_key(), expect_key, sizeof(expect_key),
			  "replacement key not staged");

	reset_cfg();
	g_app_config.vendor_reset_allow = true;
	/* seq2 vendor_reset{} — no key */
	a = handle_via(APP_CMD_TRANSPORT_VENDOR, "0802d20100", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "missing key: no action");
	zassert_equal(r.which_body, Response_error_tag, "missing key should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
}

/* #385: an all-zero replacement key is rejected synchronously (BAD_REQUEST, no
 * action staged) instead of Ack'ing and letting app_settings_vendor_reset()'s
 * own key_is_set() check silently no-op the deferred reset later — mirrors
 * set_secret_key's existing zero-key rejection (test_set_secret_key_command's
 * sibling check, same buffer_is_zero() bar). */
ZTEST(cmd, test_vendor_reset_rejects_zero_key)
{
	Response r;

	reset_cfg();
	g_app_config.vendor_reset_allow = true;
	/* seq1 vendor_reset{ key = 16x0x00 } */
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_VENDOR,
					   "0801d201120a1000000000000000000000000000000000", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "zero key: no action staged");
	zassert_equal(r.which_body, Response_error_tag, "zero key should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
}

/* #316 Option A: the vendor_reset Command still honors vendor_reset_allow — when
 * false it is refused with NOT_READY (immediate feedback, not a silent no-op). The
 * vendor re-enables it via a vendor-channel set_param (test_vendor_reset_allow_
 * write_gate) and then vendor_reset succeeds. */
ZTEST(cmd, test_vendor_reset_gated_by_allow)
{
	Response r;

	reset_cfg(); /* vendor_reset_allow = false */
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_VENDOR,
					   "0801d201120a1022222222222222222222222222222222", &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "disabled: no action");
	zassert_equal(r.which_body, Response_error_tag, "disabled should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
}

/* #316: vendor_reset (transports:[vendor]) is rejected on every other transport by
 * the generated dispatch guard, before the handler runs. */
ZTEST(cmd, test_vendor_reset_rejected_off_vendor)
{
	Response r;
	const char *hex = "0801d201120a1022222222222222222222222222222222";

	reset_cfg();
	g_app_config.vendor_reset_allow = true;
	zassert_equal(handle_via(APP_CMD_TRANSPORT_LRW, hex, &r), APP_CMD_ACTION_NONE,
		      "vendor_reset rejected over lrw");
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);

	reset_cfg();
	g_app_config.vendor_reset_allow = true;
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, hex, &r), APP_CMD_ACTION_NONE,
		      "vendor_reset rejected over nfc");
	zassert_equal(r.which_body, Response_error_tag, "nfc should error (which=%d)",
		      r.which_body);
}

/* #316: set_secret_key gains the vendor transport ([nfc, shell, vendor]) so the
 * vendor can rotate the key over hio.stck:vnd (authenticated by vendor_token). */
ZTEST(cmd, test_set_secret_key_over_vendor)
{
	Response r;
	uint8_t expect_key[16];

	memset(expect_key, 0x11, sizeof(expect_key));

	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_VENDOR,
					   "080bc201120a1011111111111111111111111111111111", &r);
	zassert_equal(a, APP_CMD_ACTION_SECRET_KEY_SAVE, "set_secret_key over vendor");
	zassert_equal(r.which_body, Response_ack_tag, "set_secret_key acks (which=%d)",
		      r.which_body);
	zassert_mem_equal(g_app_config.secret_key, expect_key, sizeof(expect_key),
			  "secret_key not applied to staging");
}

/* #316: vendor_reset_allow is writable ONLY over the vendor transport, and the
 * write is never gated on its current value (recovery from false must always
 * succeed). Over lrw/nfc it is NOT_WRITABLE with fault_field 207 (application
 * group *100 + tag 7) and the batch rolls back. */
ZTEST(cmd, test_vendor_reset_allow_write_gate)
{
	Response r;
	/* seq1 set_param{ application{ vendor_reset_allow = true } } */
	const char *hex = "0801120412023801";

	/* vendor: false -> true always succeeds (no current-value check). */
	reset_cfg();
	g_app_config.vendor_reset_allow = false;
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_VENDOR, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_ack_tag, "vendor write acks (which=%d)", r.which_body);
	zassert_true(g_app_config.vendor_reset_allow, "vendor set_param did not flip false->true");

	/* lrw: rejected as NOT_WRITABLE, nothing applied. */
	reset_cfg();
	g_app_config.vendor_reset_allow = false;
	handle_via(APP_CMD_TRANSPORT_LRW, hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 207, "fault_field %u (want 207)",
		      r.body.error.fault_field);
	zassert_false(g_app_config.vendor_reset_allow, "lrw write applied despite gate");

	/* nfc: also rejected — writable is vendor-only. */
	reset_cfg();
	g_app_config.vendor_reset_allow = false;
	handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "nfc should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "code %d",
		      r.body.error.code);
	zassert_false(g_app_config.vendor_reset_allow, "nfc write applied despite gate");
}

/* F-1: lrw_join (proto_id 17) / lrw_reset (16) must be rejected with NOT_READY
 * while unsaved LoRaWAN staging changes exist — otherwise the (re)join would
 * silently use the OLD credentials while GetParam already echoes the NEW ones.
 * With clean staging they fire their deferred actions as before. */
ZTEST(cmd, test_lrw_join_rejected_when_staging_dirty)
{
	Response r;

	reset_cfg();
	zassert_equal(handle("08018a0100", &r), APP_CMD_ACTION_LRW_JOIN, "clean join acts");
	zassert_equal(r.which_body, Response_ack_tag, "clean join acks");
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "0801820100", &r), APP_CMD_ACTION_LRW_RESET,
		      "clean reset acts");

	reset_cfg();
	test_set_lrw_dirty(true);
	zassert_equal(handle("08018a0100", &r), APP_CMD_ACTION_NONE, "dirty join no action");
	zassert_equal(r.which_body, Response_error_tag, "dirty join errors (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
	zassert_equal(handle_via(APP_CMD_TRANSPORT_NFC, "0801820100", &r), APP_CMD_ACTION_NONE,
		      "dirty reset no action");
	zassert_equal(r.which_body, Response_error_tag, "dirty reset errors");
}

/* force_send / req_history answer only via a LoRaWAN uplink, so over NFC they
 * must be rejected with an Error (NOT_READY) rather than firing a side effect
 * the NFC caller can never observe. (clock_sync is NOT here — it runs over NFC,
 * see test_clock_sync_over_nfc.) */
ZTEST(cmd, test_lrw_only_commands_rejected_over_nfc)
{
	Response r;

	/* force_send (field 9, empty body) — seq=6. */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "08064a00", &r);
	zassert_equal(r.which_body, Response_error_tag, "force_send/NFC should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);

	/* req_history (field 11) — seq=7, empty window. */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "08075a00", &r);
	zassert_equal(r.which_body, Response_error_tag, "req_history/NFC should error (which=%d)",
		      r.which_body);
}

/* #592: ReqHistory.priority reaches the replay; absent / 0 = default. */
ZTEST(cmd, test_req_history_priority)
{
	Response r;

	reset_cfg();
	test_history_replay_start_ret = 0;
	g_history_replay_priority = -1;
	(void)handle_via_maybe_silent(APP_CMD_TRANSPORT_LRW, "08075a022801", &r);
	zassert_equal(g_history_replay_priority, 1);
	(void)handle_via_maybe_silent(APP_CMD_TRANSPORT_LRW, "08075a022800", &r);
	zassert_equal(g_history_replay_priority, 0);
	(void)handle_via_maybe_silent(APP_CMD_TRANSPORT_LRW, "08075a00", &r);
	zassert_equal(g_history_replay_priority, 0);
	(void)handle_via_maybe_silent(APP_CMD_TRANSPORT_LRW, "08075a022805", &r);
	zassert_equal(g_history_replay_priority, 1, "values above 1 act as 1");
}

/* req_history is answered by streaming the window back as N HistoryFrame
 * uplinks, on either radio (the transport allow-list is [lrw, p2p]); the one
 * replay lives in app_radio (doc/plan/460 F3c). */
static void req_history_over(enum app_cmd_transport tp)
{
	Response r;

	/* A stream was started: the first HistoryFrame IS the reply, so the
	 * response body must stay unset (which_body == 0) rather than add a
	 * redundant Ack the host would have to ignore. */
	reset_cfg();
	g_history_replay_start_calls = 0;
	test_history_replay_start_ret = 0;
	size_t emitted = handle_via_maybe_silent(tp, "08075a00", &r);

	zassert_equal(g_history_replay_start_calls, 1, "no replay started (calls=%d)",
		      g_history_replay_start_calls);
	zassert_equal(g_history_replay_start_seq, 7u, "the stream must answer the request seq");
	zassert_equal(emitted, 0,
		      "a started replay must emit nothing -- the first HistoryFrame is the reply, "
		      "and an extra Ack would cost a second uplink (emitted %zu B)",
		      emitted);
	zassert_equal(r.which_body, 0, "no response body (which=%d)", r.which_body);

	/* Nothing in the window, or the link down: the host still needs a
	 * definitive answer. */
	const int none[] = {-ENODATA, -EAGAIN};

	for (size_t i = 0; i < ARRAY_SIZE(none); i++) {
		reset_cfg();
		g_history_replay_start_calls = 0;
		test_history_replay_start_ret = none[i];
		handle_via(tp, "08075a00", &r);
		zassert_equal(g_history_replay_start_calls, 1, "the handler should have tried");
		zassert_equal(r.which_body, Response_error_tag, "expected an Error (which=%d)",
			      r.which_body);
		zassert_equal(r.body.error.code, Response_Error_Code_HISTORY_UNAVAILABLE, "code %d",
			      r.body.error.code);
		/* Over LoRaWAN only the code survives (#409 3a). */
		zassert_str_equal(r.body.error.detail,
				  tp == APP_CMD_TRANSPORT_LRW ? "" : "no records", "message `%s`",
				  r.body.error.detail);
	}

	/* Records exist, but not one fits the budget: the host retries at a
	 * higher DR (#409 3f). */
	reset_cfg();
	test_history_replay_start_ret = -EMSGSIZE;
	handle_via(tp, "08075a00", &r);
	zassert_equal(r.which_body, Response_error_tag, "expected an Error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BUDGET_TOO_SMALL, "code %d",
		      r.body.error.code);
}

ZTEST(cmd, test_req_history_over_lrw_starts_a_replay)
{
	req_history_over(APP_CMD_TRANSPORT_LRW);
}

ZTEST(cmd, test_req_history_over_p2p_starts_a_replay)
{
	req_history_over(APP_CMD_TRANSPORT_P2P);
}

/* #554: req_history by record sequence replays the ordinal ranges the 7-bit
 * seqs resolve to (merged, ascending); a bad seq/count is OUT_OF_RANGE, odd
 * ranges BAD_REQUEST; nothing stored answers an empty HistoryFrame naming the
 * oldest stored record, an empty store HISTORY_UNAVAILABLE. */
ZTEST(cmd, test_req_history_by_seq)
{
	Response r;

	reset_cfg();
	test_hist_first = 100;
	test_hist_end = 300; /* newest 299 = seq 0x2B */
	g_history_replay_start_calls = 0;
	g_history_replay_ranges_calls = 0;
	test_history_replay_start_ret = 0;

	/* ranges [125, 4]: newest seq 125 is ord 253 */
	size_t emitted = handle_via_maybe_silent(APP_CMD_TRANSPORT_LRW, "08075a041a027d04", &r);

	zassert_equal(emitted, 0, "the stream is the answer");
	zassert_equal(g_history_replay_start_calls, 0, "not a time-window replay");
	zassert_equal(g_history_replay_ranges_calls, 1);
	zassert_equal(g_history_replay_nranges, 1);
	zassert_equal(g_history_replay_ranges[0].start, 253u);
	zassert_equal(g_history_replay_ranges[0].end, 257u);
	zassert_equal(g_history_replay_start_seq, 7u);

	/* seqs [125, 126, 5, 0]: 253+254 merge, 256 touches them, 261 apart */
	g_history_replay_ranges_calls = 0;
	(void)handle_via_maybe_silent(APP_CMD_TRANSPORT_LRW, "08075a0622047d7e0500", &r);
	zassert_equal(g_history_replay_ranges_calls, 1);
	zassert_equal(g_history_replay_nranges, 3, "n %zu", g_history_replay_nranges);
	zassert_equal(g_history_replay_ranges[0].start, 253u);
	zassert_equal(g_history_replay_ranges[0].end, 255u);
	zassert_equal(g_history_replay_ranges[1].start, 256u);
	zassert_equal(g_history_replay_ranges[1].end, 257u);
	zassert_equal(g_history_replay_ranges[2].start, 261u);
	zassert_equal(g_history_replay_ranges[2].end, 262u);

	/* seqs [200]: out of range. */
	handle_via(APP_CMD_TRANSPORT_LRW, "08075a042202c801", &r);
	zassert_equal(r.which_body, Response_error_tag);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);

	/* ranges [5]: not a pair. */
	handle_via(APP_CMD_TRANSPORT_LRW, "08075a031a0105", &r);
	zassert_equal(r.which_body, Response_error_tag);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST);

	/* seqs [111] = ord 239, already overwritten (oldest is 250). */
	test_hist_first = 250;
	g_history_replay_ranges_calls = 0;
	handle_via(APP_CMD_TRANSPORT_LRW, "08075a0322016f", &r);
	zassert_equal(g_history_replay_ranges_calls, 0);
	zassert_equal(r.which_body, Response_history_frame_tag, "body %d", r.which_body);
	zassert_true(r.body.history_frame.has_oldest_ord);
	zassert_equal(r.body.history_frame.oldest_ord, 250u);

	/* Empty history: unavailable. */
	test_hist_end = test_hist_first;
	handle_via(APP_CMD_TRANSPORT_LRW, "08075a03220105", &r);
	zassert_equal(g_history_replay_ranges_calls, 0);
	zassert_equal(r.which_body, Response_error_tag);
	zassert_equal(r.body.error.code, Response_Error_Code_HISTORY_UNAVAILABLE);
}

/* The allow-list widened to [lrw, p2p] — not to everything. NFC must still be
 * refused by the generated dispatch, before the handler is reached. */
ZTEST(cmd, test_req_history_still_rejected_over_nfc)
{
	Response r;

	reset_cfg();
	g_history_replay_start_calls = 0;
	test_history_replay_start_ret = 0;
	handle_via(APP_CMD_TRANSPORT_NFC, "08075a00", &r);
	zassert_equal(g_history_replay_start_calls, 0,
		      "the dispatch guard must refuse before the handler runs");
	zassert_equal(r.which_body, Response_error_tag, "expected an Error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
	zassert_str_equal(r.body.error.detail, "transport not allowed", "message `%s`",
			  r.body.error.detail);
}

/* #107: clock_sync carrying unix_time sets the RTC directly (NFC time bootstrap).
 * A bare clock_sync over NFC just acks here — there is no LoRaWAN in this build
 * to query for network time. */
ZTEST(cmd, test_clock_sync_over_nfc)
{
	Response r;

	/* clock_sync{ unix_time = 1735689600 } over NFC -> sets the RTC, answers Info. */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "0801620608808bd2bb06", &r);
	zassert_equal(r.which_body, Response_info_tag, "clock_sync+unix/NFC -> Info (which=%d)",
		      r.which_body);
	zassert_equal(test_clock_unix, 1735689600u, "RTC not set (%u)", test_clock_unix);
	zassert_equal(r.body.info.unix_time, 1735689600u, "Info.unix_time %u",
		      r.body.info.unix_time);

	/* Out-of-range epoch (unix_time = 1) -> BAD_REQUEST, RTC left untouched. */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "080162020801", &r);
	zassert_equal(r.which_body, Response_error_tag, "bad epoch -> error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "code %d",
		      r.body.error.code);
	zassert_false(test_clock_has, "RTC must stay unset after a rejected epoch");

	/* #494 HIL: the window ends a year before the RTC's 2-digit year rolls
	 * over. 2098-12-31 23:59:59 is the last accepted second; 2099-01-01 and
	 * 2099-12-31 23:59:59 (which froze the calendar on HW) are rejected. */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "0801620608ffc694950f", &r);
	zassert_equal(r.which_body, Response_info_tag, "last second -> Info (which=%d)",
		      r.which_body);
	zassert_equal(test_clock_unix, 4070908799u, "RTC not set (%u)", test_clock_unix);

	static const char *const too_late[] = {"080162060880c794950f", "0801620608ffad99a40f"};

	for (size_t i = 0; i < ARRAY_SIZE(too_late); i++) {
		reset_cfg();
		handle_via(APP_CMD_TRANSPORT_NFC, too_late[i], &r);
		zassert_equal(r.which_body, Response_error_tag, "[%zu] -> error (which=%d)", i,
			      r.which_body);
		zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "[%zu] code %d",
			      i, r.body.error.code);
		zassert_false(test_clock_has, "[%zu] RTC must stay unset", i);
	}

	/* Bare clock_sync over NFC (no unix_time, seq=5) just acks (no network). */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "08056200", &r);
	zassert_equal(r.which_body, Response_ack_tag, "bare clock_sync/NFC -> ack (which=%d)",
		      r.which_body);
}

/* Three columns: two motherboard channels and one W1 slot 0 channel (#430),
 * so the frame carries both `channels` and `w1_types`. */
static const struct app_history_layout layout3 = {
	.count = 3,
	.channels = {0x00, 0x01, 0x00 | (1 << 5)},
	.w1_types = {2, 0, 0, 0},
	.has_w1 = true,
};

/* #89: a fully-populated history frame (48 samples, synced 5-byte t0) must fit
 * the staging buffer. The pre-fix 64-byte buffer overflowed (~68 B encoded),
 * killing replay silently on DR3+. */
ZTEST(cmd, test_history_frame_full_fits_buffer)
{
	uint8_t samples[48];
	uint8_t out[APP_CMD_HISTORY_FRAME_BUF_SIZE];
	size_t out_len = 0;

	memset(samples, 0xAB, sizeof(samples));
	int ret = app_cmd_build_history_frame(
		/*seq*/ 200, /*idx*/ 200, /*count*/ 200,
		/*t0*/ 1770000000u, /*first_ord*/ 300, NULL, &layout3, /*interval*/ 900,
		/*time_synced*/ true, samples, sizeof(samples), out, sizeof(out), &out_len);
	zassert_equal(ret, 0, "full frame did not fit (ret %d)", ret);
	zassert_true(out_len <= sizeof(out), "out_len %zu overflows", out_len);

	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_equal(r.which_body, Response_history_frame_tag, "expected HistoryFrame");
	zassert_equal(r.body.history_frame.samples.size, 48, "sample count");
	zassert_true(r.body.history_frame.has_time_synced, "time_synced must be present");
	zassert_true(r.body.history_frame.time_synced, "time_synced should be true");
	zassert_equal(r.body.history_frame.present, 0x7, "present = one bit per column");
	zassert_equal(r.body.history_frame.channels.size, 3, "channels count");
	zassert_mem_equal(r.body.history_frame.channels.bytes, layout3.channels, 3, "channels");
	zassert_mem_equal(r.body.history_frame.w1_types, layout3.w1_types, 4, "w1_types");
	zassert_true(r.body.history_frame.has_first_ord, "first_ord must be present (#554)");
	zassert_equal(r.body.history_frame.first_ord, 300, "first_ord");
}

/* The capacity helper must be exact: a frame built with `cap` samples fits the
 * given out_cap, and one more byte does not. */
ZTEST(cmd, test_history_sample_capacity_is_exact)
{
	uint8_t samples[APP_CMD_HISTORY_FRAME_BUF_SIZE];
	uint8_t out[APP_CMD_HISTORY_FRAME_BUF_SIZE];
	size_t out_len = 0;

	memset(samples, 0x5A, sizeof(samples));

	/* Worst-case varints, mirroring history_frame_cap() in app_radio_lrw.c. cap is
	 * bounded by out_cap minus the frame envelope and by the samples field size
	 * (440 B, #260) — for this out_cap the buffer, not the field, binds. */
	size_t cap = app_cmd_history_sample_capacity(200, UINT32_MAX, UINT32_MAX, UINT32_MAX,
						     UINT32_MAX, false, &layout3, 900, sizeof(out));
	zassert_true(cap > 0 && cap < sizeof(out), "cap %zu out of range", cap);

	/* Exactly `cap` samples must encode within out_cap. */
	int ret = app_cmd_build_history_frame(
		200, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, NULL, &layout3, 900,
		/*time_synced*/ true, samples, cap, out, sizeof(out), &out_len);
	zassert_equal(ret, 0, "cap samples did not fit (ret %d)", ret);
	zassert_true(out_len <= sizeof(out), "out_len %zu > out_cap", out_len);

	/* Exactness: one more sample byte must NOT fit the same out_cap. */
	ret = app_cmd_build_history_frame(
		200, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, NULL, &layout3, 900,
		/*time_synced*/ true, samples, cap + 1, out, sizeof(out), &out_len);
	zassert_equal(ret, -EMSGSIZE, "cap+1 samples should overflow (ret %d)", ret);

	/* A tighter budget yields a strictly smaller (or zero) capacity. */
	size_t tight = app_cmd_history_sample_capacity(200, UINT32_MAX, UINT32_MAX, UINT32_MAX,
						       UINT32_MAX, false, &layout3, 900, 32);
	zassert_true(tight < cap, "tight cap %zu not below %zu", tight, cap);

	/* A budget below the fixed overhead yields zero. */
	zassert_equal(app_cmd_history_sample_capacity(200, UINT32_MAX, UINT32_MAX, UINT32_MAX,
						      UINT32_MAX, false, &layout3, 900, 8),
		      0, "tiny budget should give 0");
}

/* C2 regression (audit 2026-08-13): the generated per-field SetParam
 * write-transport gate (config_ingest.c.j2 + configen.py normalize_access)
 * used to derive only no_write_lrw/no_write_nfc from a field's `writable`
 * list, never no_write_vendor. alarm_0 (proto_group alarms, proto_id 3) is
 * `writable: [nfc, lrw]` -- vendor is meant to be excluded. Because both nfc
 * and lrw are already in the writable set, neither no_write_lrw nor
 * no_write_nfc used to get set, so the template's write-gate block never
 * fired for this field at all: app_config_apply_alarms() had a bare
 * ARG_UNUSED(tp) and an unconditional memcpy for alarm_0..alarm_15. This test
 * constructs `set_param{ alarms{ alarm_0 = <18 bytes> } }` over lrw/nfc
 * (control, must still be accepted) and vendor (must now be rejected). */
ZTEST(cmd, test_alarm_slot_writable_excludes_vendor)
{
	Response r;
	uint8_t payload[18];
	uint8_t zero18[18];

	memset(payload, 0x01, sizeof(payload));
	memset(zero18, 0, sizeof(zero18));

	/* seq1 set_param{ alarms{ alarm_0 = 18x0x01 } }
	 * Command:  08 01                      seq=1
	 *           12 16                      set_param, len 22
	 *             2a 14                    .alarms (SetParam field5), len 20
	 *               1a 12 <18x01>           .alarm_0 (Alarms field3), len 18
	 */
	const char *hex = "080112162a141a12010101010101010101010101010101010101";

	/* Control: lrw is IN writable -> correctly accepted. */
	reset_cfg();
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_LRW, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_ack_tag, "lrw write should ack (which=%d)",
		      r.which_body);
	zassert_mem_equal(g_app_config.alarm_0, payload, sizeof(payload),
			  "alarm_0 not applied over lrw (control)");

	/* Control: nfc is IN writable -> correctly accepted. */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_ack_tag, "nfc write should ack (which=%d)",
		      r.which_body);
	zassert_mem_equal(g_app_config.alarm_0, payload, sizeof(payload),
			  "alarm_0 not applied over nfc (control)");

	/* vendor is NOT in alarm_0's writable:[nfc, lrw] -> must be rejected. */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_VENDOR, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_mem_equal(g_app_config.alarm_0, zero18, sizeof(zero18),
			  "C2 REGRESSION: alarm_0 was written to 0x%02x... over VENDOR "
			  "transport despite writable:[nfc,lrw] excluding vendor",
			  g_app_config.alarm_0[0]);
	zassert_equal(r.which_body, Response_error_tag,
		      "C2 REGRESSION: EXPECTED vendor write of alarm_0 to be rejected "
		      "(writable:[nfc,lrw] excludes vendor); got which=%d",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE,
		      "C2 REGRESSION: EXPECTED NOT_WRITABLE over vendor; code=%d",
		      r.body.error.code);
}

/* C2 companion: lrw_region (proto_group lorawan, proto_id 1) is
 * `writable: [shell, nfc]` -- vendor (and lrw) are meant to be excluded. Here
 * only ONE of {lrw, nfc} is missing from writable, so normalize_access DOES
 * set no_write_lrw and the generated gate correctly rejects tp==LRW; it used
 * to have no tp==VENDOR arm at all, so a vendor SetParam sailed straight
 * through the `else` branch and got applied. Same C2 root cause on a scalar
 * (enum) field, via the "one transport missing" shape rather than the
 * "template gate omitted entirely" shape above. */
ZTEST(cmd, test_lrw_region_writable_excludes_vendor)
{
	Response r;

	/* seq1 set_param{ lorawan{ region = US915(1) } }
	 * Command: 08 01              seq=1
	 *          12 04              set_param, len 4
	 *            0a 02            .lorawan (SetParam field1), len 2
	 *              08 01          .region (Lorawan field1) = 1 (US915)
	 */
	const char *hex = "080112040a020801";

	/* Control: lrw is explicitly excluded from writable:[shell,nfc] -> the
	 * generated no_write_lrw gate correctly rejects it. */
	reset_cfg();
	g_app_config.lrw_region = APP_CONFIG_LRW_REGION_EU868;
	handle_via(APP_CMD_TRANSPORT_LRW, hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "lrw should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "code %d",
		      r.body.error.code);
	zassert_equal(g_app_config.lrw_region, APP_CONFIG_LRW_REGION_EU868,
		      "lrw write applied despite writable:[shell,nfc] excluding lrw");

	/* vendor is also excluded from writable:[shell,nfc] -> must be rejected. */
	reset_cfg();
	g_app_config.lrw_region = APP_CONFIG_LRW_REGION_EU868;
	enum app_cmd_action a = handle_via(APP_CMD_TRANSPORT_VENDOR, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(g_app_config.lrw_region, APP_CONFIG_LRW_REGION_EU868,
		      "C2 REGRESSION: lrw_region set to %d (US915) over VENDOR transport "
		      "despite writable:[shell,nfc] excluding vendor",
		      g_app_config.lrw_region);
	zassert_equal(r.which_body, Response_error_tag,
		      "C2 REGRESSION: EXPECTED vendor write of lrw_region to be rejected "
		      "(writable:[shell,nfc] excludes vendor); got which=%d",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE,
		      "C2 REGRESSION: EXPECTED NOT_WRITABLE over vendor; code=%d",
		      r.body.error.code);
}

/* LoRaWAN↔P2P parity (doc/plan/439): p2p_frequency/spreading_factor/tx_power are
 * readable everywhere but stay `writable: [shell]` — never over the very radio
 * link they configure (same #271 argument as radio_mode), and not over NFC
 * until the Manager-App / Hub side is agreed (doc/p2p.md §2). no_write_lrw also
 * gates the raw-LoRa P2P transport (#118 B4). SHELL_DEBUG (untested here) has no
 * per-field gate. */
ZTEST(cmd, test_set_param_p2p_rejected_over_radio)
{
	Response r;

	/* seq1 set_param{ p2p{ frequency = 868300000 } }
	 * Command:  08 01                seq=1
	 *           12 08                set_param, len 8
	 *             3a 06              .p2p (SetParam field7), len 6
	 *               08 e0e9849e03    .frequency (P2P field1) = 868300000
	 */
	const char *hex = "080112083a0608e0e9849e03";
	enum app_cmd_action a;

	/* nfc is NOT in writable:[shell] either -> rejected. */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_error_tag, "nfc write should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "nfc code %d",
		      r.body.error.code);
	zassert_not_equal(g_app_config.p2p_frequency, 868300000, "frequency applied over nfc");

	/* lrw is NOT in writable:[shell] -> must be rejected. */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_LRW, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_error_tag, "lrw write should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "lrw code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 501, "fault_field %u (want 501 = p2p frequency)",
		      r.body.error.fault_field);
	zassert_not_equal(g_app_config.p2p_frequency, 868300000,
			  "frequency applied over LRW despite writable:[shell]");

	/* p2p (raw-LoRa) mirrors lrw: not in writable either -> must be rejected. */
	reset_cfg();
	a = handle_via(APP_CMD_TRANSPORT_P2P, hex, &r);
	zassert_equal(a, APP_CMD_ACTION_NONE, "no deferred action");
	zassert_equal(r.which_body, Response_error_tag, "p2p write should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_WRITABLE, "p2p code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 501, "fault_field %u (want 501 = p2p frequency)",
		      r.body.error.fault_field);
	zassert_not_equal(g_app_config.p2p_frequency, 868300000,
			  "frequency applied over raw P2P despite writable:[shell]");
}

/* #415 C1/K2: the plain_text transport is opt-in — a command answers on it only
 * by listing `plain_text` in app_config.yml. No command does yet (get_claim_info
 * arrives in a later commit), so EVERY command must be rejected with NOT_READY
 * "transport not allowed" by the generated dispatch guard, before its handler
 * runs and before any deferred action is staged. Guards the security boundary:
 * an unauthenticated caller must never reach get_info (discloses claim_token) or
 * set_param (writes config) over the plaintext channel. */
ZTEST(cmd, test_plain_text_rejects_every_command)
{
	static const pb_size_t tags[] = {
		Command_set_param_tag,      Command_get_param_tag,
		Command_get_info_tag,       Command_get_config_tag,
		Command_settings_save_tag,  Command_reboot_tag,
		Command_device_reset_tag,   Command_force_send_tag,
		Command_reset_counters_tag, Command_req_history_tag,
		Command_clock_sync_tag,     Command_req_history_page_tag,
		Command_w1_scan_tag,        Command_lrw_reset_tag,
		Command_lrw_join_tag,       Command_enter_calibration_tag,
		Command_sample_tag,         Command_factory_reset_tag,
		Command_set_secret_key_tag, Command_claim_done_tag,
		Command_vendor_reset_tag,   Command_claim_active_tag,
		Command_buzzer_play_tag,    Command_get_settings_tag,
	};

	reset_cfg();
	for (size_t i = 0; i < ARRAY_SIZE(tags); i++) {
		Command cmd = Command_init_zero;
		cmd.seq = 1;
		cmd.which_body = tags[i];

		uint8_t in[64];
		pb_ostream_t os = pb_ostream_from_buffer(in, sizeof(in));
		zassert_true(pb_encode(&os, Command_fields, &cmd), "encode tag %u", tags[i]);

		uint8_t out[128];
		size_t out_len = 0;
		enum app_cmd_action action = APP_CMD_ACTION_NONE;
		int ret = app_cmd_handle(APP_CMD_TRANSPORT_PLAIN_TEXT, in, os.bytes_written, out,
					 sizeof(out), &out_len, &action);
		zassert_equal(ret, 0, "handle ret %d (tag %u)", ret, tags[i]);
		zassert_equal(action, APP_CMD_ACTION_NONE, "deferred action leaked (tag %u)",
			      tags[i]);

		Response r = Response_init_zero;
		pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
		zassert_true(pb_decode(&is, Response_fields, &r), "decode tag %u", tags[i]);
		zassert_equal(r.which_body, Response_error_tag, "tag %u not rejected (which=%d)",
			      tags[i], r.which_body);
		zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY,
			      "tag %u wrong code %d", tags[i], r.body.error.code);
	}
}

/* Encode Command{seq=1, which_body} with an empty body and dispatch it over
 * `tp`; decode the Response. Used by the read-only get_claim_info /
 * get_basic_info tests (both have empty request bodies). */
static void handle_empty_body_cmd(enum app_cmd_transport tp, pb_size_t which_body, Response *resp)
{
	Command cmd = Command_init_zero;
	cmd.seq = 1;
	cmd.which_body = which_body;

	uint8_t in[16];
	pb_ostream_t os = pb_ostream_from_buffer(in, sizeof(in));
	zassert_true(pb_encode(&os, Command_fields, &cmd), "encode command");

	uint8_t out[128];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	int ret = app_cmd_handle(tp, in, os.bytes_written, out, sizeof(out), &out_len, &action);
	zassert_equal(ret, 0, "app_cmd_handle ret %d", ret);
	zassert_equal(action, APP_CMD_ACTION_NONE, "read-only command, no action");
	zassert_true(out_len >= 1 && out[0] == APP_PROTO_VERSION, "bad version byte");

	*resp = (Response)Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, resp), "Response decode failed");
}

/* #415 C2: get_claim_info returns ClaimInfo{serial, claim_token} while the claim
 * window is active and a token is provisioned; NOT_READY once done or when no
 * token exists; and it is reachable over plain_text / nfc / shell but not
 * lrw / vendor (the generated allow-list guard). */
ZTEST(cmd, test_get_claim_info)
{
	Response r;
	uint8_t expect_token[16];

	memset(expect_token, 0xAB, sizeof(expect_token));

	/* Active + provisioned -> ClaimInfo over the unauthenticated plain_text. */
	reset_cfg();
	g_app_config.serial_number = 2162123456u;
	memcpy(g_app_config.claim_token, expect_token, sizeof(expect_token));
	handle_empty_body_cmd(APP_CMD_TRANSPORT_PLAIN_TEXT, Command_get_claim_info_tag, &r);
	zassert_equal(r.which_body, Response_claim_info_tag, "expected claim_info (which=%d)",
		      r.which_body);
	zassert_equal(r.body.claim_info.serial_number, 2162123456u, "serial mismatch");
	zassert_mem_equal(r.body.claim_info.claim_token, expect_token, sizeof(expect_token),
			  "claim_token mismatch");

	/* Same over nfc (owner re-read of the token). */
	handle_empty_body_cmd(APP_CMD_TRANSPORT_NFC, Command_get_claim_info_tag, &r);
	zassert_equal(r.which_body, Response_claim_info_tag, "claim_info over nfc");

	/* Window done -> NOT_READY. */
	g_claim_state = APP_NFC_CLAIM_DONE;
	handle_empty_body_cmd(APP_CMD_TRANSPORT_PLAIN_TEXT, Command_get_claim_info_tag, &r);
	zassert_equal(r.which_body, Response_error_tag, "done should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "done code %d",
		      r.body.error.code);

	/* Active but no token provisioned -> NOT_READY. */
	g_claim_state = APP_NFC_CLAIM_ACTIVE;
	memset(g_app_config.claim_token, 0, sizeof(g_app_config.claim_token));
	handle_empty_body_cmd(APP_CMD_TRANSPORT_PLAIN_TEXT, Command_get_claim_info_tag, &r);
	zassert_equal(r.which_body, Response_error_tag, "no token should error (which=%d)",
		      r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "no-token code %d",
		      r.body.error.code);

	/* Not allow-listed over lrw / vendor -> rejected by the dispatch guard. */
	memcpy(g_app_config.claim_token, expect_token, sizeof(expect_token));
	handle_empty_body_cmd(APP_CMD_TRANSPORT_LRW, Command_get_claim_info_tag, &r);
	zassert_equal(r.which_body, Response_error_tag, "lrw should be rejected");
	handle_empty_body_cmd(APP_CMD_TRANSPORT_VENDOR, Command_get_claim_info_tag, &r);
	zassert_equal(r.which_body, Response_error_tag, "vendor should be rejected");
}

/* #415/#313 get_basic_info: the plaintext identity bootstrap. Returns serial +
 * nonce high-water + config/FW version — identity only, no device_status (the
 * status stays owner-only, see test_device_status_radio_and_claim_bits);
 * reachable over plain_text / nfc / shell, rejected over lrw / vendor. */
ZTEST(cmd, test_get_basic_info)
{
	Response r;
	struct app_cmd_info info;

	reset_cfg();
	g_app_config.serial_number = 2162123456u;
	g_app_config.config_version = 4;
	g_app_config.nonce_counter = 42;
	app_cmd_get_info(&info);

	handle_empty_body_cmd(APP_CMD_TRANSPORT_PLAIN_TEXT, Command_get_basic_info_tag, &r);
	zassert_equal(r.which_body, Response_basic_info_tag, "expected basic_info (which=%d)",
		      r.which_body);
	zassert_equal(r.body.basic_info.serial_number, 2162123456u, "serial mismatch");
	zassert_equal(r.body.basic_info.nonce_counter, 42u, "nonce high-water mismatch");
	zassert_equal(r.body.basic_info.config_version, 4u, "config_version mismatch");
	zassert_equal(r.body.basic_info.fw_major, info.fw_major, "fw_major mismatch");
	zassert_equal(r.body.basic_info.fw_minor, info.fw_minor, "fw_minor mismatch");
	zassert_equal(r.body.basic_info.fw_patch, info.fw_patch, "fw_patch mismatch");

	handle_empty_body_cmd(APP_CMD_TRANSPORT_NFC, Command_get_basic_info_tag, &r);
	zassert_equal(r.which_body, Response_basic_info_tag, "basic_info over nfc");

	/* Not allow-listed over lrw / vendor -> rejected by the dispatch guard. */
	handle_empty_body_cmd(APP_CMD_TRANSPORT_LRW, Command_get_basic_info_tag, &r);
	zassert_equal(r.which_body, Response_error_tag, "lrw should be rejected");
	handle_empty_body_cmd(APP_CMD_TRANSPORT_VENDOR, Command_get_basic_info_tag, &r);
	zassert_equal(r.which_body, Response_error_tag, "vendor should be rejected");
}

/* #415 device_status radio + claim bits (owner-only, Info.device_status via the
 * encrypted get_info): CLAIM_ACTIVE follows the claim window; RADIO_OFF when
 * radio_mode == off; P2P has no LoRaWAN link, so neither radio bit is set. */
ZTEST(cmd, test_device_status_radio_and_claim_bits)
{
	struct app_cmd_info info;

	reset_cfg();
	g_claim_state = APP_NFC_CLAIM_ACTIVE;
	app_cmd_get_info(&info);
	zassert_true(info.device_status & APP_DEVICE_STATUS_CLAIM_ACTIVE,
		     "claim-active bit must be set while the window is active");
	/* radio_mode defaults to OFF (reset_cfg zeroes the config) -> radio-off set,
	 * radio-link-down clear. */
	zassert_true(info.device_status & APP_DEVICE_STATUS_RADIO_OFF,
		     "radio-off bit set when radio_mode == off");
	zassert_false(info.device_status & APP_DEVICE_STATUS_RADIO_LINK_DOWN,
		      "radio-link-down clear while the radio is off");

	/* Claimed -> the claim-active bit clears (rest of device_status unaffected). */
	g_claim_state = APP_NFC_CLAIM_DONE;
	app_cmd_get_info(&info);
	zassert_false(info.device_status & APP_DEVICE_STATUS_CLAIM_ACTIVE,
		      "claim-active bit must clear once claimed");

	/* P2P: radio on but no LoRaWAN link concept -> neither radio bit set. */
	g_app_config.radio_mode = APP_CONFIG_RADIO_MODE_P2P;
	app_cmd_get_info(&info);
	zassert_false(info.device_status & APP_DEVICE_STATUS_RADIO_OFF,
		      "radio-off clear in P2P mode");
	zassert_false(info.device_status & APP_DEVICE_STATUS_RADIO_LINK_DOWN,
		      "radio-link-down clear in P2P mode (no LoRaWAN link)");
}

/* #409 3a: over LoRaWAN an Error carries code + fault_field only — the detail
 * string made even an Error too big for the 11 B budget tier. NFC keeps it. */
ZTEST(cmd, test_error_detail_omitted_over_lrw)
{
	Response r;
	/* seq3 set_param{ application{ interval_report=10 } } — below min 60 */
	const char *hex = "080312041202180a";

	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_LRW, hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 203, "fault_field %u", r.body.error.fault_field);
	zassert_equal(r.body.error.detail[0], '\0', "detail must be omitted over LRW: '%s'",
		      r.body.error.detail);

	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_not_equal(r.body.error.detail[0], '\0', "detail must stay over NFC");
}

/* #409 3a: a response that does not fit the 11 B budget tier (US915 DR0, AU915 /
 * AS923 DR2) falls back to an Error that itself fits, so the host always gets an
 * answer. Before, the fallback carried "response too large" (25 B) and failed
 * too, leaving the command unanswered. */
ZTEST(cmd, test_too_large_fallback_fits_11b_budget)
{
	/* seq2 get_param{ lorawan_field=[6 deveui, 7 joineui] } — ~27 B response. */
	uint8_t in[16], out[11];
	size_t in_len = unhex("08021a040a020607", in, sizeof(in));
	size_t out_len = 0;

	reset_cfg();
	int ret =
		app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, sizeof(out), &out_len, NULL);
	zassert_equal(ret, 0, "fallback Error must fit 11 B, ret %d", ret);
	zassert_true(out_len >= 1 && out_len <= sizeof(out), "out_len %zu", out_len);

	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "Response decode failed");
	zassert_equal(r.seq, 2, "seq %u", r.seq);
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BUDGET_TOO_SMALL, "code %d",
		      r.body.error.code);
}

/* P2P parity: an answer that does not fit the P2P response budget is the same
 * compact BUDGET_TOO_SMALL Error as over LoRaWAN (was UNKNOWN "response too
 * large", which itself did not fit a small slot). */
ZTEST(cmd, test_too_large_fallback_is_budget_error_over_p2p)
{
	uint8_t in[16], out[11];
	size_t in_len = unhex("08021a040a020607", in, sizeof(in));
	size_t out_len = 0;

	reset_cfg();
	int ret =
		app_cmd_handle(APP_CMD_TRANSPORT_P2P, in, in_len, out, sizeof(out), &out_len, NULL);
	zassert_equal(ret, 0, "fallback Error must fit, ret %d", ret);

	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "Response decode failed");
	zassert_equal(r.seq, 2, "seq %u", r.seq);
	zassert_equal(r.which_body, Response_error_tag, "expected Error, which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BUDGET_TOO_SMALL, "code %d",
		      r.body.error.code);
}

/* #409 3f: the unsolicited BUDGET_TOO_SMALL Error (history replay stopped by a
 * DR drop) keeps the request seq and fits the 11 B budget tier. */
ZTEST(cmd, test_build_budget_error_fits_11b)
{
	uint8_t out[11];
	size_t out_len = 0;

	zassert_equal(app_cmd_build_budget_error(300, out, sizeof(out), &out_len), 0, "ret");
	zassert_true(out_len <= sizeof(out), "out_len %zu", out_len);

	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_equal(r.seq, 300, "seq %u", r.seq);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BUDGET_TOO_SMALL, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.detail[0], '\0', "no detail");
}

/* #425: a GetInfo command over LoRaWAN that does not fit answers with Info pages
 * (same seq), streamed after page 0 via APP_CMD_ACTION_PAGE_STREAM. */
ZTEST(cmd, test_get_info_over_lrw_is_paged)
{
	uint8_t in[8], out[20];
	size_t in_len = unhex("08072200", in, sizeof(in)); /* seq7 get_info */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	g_app_config.serial_number = 1234567890;
	test_battery_v = 3.3f;
	test_battery_ret = 0;
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.3f;
	test_set_active_alarm_count(2);
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, sizeof(out), &out_len,
				     &action),
		      0, "handle");
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "action %d", action);
	g_seen_alarms = 0;
	g_seen_serial = g_seen_battery = false;
	walk_pages(out, out_len, sizeof(out), 7, visit_info_page);
	zassert_equal(g_seen_alarms, 2, "%zu of 2 alarms", g_seen_alarms);
	zassert_true(g_seen_serial && g_seen_battery, "field lost");
}

static uint32_t g_seen_cfg_fields;

static void visit_settings_page(const uint8_t *buf, size_t len, const Response *r)
{
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	const Response_ConfigDump *cd = &r->body.config_dump;

	zassert_equal(r->which_body, Response_config_dump_tag, "ConfigDump page expected");
	g_seen_cfg_fields += cd->application.has_interval_sample +
			     cd->application.has_interval_report +
			     cd->application.has_history_enable + cd->sensors.has_cap_hall_left +
			     cd->sensors.has_cap_hall_right + cd->sensors.has_cap_light_sensor +
			     cd->sensors.has_cap_barometer + cd->sensors.has_cap_w1_sensors +
			     cd->sensors.has_cap_accelerometer + cd->sensors.has_cap_sht +
			     cd->sensors.has_cap_gpio_mode + cd->sensors.has_cap_gpio_input_a +
			     cd->sensors.has_cap_gpio_input_b;
}

/* #425: settings-info that does not fit is paged; all 13 settings arrive. */
ZTEST(cmd, test_settings_info_paged_at_small_budget)
{
	uint8_t out[64];
	size_t out_len = 0;
	bool more = false;

	reset_cfg();
	g_app_config.interval_sample = 60;
	g_app_config.interval_report = 900;
	zassert_equal(app_cmd_build_config_status(out, 16, &out_len, &more), 0, "build");
	zassert_true(more, "expected more pages at 16 B");
	g_seen_cfg_fields = 0;
	walk_pages(out, out_len, 16, 0, visit_settings_page);
	zassert_equal(g_seen_cfg_fields, 13, "%u of 13 settings", g_seen_cfg_fields);
}

/* Response.partial: set on page 0 only, and only when the layout left an item
 * out (physical floor at the 11 B tier: US915 DR0, AU915/AS923 DR2). */
static uint32_t g_partial_pages;
static bool g_partial_page0;

static void visit_partial(const uint8_t *buf, size_t len, const Response *r)
{
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	if (r->partial) {
		g_partial_pages++;
		g_partial_page0 = r->page_index == 0;
	}
}

ZTEST(cmd, test_settings_info_partial_at_11_byte_tier)
{
	uint8_t out[64];
	size_t out_len = 0;
	bool more = false;

	reset_cfg();
	g_app_config.interval_sample = 60;
	g_app_config.interval_report = 900;
	g_app_config.cap_sht = true;

	/* 16 B: everything fits, no flag. */
	zassert_equal(app_cmd_build_config_status(out, 16, &out_len, &more), 0, "build 16");
	g_partial_pages = 0;
	walk_pages(out, out_len, 16, 0, visit_partial);
	zassert_equal(g_partial_pages, 0, "nothing left out at 16 B");

	/* 11 B: interval_report (2 B value) and the 2 B-tag sensors fit no page. */
	zassert_equal(app_cmd_build_config_status(out, 11, &out_len, &more), 0, "build 11");
	g_partial_pages = 0;
	g_partial_page0 = false;
	walk_pages(out, out_len, 11, 0, visit_partial);
	zassert_equal(g_partial_pages, 1, "flag on exactly one page, got %u", g_partial_pages);
	zassert_true(g_partial_page0, "flag must be on page 0");
}

ZTEST(cmd, test_info_partial_at_11_byte_tier)
{
	uint8_t out[64];
	size_t out_len = 0;
	bool more = false;

	reset_cfg();
	g_app_config.serial_number = 1234567890;
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.3f;

	zassert_equal(app_cmd_build_info_seq(25, out, 51, &out_len, &more), 0, "51 B");
	Response r = decode_resp(out, out_len);
	zassert_false(r.partial, "nothing left out at 51 B");
	app_cmd_stream_cancel();

	/* With a seq, serial / uptime / battery fit no 11 B page. */
	zassert_equal(app_cmd_build_info_seq(25, out, 11, &out_len, &more), 0, "11 B");
	zassert_true(out_len <= 11, "page 0 is %zu B", out_len);
	r = decode_resp(out, out_len);
	zassert_equal(r.seq, 25, "seq %u", r.seq);
	zassert_true(r.partial, "page 0 must carry partial");
	if (more) {
		uint8_t buf[64];
		size_t n;

		while (app_cmd_stream_next(buf, 11, &n) == 0) {
			zassert_true(n <= 11, "page is %zu B", n);
			zassert_false(decode_resp(buf, n).partial, "flag only on page 0");
		}
	}
}

/* GetSettings: the boot settings-info content on request. At the EU868 DR0
 * budget it is one frame, carries the command's seq (not the boot dump's 0) and
 * the same 13 settings; no page fields, no stream. */
ZTEST(cmd, test_get_settings_one_frame)
{
	uint8_t in[8], out[64], boot[64];
	size_t in_len = unhex("0807fa0100", in, sizeof(in)); /* seq7 get_settings{} */
	size_t out_len = 0, boot_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	bool more;

	reset_cfg();
	g_app_config.interval_sample = 60;
	g_app_config.interval_report = 900;
	g_app_config.cap_hall_left = true;

	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 51, &out_len, &action),
		      0, "handle");
	zassert_equal(action, APP_CMD_ACTION_NONE, "one frame: no stream, action %d", action);
	zassert_true(out_len <= 51, "%zu B > DR0", out_len);

	Response r = decode_resp(out, out_len);
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	zassert_equal(r.seq, 7, "seq %u", r.seq);
	zassert_equal(r.page_count, 0, "page_count %u", r.page_count);
	zassert_equal(r.body.config_dump.application.interval_report, 900, "interval_report");
	zassert_true(r.body.config_dump.sensors.cap_hall_left, "cap_hall_left");
	g_seen_cfg_fields = 0;
	visit_settings_page(out, out_len, &r);
	zassert_equal(g_seen_cfg_fields, 13, "%u of 13 settings", g_seen_cfg_fields);

	/* Same bytes as the autonomous boot dump apart from the seq field
	 * (08 07 right after the version byte). */
	zassert_equal(app_cmd_build_config_status(boot, sizeof(boot), &boot_len, &more), 0,
		      "boot dump");
	zassert_equal(out_len, boot_len + 2, "GetSettings %zu B vs boot %zu B", out_len, boot_len);
	zassert_equal(out[1], 0x08, "seq tag");
	zassert_equal(out[2], 0x07, "seq value");
	zassert_mem_equal(out + 3, boot + 1, boot_len - 1, "body differs from the boot dump");
}

/* GetSettings over LoRaWAN that does not fit: the boot dump's pages, each with
 * the command's seq, streamed like the boot settings-info. */
ZTEST(cmd, test_get_settings_paged)
{
	uint8_t in[8], out[64];
	size_t in_len = unhex("082afa0100", in, sizeof(in)); /* seq42 get_settings{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	g_app_config.interval_sample = 60;
	g_app_config.interval_report = 900;

	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 16, &out_len, &action),
		      0, "handle");
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "action %d", action);
	g_seen_cfg_fields = 0;
	walk_pages(out, out_len, 16, 42, visit_settings_page);
	zassert_equal(g_seen_cfg_fields, 13, "%u of 13 settings", g_seen_cfg_fields);
}

/* GetSettings over NFC: one frame with the seq, never a radio page stream. */
ZTEST(cmd, test_get_settings_nfc)
{
	uint8_t in[8], out[256];
	size_t in_len = unhex("0805fa0100", in, sizeof(in)); /* seq5 get_settings{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_NFC, in, in_len, out, sizeof(out), &out_len,
				     &action),
		      0, "handle");
	zassert_equal(action, APP_CMD_ACTION_NONE, "action %d", action);

	Response r = decode_resp(out, out_len);
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	zassert_equal(r.seq, 5, "seq %u", r.seq);
	zassert_equal(r.page_count, 0, "page_count %u", r.page_count);
}

extern int test_w1_scan_page0(const uint8_t roms[][8], size_t n, uint32_t seq, uint8_t *out,
			      size_t cap, size_t *out_len, bool *streamed);
static uint32_t g_seen_roms;

static void visit_w1_page(const uint8_t *buf, size_t len, const Response *r)
{
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	zassert_equal(r->which_body, Response_w1_scan_tag, "W1Scan page expected");
	g_seen_roms += r->body.w1_scan.rom_count;
}

/* #425: a W1Scan that does not fit is paged by ROM (no bus rescan per page). */
ZTEST(cmd, test_w1_scan_paged)
{
	const uint8_t roms[4][8] = {{0x28, 1}, {0x28, 2}, {0x28, 3}, {0x28, 4}};
	uint8_t out[64];
	size_t out_len = 0;
	bool streamed = false;

	/* 4 ROMs = 45 B: fits 51 B whole. */
	zassert_equal(test_w1_scan_page0(roms, 4, 5, out, 51, &out_len, &streamed), 0, "51 B");
	zassert_false(streamed, "4 ROMs fit 51 B");
	/* 30 B: at most 2 ROMs per page. */
	zassert_equal(test_w1_scan_page0(roms, 4, 5, out, 30, &out_len, &streamed), 0, "30 B");
	zassert_true(streamed, "expected pages at 30 B");
	g_seen_roms = 0;
	walk_pages(out, out_len, 30, 5, visit_w1_page);
	zassert_equal(g_seen_roms, 4, "%u of 4 ROMs", g_seen_roms);
}

/* #409 3d/3e: a multi-page GetConfig over LoRaWAN is answered with page 0 and
 * APP_CMD_ACTION_PAGE_STREAM; app_cmd_stream_next() then yields pages 1..N-1
 * of the same request (same seq, consistent page_count), then -ENODATA. NFC
 * keeps host-driven paging (no stream). */
ZTEST(cmd, test_get_config_streams_all_pages_over_lrw)
{
	uint8_t in[8], out[64];
	size_t in_len = unhex("08092a00", in, sizeof(in)); /* seq9 get_config{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	Response r;
	pb_istream_t is;

	reset_cfg();
	g_app_config.interval_report = 900;
	g_app_config.interval_sample = 60;

	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 51, &out_len, &action),
		      0, "handle");
	r = (Response)Response_init_zero;
	is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode page 0");
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	uint32_t count = r.page_count;
	zassert_true(count > 1, "test needs a multi-page config, got %u", count);
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "action %d", action);

	for (uint32_t p = 1; p < count; p++) {
		zassert_equal(app_cmd_stream_next(out, 51, &out_len), 0, "page %u", p);
		zassert_true(out_len <= 51, "page %u is %zu B", p, out_len);
		r = (Response)Response_init_zero;
		is = pb_istream_from_buffer(out + 1, out_len - 1);
		zassert_true(pb_decode(&is, Response_fields, &r), "decode page %u", p);
		zassert_equal(r.seq, 9, "seq %u on page %u", r.seq, p);
		zassert_equal(r.page_index, p, "page_index");
		zassert_equal(r.page_count, count, "page_count drift");
	}
	zassert_equal(app_cmd_stream_next(out, 51, &out_len), -ENODATA, "stream must end");

	/* NFC: no stream, the host pages itself. */
	action = APP_CMD_ACTION_NONE;
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_NFC, in, in_len, out, sizeof(out), &out_len,
				     &action),
		      0, "nfc handle");
	zassert_equal(action, APP_CMD_ACTION_NONE, "no stream over NFC");
	zassert_equal(app_cmd_stream_next(out, 51, &out_len), -ENODATA, "no NFC stream");
}

/* Decode one streamed/answered frame (port byte + Response). */
static Response k552_decode(const uint8_t *out, size_t len)
{
	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, len - 1);

	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	return r;
}

/* #552 K-2: the config changes mid-stream (an alarm slot gets a rule) so the
 * per-page layout no longer matches the frozen page_count: the stream ends
 * with NOT_READY (same seq) instead of streaming shifted pages. */
ZTEST(cmd, test_get_config_stream_ends_when_layout_changes)
{
	uint8_t in[8], out[64];
	size_t in_len = unhex("08092a00", in, sizeof(in)); /* seq9 get_config{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	zassert_ok(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 51, &out_len, &action));
	Response r = k552_decode(out, out_len);

	zassert_true(r.page_count > 2, "test needs 3+ pages, got %u", r.page_count);
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM);

	memset(g_app_config.alarm_3, 0x01, sizeof(g_app_config.alarm_3)); /* non-empty slot */
	zassert_ok(app_cmd_stream_next(out, 51, &out_len));
	r = k552_decode(out, out_len);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_NOT_READY, "code %d",
		      r.body.error.code);
	zassert_equal(r.seq, 9, "seq %u", r.seq);
	zassert_equal(app_cmd_stream_next(out, 51, &out_len), -ENODATA, "stream must end");
}

/* #552 K-6: a GetParam request over 64 B (5 x 16 field ids) still streams all
 * of its pages over LoRaWAN. */
ZTEST(cmd, test_get_param_long_request_streams_all_pages)
{
	Command c = Command_init_zero;
	uint8_t in[256], out[64];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	c.seq = 7;
	c.which_body = Command_get_param_tag;
	Command_GetParam *gp = &c.body.get_param;

	for (uint32_t i = 0; i < 16; i++) {
		gp->lorawan_field[i] = i + 1;
		gp->application_field[i] = i + 1;
		gp->sensors_field[i] = i + 22; /* past the removed ids (3, 4, 7, 19-21) */
		gp->alarms_field[i] = i + 1;
		gp->p2p_field[i] = i + 1;
	}
	gp->lorawan_field_count = gp->application_field_count = gp->sensors_field_count =
		gp->alarms_field_count = gp->p2p_field_count = 16;
	pb_ostream_t os = pb_ostream_from_buffer(in, sizeof(in));

	zassert_true(pb_encode(&os, Command_fields, &c), "encode");
	zassert_true(os.bytes_written > 64, "request only %zu B", os.bytes_written);

	reset_cfg();
	zassert_ok(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, os.bytes_written, out, 51, &out_len,
				  &action));
	Response r = k552_decode(out, out_len);
	uint32_t count = r.page_count;

	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	zassert_true(count > 1, "test needs a multi-page answer, got %u", count);
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "no stream armed (action %d)", action);
	for (uint32_t p = 1; p < count; p++) {
		zassert_ok(app_cmd_stream_next(out, 51, &out_len), "page %u", p);
		r = k552_decode(out, out_len);
		zassert_equal(r.page_index, p, "page_index");
		zassert_equal(r.seq, 7, "seq");
	}
	zassert_equal(app_cmd_stream_next(out, 51, &out_len), -ENODATA, "stream must end");
}

/* #584 (reverts #552 K-7): clock_sync with unix_time sets the RTC over
 * LoRaWAN/P2P too, with the same 2024..2099 window as NFC; a bare clock_sync
 * over the radio still asks the network (app_radio_clock_sync) and gets no
 * direct answer. */
ZTEST(cmd, test_clock_sync_unix_time_over_radio)
{
	static const enum app_cmd_transport tps[] = {APP_CMD_TRANSPORT_LRW, APP_CMD_TRANSPORT_P2P};
	Response r;

	for (size_t i = 0; i < ARRAY_SIZE(tps); i++) {
		reset_cfg();
		test_radio_clock_sync_calls = 0;
		handle_via(tps[i], "0801620608808bd2bb06", &r);
		zassert_equal(r.which_body, Response_info_tag, "[%zu] which=%d", i, r.which_body);
		zassert_true(test_clock_has, "[%zu] RTC must be set", i);
		zassert_equal(test_clock_unix, 1735689600u, "[%zu] RTC %u", i, test_clock_unix);
		zassert_equal(r.body.info.unix_time, 1735689600u, "[%zu] Info.unix_time %u", i,
			      r.body.info.unix_time);
		zassert_equal(test_radio_clock_sync_calls, 0, "[%zu] no network request", i);

		/* Out of the window (unix_time = 1, 2099-01-01) -> BAD_REQUEST. */
		static const char *const bad[] = {"080162020801", "080162060880c794950f"};

		for (size_t k = 0; k < ARRAY_SIZE(bad); k++) {
			reset_cfg();
			handle_via(tps[i], bad[k], &r);
			zassert_equal(r.which_body, Response_error_tag, "[%zu/%zu] which=%d", i, k,
				      r.which_body);
			zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST,
				      "[%zu/%zu] code %d", i, k, r.body.error.code);
			zassert_false(test_clock_has, "[%zu/%zu] RTC must stay unset", i, k);
		}

		/* Bare clock_sync (seq 5) -> network time request, no direct answer
		 * (the Info goes out once the time lands), RTC untouched. */
		reset_cfg();
		test_radio_clock_sync_calls = 0;
		zassert_equal(handle_via_maybe_silent(tps[i], "08056200", &r), 0,
			      "[%zu] no direct answer", i);
		zassert_equal(test_radio_clock_sync_calls, 1, "[%zu] network request", i);
		zassert_equal(test_radio_clock_sync_seq, 5, "[%zu] seq %u", i,
			      test_radio_clock_sync_seq);
		zassert_false(test_clock_has, "[%zu] RTC must stay unset", i);
	}
}

/* US915 DR0 (11 B): not even page 0 of a GetConfig fits, so the answer is one
 * BUDGET_TOO_SMALL and no page stream is armed. Before, the stream sent every
 * remaining page and each became another BUDGET_TOO_SMALL (10 Errors). */
ZTEST(cmd, test_get_config_too_small_budget_no_stream)
{
	uint8_t in[8], out[11];
	size_t in_len = unhex("08662a00", in, sizeof(in)); /* seq102 get_config{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	app_cmd_stream_cancel();
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, sizeof(out), &out_len,
				     &action),
		      0, "handle");

	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);

	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_equal(r.seq, 102, "seq %u", r.seq);
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BUDGET_TOO_SMALL, "code %d",
		      r.body.error.code);
	zassert_equal(action, APP_CMD_ACTION_NONE, "no stream (act %d)", action);
	zassert_false(app_cmd_stream_active(), "stream must not be armed");
	zassert_equal(app_cmd_stream_next(out, sizeof(out), &out_len), -ENODATA, "no pages");
}

/* #425 step 7: P2P pages exactly like LoRaWAN — a multi-page GetConfig over
 * APP_CMD_TRANSPORT_P2P streams every page with the same seq, and the pages
 * are dispatched on the P2P transport (same field gating). */
ZTEST(cmd, test_get_config_streams_all_pages_over_p2p)
{
	uint8_t in[8], out[64];
	size_t in_len = unhex("080b2a00", in, sizeof(in)); /* seq11 get_config{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	reset_cfg();
	g_app_config.interval_report = 900;
	g_app_config.interval_sample = 60;
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_P2P, in, in_len, out, sizeof(out), &out_len,
				     &action),
		      0, "handle");
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "action %d", action);
	zassert_true(walk_pages(out, out_len, sizeof(out), 11, visit_any_page) > 1, "paged");
}

/* F-HIL-6: answer `hex` over P2P at `cap` while a stream runs; returns the
 * decoded Response (asserts the handler succeeded and armed no new stream). */
static Response busy_probe(const char *hex, size_t cap)
{
	uint8_t in[16], out[256];
	size_t in_len = unhex(hex, in, sizeof(in));
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;

	zassert_equal(
		app_cmd_handle(APP_CMD_TRANSPORT_P2P, in, in_len, out, cap, &out_len, &action), 0,
		"handle %s", hex);
	zassert_equal(action, APP_CMD_ACTION_NONE, "%s armed a stream (%d)", hex, action);
	return decode_resp(out, out_len);
}

static void assert_not_ready(const Response *r, uint32_t seq)
{
	zassert_equal(r->seq, seq, "seq %u != %u", r->seq, seq);
	zassert_equal(r->which_body, Response_error_tag, "seq %u: which=%d", seq, r->which_body);
	zassert_equal(r->body.error.code, Response_Error_Code_NOT_READY, "seq %u: code %d", seq,
		      r->body.error.code);
}

/* F-HIL-6: the Hub queues GetConfig (seq 64) and GetSettings (seq 65) back to
 * back. Nothing answered while the GetConfig pages stream may cut them off:
 * one-frame answers go out as usual, an answer that needs pages itself gets
 * NOT_READY, and every page of seq 64 still follows. */
ZTEST(cmd, test_running_stream_survives_other_answers)
{
	uint8_t in[16], out[64];
	size_t in_len;
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	Response r;

	reset_cfg();
	g_app_config.interval_report = 900;
	g_app_config.interval_sample = 60;
	g_app_config.serial_number = 1234567890;
	test_set_active_alarm_count(2);             /* an Info that needs pages at 20 B */
	in_len = unhex("08402a00", in, sizeof(in)); /* seq64 get_config{} */
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_P2P, in, in_len, out, 51, &out_len, &action),
		      0, "get_config");
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "action %d", action);
	r = decode_resp(out, out_len);
	uint32_t count = r.page_count;
	zassert_true(count > 2, "test needs >= 3 pages, got %u", count);

	/* seq65 get_settings{} fits one frame: answered, stream kept. */
	r = busy_probe("0841fa0100", 64);
	zassert_equal(r.seq, 65, "seq 65");
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	/* ... at 20 B it needs pages: NOT_READY. */
	r = busy_probe("0841fa0100", 20);
	assert_not_ready(&r, 65);

	for (uint32_t p = 1; p < count; p++) {
		if (p == 2) {
			/* seq66 get_param{ lorawan_field=[6 deveui] }: one page. */
			r = busy_probe("08421a030a0106", 51);
			zassert_equal(r.seq, 66, "seq 66");
			zassert_equal(r.which_body, Response_config_dump_tag, "which=%d",
				      r.which_body);
			/* seq67 get_config{}: pages, NOT_READY. */
			r = busy_probe("08432a00", 51);
			assert_not_ready(&r, 67);
			/* seq68 get_info{} at 20 B: pages, NOT_READY. */
			r = busy_probe("08442200", 20);
			assert_not_ready(&r, 68);
		}
		zassert_equal(app_cmd_stream_next(out, 51, &out_len), 0, "page %u", p);
		r = decode_resp(out, out_len);
		zassert_equal(r.seq, 64, "seq %u on page %u", r.seq, p);
		zassert_equal(r.page_index, p, "page_index");
		zassert_equal(r.page_count, count, "page_count");
	}
	zassert_equal(app_cmd_stream_next(out, 51, &out_len), -ENODATA, "stream must end");

	/* Stream over: the same GetConfig streams again. */
	in_len = unhex("08432a00", in, sizeof(in));
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_P2P, in, in_len, out, 51, &out_len, &action),
		      0, "get_config again");
	zassert_equal(action, APP_CMD_ACTION_PAGE_STREAM, "action %d", action);
	reset_cfg();
}

/* The 1-Wire slot ROMs (sensors 11..14, `dump_lrw: false`) are left out of a
 * LoRaWAN GetConfig — they only cost answer pages there — but an NFC GetConfig
 * and an explicit GetParam still return them. */
static bool rom_in_dump(const Response *r)
{
	const AppConfigMessage_Sensors *s = &r->body.config_dump.sensors;

	return s->has_sensor1_rom || s->has_sensor2_rom || s->has_sensor3_rom || s->has_sensor4_rom;
}

/* Run a GetConfig over a radio transport at the 51 B budget and walk the whole
 * device-driven page stream: no page carries a ROM, none is empty, and the
 * stream ends right after the announced page_count. */
static void rom_free_stream(enum app_cmd_transport tp, const uint8_t *in, size_t in_len)
{
	uint8_t out[256];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	uint32_t count;
	Response r;

	zassert_equal(app_cmd_handle(tp, in, in_len, out, 51, &out_len, &action), 0, "handle");
	r = decode_resp(out, out_len);
	count = r.page_count ? r.page_count : 1;
	zassert_false(rom_in_dump(&r), "ROM on page 0 (tp %d)", tp);
	for (uint32_t p = 1; p < count; p++) {
		zassert_equal(app_cmd_stream_next(out, 51, &out_len), 0, "page %u", p);
		r = decode_resp(out, out_len);
		zassert_equal(r.page_index, p, "page_index %u != %u", r.page_index, p);
		zassert_false(rom_in_dump(&r), "ROM on page %u (tp %d)", p, tp);
		/* doc/plan/439: a page may now be entirely the new p2p group (readable
		 * over every transport like the LoRaWAN radio params). */
		zassert_true(r.body.config_dump.has_sensors || r.body.config_dump.has_lorawan ||
				     r.body.config_dump.has_application ||
				     r.body.config_dump.has_alarms || r.body.config_dump.has_p2p,
			     "empty page %u", p);
	}
	zassert_equal(app_cmd_stream_next(out, 51, &out_len), -ENODATA, "stream must end");
}

ZTEST(cmd, test_get_config_skips_slot_roms_over_lrw)
{
	uint8_t in[16], out[256];
	size_t in_len = unhex("08092a00", in, sizeof(in)); /* seq9 get_config{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	Response r;

	reset_cfg();

	/* LoRaWAN: no page of the stream carries a ROM. */
	rom_free_stream(APP_CMD_TRANSPORT_LRW, in, in_len);

	/* NFC: the host pages itself; the ROMs are still there. */
	bool nfc_rom = false;
	uint32_t nfc_count = 1;

	for (uint32_t p = 0; p < nfc_count; p++) {
		/* seq9 get_config{page:p} */
		const uint8_t cmd[] = {0x08, 0x09, 0x2a, 0x02, 0x08, (uint8_t)p};

		zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_NFC, cmd, sizeof(cmd), out,
					     sizeof(out), &out_len, &action),
			      0, "NFC page %u", p);
		r = decode_resp(out, out_len);
		nfc_count = r.page_count ? r.page_count : 1;
		nfc_rom |= rom_in_dump(&r);
	}
	zassert_true(nfc_rom, "NFC GetConfig must keep the ROMs");

	/* LoRaWAN GetParam(sensors 11): an explicit request still reads it. */
	in_len = unhex("08091a031a010b", in, sizeof(in)); /* seq9 get_param{sensors:[11]} */
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 51, &out_len, &action),
		      0, "get_param");
	r = decode_resp(out, out_len);
	zassert_equal(r.which_body, Response_config_dump_tag, "which=%d", r.which_body);
	zassert_true(r.body.config_dump.sensors.has_sensor1_rom, "GetParam must return the ROM");
}

/* Review of #400: the P2P radio parameters are left out of a LoRaWAN device's
 * radio get_config (its DR0 dump keeps the v1.5.0 page count), kept on a P2P
 * device and over NFC. */
static bool radio_dump_has_p2p(enum app_cmd_transport tp)
{
	uint8_t out[256];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	bool found = false;
	uint32_t count = 1;

	for (uint32_t p = 0; p < count && p < 32; p++) {
		/* seq9 get_config{page:p} */
		const uint8_t cmd[] = {0x08, 0x09, 0x2a, 0x02, 0x08, (uint8_t)p};
		app_cmd_stream_cancel(); /* host-driven here: no NOT_READY for page p */

		zassert_equal(
			app_cmd_handle(tp, cmd, sizeof(cmd), out, sizeof(out), &out_len, &action),
			0, "page %u", p);
		Response r = decode_resp(out, out_len);

		count = r.page_count ? r.page_count : 1;
		found |= r.body.config_dump.has_p2p;
	}
	return found;
}

ZTEST(cmd, test_get_config_p2p_group_only_on_a_p2p_device)
{
	reset_cfg();
	g_app_config.radio_mode = APP_CONFIG_RADIO_MODE_LORAWAN;
	zassert_false(radio_dump_has_p2p(APP_CMD_TRANSPORT_LRW),
		      "a LoRaWAN device's LoRaWAN GetConfig must leave the p2p group out");
	zassert_true(radio_dump_has_p2p(APP_CMD_TRANSPORT_NFC), "NFC GetConfig keeps it");

	g_app_config.radio_mode = APP_CONFIG_RADIO_MODE_P2P;
	zassert_true(radio_dump_has_p2p(APP_CMD_TRANSPORT_P2P), "a P2P device dumps it over P2P");
	reset_cfg();
}

/* P2P is budget-limited like LoRaWAN, and request_page() lays its streamed
 * pages out as LoRaWAN, so page 0 must skip the ROMs as well — otherwise its
 * page_count (and layout) would disagree with the pages that follow. */
ZTEST(cmd, test_get_config_skips_slot_roms_over_p2p)
{
	uint8_t in[16];
	size_t in_len = unhex("08092a00", in, sizeof(in)); /* seq9 get_config{} */

	reset_cfg();
	rom_free_stream(APP_CMD_TRANSPORT_P2P, in, in_len);
}

/* #425: a GetConfig over LoRaWAN keeps the fixed 30 B field pages at any DR, and
 * at the 11 B tier (US915 DR0, AU915/AS923 DR2) a paged ConfigDump cannot fit at
 * all (~13 B minimum), so the answer is a compact BUDGET_TOO_SMALL with the seq. */
ZTEST(cmd, test_get_config_layout_and_11b_floor)
{
	uint8_t in[8], out[64];
	size_t in_len = unhex("08092a00", in, sizeof(in)); /* seq9 get_config{} */
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	Response r;
	pb_istream_t is;
	uint32_t count51;

	reset_cfg();
	g_app_config.interval_report = 900;
	g_app_config.interval_sample = 60;

	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 51, &out_len, &action),
		      0, "51 B");
	r = (Response)Response_init_zero;
	is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode 51 B");
	count51 = r.page_count;
	app_cmd_stream_cancel();

	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, sizeof(out), &out_len,
				     &action),
		      0, "64 B");
	r = (Response)Response_init_zero;
	is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode 64 B");
	zassert_equal(r.page_count, count51, "layout must not depend on DR >= 51 B");

	app_cmd_stream_cancel();
	zassert_equal(app_cmd_handle(APP_CMD_TRANSPORT_LRW, in, in_len, out, 11, &out_len, &action),
		      0, "11 B");
	zassert_true(out_len <= 11, "%zu B", out_len);
	r = (Response)Response_init_zero;
	is = pb_istream_from_buffer(out + 1, out_len - 1);
	zassert_true(pb_decode(&is, Response_fields, &r), "decode 11 B");
	zassert_equal(r.which_body, Response_error_tag, "which=%d", r.which_body);
	zassert_equal(r.body.error.code, Response_Error_Code_BUDGET_TOO_SMALL, "code");
	zassert_equal(r.seq, 9, "seq");
	app_cmd_stream_cancel();
}

/* ---- #425 host-driven pages over NFC (GetInfo.page / W1Scan.page) ---------- */

/* Send Command{seq, get_info{page}} over `tp` into a `cap`-byte reply. */
static size_t nfc_get_info(enum app_cmd_transport tp, uint32_t seq, bool has_page, uint32_t page,
			   uint8_t *out, size_t cap)
{
	Command cmd = Command_init_zero;
	uint8_t in[32];
	size_t out_len = 0;
	enum app_cmd_action act = APP_CMD_ACTION_NONE;

	cmd.seq = seq;
	cmd.which_body = Command_get_info_tag;
	cmd.body.get_info.has_page = has_page;
	cmd.body.get_info.page = page;
	pb_ostream_t os = pb_ostream_from_buffer(in, sizeof(in));

	zassert_true(pb_encode(&os, Command_fields, &cmd), "encode GetInfo");
	zassert_equal(app_cmd_handle(tp, in, os.bytes_written, out, cap, &out_len, &act), 0,
		      "handle GetInfo page %u", page);
	zassert_equal(act, APP_CMD_ACTION_NONE, "no stream / action over the host channel");
	zassert_true(out_len <= cap, "page %u: %zu B > cap %zu", page, out_len, cap);
	return out_len;
}

static void nfc_info_setup(size_t alarms)
{
	static const uint8_t token[16] = {0xA1, 0xB2, 0xC3, 0xD4, 5,  6,  7,  8,
					  9,    10,   11,   12,   13, 14, 15, 16};
	static const uint8_t deveui[8] = {0x58, 0x76, 0x07, 0x02, 0x3D, 0xD6, 0xFA, 0x91};

	reset_cfg();
	g_app_config.serial_number = 2162165682u;
	memcpy(g_app_config.claim_token, token, sizeof(token));
	memcpy(g_app_config.radio_deveui, deveui, sizeof(deveui));
	APP_SENSOR_MB_F(&g_app_sensor_data, BATTERY_VOLTAGE) = 3.3f;
	test_set_active_alarm_count(alarms);
}

/* Read every page of an Info over `tp` at `cap` (page 0 without `page`, then
 * GetInfo{page=i}); check the paging invariants and that every field and alarm
 * arrives exactly once. Returns the page count. */
static uint32_t nfc_read_info_pages(enum app_cmd_transport tp, size_t cap, size_t alarms)
{
	uint8_t out[256];
	size_t len = nfc_get_info(tp, 7, false, 0, out, cap);
	Response r = decode_resp(out, len);
	uint32_t count = r.page_count ? r.page_count : 1;
	size_t seen_alarms = 0;
	int seen_serial = 0, seen_token = 0, seen_eui = 0, seen_battery = 0;

	for (uint32_t p = 0; p < count; p++) {
		if (p > 0) {
			len = nfc_get_info(tp, 7, true, p, out, cap);
			r = decode_resp(out, len);
		}
		zassert_equal(r.which_body, Response_info_tag, "page %u: Info expected (%d)", p,
			      r.which_body);
		zassert_equal(r.seq, 7, "page %u: seq", p);
		if (count > 1) {
			zassert_equal(r.page_index, p, "page_index %u != %u", r.page_index, p);
			zassert_equal(r.page_count, count, "page_count drift on page %u", p);
		}
		seen_alarms += count_info_active_alarms(out, len);
		seen_serial += r.body.info.serial_number == 2162165682u;
		seen_token += r.body.info.has_claim_token;
		seen_eui += r.body.info.has_dev_eui;
		seen_battery += r.body.info.battery == 3300;
	}
	zassert_equal(seen_alarms, alarms, "%zu of %zu alarms", seen_alarms, alarms);
	zassert_equal(seen_serial, 1, "serial on %d pages", seen_serial);
	zassert_equal(seen_battery, 1, "battery on %d pages", seen_battery);
	if (tp == APP_CMD_TRANSPORT_NFC) {
		zassert_equal(seen_token, 1, "claim_token on %d pages", seen_token);
		zassert_equal(seen_eui, 1, "dev_eui on %d pages", seen_eui);
	}

	/* One past the end: OUT_OF_RANGE on the page field. */
	len = nfc_get_info(tp, 7, true, count, out, cap);
	r = decode_resp(out, len);
	zassert_equal(r.which_body, Response_error_tag, "past the end must be an error");
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "code %d",
		      r.body.error.code);
	zassert_equal(r.body.error.fault_field, 1, "fault_field = page");
	return count;
}

/* An Info that fits the NFC frame is one unpaged answer, as before. */
ZTEST(cmd, test_nfc_info_fits_unpaged)
{
	uint8_t out[256];

	nfc_info_setup(5);
	size_t len = nfc_get_info(APP_CMD_TRANSPORT_NFC, 7, false, 0, out, 231);
	Response r = decode_resp(out, len);

	zassert_equal(r.page_count, 0, "no page fields when it fits");
	zassert_equal(count_info_active_alarms(out, len), 5, "all alarms");
	zassert_equal(nfc_read_info_pages(APP_CMD_TRANSPORT_NFC, 231, 5), 1, "one page");
}

/* Every alarm active at the mailbox frame (231 B): paged instead of trimmed,
 * host-driven, NFC-only fields included, nothing lost or duplicated. */
ZTEST(cmd, test_nfc_info_paged_at_mailbox_frame)
{
	nfc_info_setup(25);
	zassert_true(nfc_read_info_pages(APP_CMD_TRANSPORT_NFC, 231, 25) >= 2,
		     "25 alarms must not fit one 231 B frame");
}

/* A much smaller buffer still delivers everything, just over more pages. */
ZTEST(cmd, test_nfc_info_paged_small_frame)
{
	nfc_info_setup(10);
	uint32_t n = nfc_read_info_pages(APP_CMD_TRANSPORT_NFC, 51, 10);

	zassert_true(n >= 3, "expected several pages at 51 B, got %u", n);
	/* Vendor channel pages the same way (no NFC-only fields there). */
	nfc_read_info_pages(APP_CMD_TRANSPORT_VENDOR, 51, 10);
}

extern int test_w1_scan_host_page(const uint8_t roms[][8], size_t n, uint32_t seq, uint32_t page,
				  uint8_t *out, size_t cap, size_t *out_len);

/* W1Scan over the host channels: fits whole at the mailbox frame; at a small
 * frame it is split by ROM, page by page, in bus order. */
ZTEST(cmd, test_w1_scan_host_pages)
{
	const uint8_t roms[4][8] = {{0x28, 1}, {0x28, 2}, {0x28, 3}, {0x28, 4}};
	uint8_t out[64];
	size_t len = 0;

	zassert_equal(test_w1_scan_host_page(roms, 4, 9, 0, out, 231, &len), 0, "231 B");
	Response r = decode_resp(out, len);

	zassert_equal(r.body.w1_scan.rom_count, 4, "all ROMs in one frame");
	zassert_equal(r.page_count, 0, "unpaged");

	zassert_equal(test_w1_scan_host_page(roms, 4, 9, 0, out, 30, &len), 0, "30 B page 0");
	r = decode_resp(out, len);
	uint32_t count = r.page_count;
	uint8_t next = 1;

	zassert_true(count >= 2, "expected pages at 30 B (count %u)", count);
	for (uint32_t p = 0; p < count; p++) {
		zassert_equal(test_w1_scan_host_page(roms, 4, 9, p, out, 30, &len), 0, "page %u",
			      p);
		zassert_true(len <= 30, "page %u: %zu B", p, len);
		r = decode_resp(out, len);
		zassert_equal(r.seq, 9, "seq");
		zassert_equal(r.page_index, p, "page_index");
		zassert_equal(r.page_count, count, "page_count");
		for (pb_size_t i = 0; i < r.body.w1_scan.rom_count; i++) {
			zassert_equal(r.body.w1_scan.rom[i].bytes[1], next, "ROM order");
			next++;
		}
	}
	zassert_equal(next, 5, "all 4 ROMs once");

	zassert_equal(test_w1_scan_host_page(roms, 4, 9, count, out, 30, &len), 0, "past end");
	r = decode_resp(out, len);
	zassert_equal(r.body.error.code, Response_Error_Code_OUT_OF_RANGE, "past the end");
}

/* ---- #460 F3: the one executor of deferred actions (NFC, LoRaWAN, P2P) ---- */

extern int test_run_settings_save_calls;
extern int test_run_settings_save_ret;
extern int test_run_device_reset_calls;
extern int test_run_factory_reset_calls;
extern int test_run_vendor_reset_calls;
extern const uint8_t *test_run_vendor_reset_key;
extern int test_run_counters_save_calls;
extern int test_run_rejoin_calls;
extern int test_run_reset_link_calls;
extern jmp_buf *test_reboot_jmp;
extern int test_reboot_calls;

static void run_action_reset(void)
{
	test_run_settings_save_calls = 0;
	test_run_settings_save_ret = 0;
	test_run_device_reset_calls = 0;
	test_run_factory_reset_calls = 0;
	test_run_vendor_reset_calls = 0;
	test_run_vendor_reset_key = NULL;
	test_run_counters_save_calls = 0;
	test_run_rejoin_calls = 0;
	test_run_reset_link_calls = 0;
	g_claim_active_calls = 0;
}

/* Run one action; returns how many reboots it reached (0 or 1). The stubs of
 * the save/reset callees return instead of rebooting, so a rebooting action
 * reaches the executor's own reboot, which unwinds back here. */
static int run_action(enum app_cmd_action action)
{
	jmp_buf env;

	test_reboot_calls = 0;
	test_reboot_jmp = &env;
	if (setjmp(env) == 0) {
		app_cmd_run_action(action);
	}
	test_reboot_jmp = NULL;

	return test_reboot_calls;
}

static int run_action_calls(void)
{
	return test_run_settings_save_calls + test_run_device_reset_calls +
	       test_run_factory_reset_calls + test_run_vendor_reset_calls +
	       test_run_counters_save_calls + test_run_rejoin_calls + test_run_reset_link_calls +
	       g_claim_active_calls;
}

/* Every action of the union table reaches its one callee, once, and reboots
 * unless it is one of the two that stay up. REBOOT and LRW_RESET have no
 * callee to count; the reboot classification below covers them. */
ZTEST(cmd, test_run_action_executes_each_action_once)
{
	static const struct {
		enum app_cmd_action action;
		int *calls;
		int reboots;
	} cases[] = {
		{APP_CMD_ACTION_SETTINGS_SAVE, &test_run_settings_save_calls, 1},
		{APP_CMD_ACTION_SECRET_KEY_SAVE, &test_run_settings_save_calls, 1},
		{APP_CMD_ACTION_DEVICE_RESET, &test_run_device_reset_calls, 1},
		{APP_CMD_ACTION_FACTORY_RESET, &test_run_factory_reset_calls, 1},
		{APP_CMD_ACTION_VENDOR_RESET, &test_run_vendor_reset_calls, 1},
		{APP_CMD_ACTION_COUNTERS_SAVE, &test_run_counters_save_calls, 0},
		{APP_CMD_ACTION_LRW_JOIN, &test_run_rejoin_calls, 0},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		run_action_reset();
		zassert_equal(run_action(cases[i].action), cases[i].reboots, "action %d: reboot",
			      cases[i].action);
		zassert_equal(*cases[i].calls, 1, "action %d: its callee once", cases[i].action);
		zassert_equal(run_action_calls(), 1, "action %d: nothing else", cases[i].action);
	}

	zassert_equal(run_action(APP_CMD_ACTION_REBOOT), 1, "reboot reboots");
	run_action_reset();
	zassert_equal(run_action(APP_CMD_ACTION_LRW_RESET), 1, "radio session reset reboots");
	zassert_equal(test_run_reset_link_calls, 1, "after forgetting the link");

	run_action_reset();
	(void)run_action(APP_CMD_ACTION_VENDOR_RESET);
	zassert_equal_ptr(test_run_vendor_reset_key, app_cmd_take_pending_vendor_secret_key(),
			  "vendor_reset installs the key staged by its request");
}

ZTEST(cmd, test_run_action_calibration_and_claim)
{
	run_action_reset();
	g_app_config.calibration = false;
	zassert_equal(run_action(APP_CMD_ACTION_ENTER_CALIBRATION), 1, "reboots");
	zassert_true(g_app_config.calibration, "the staging config carries calibration=true");
	zassert_equal(test_run_settings_save_calls, 1, "and is saved (+ reboot)");
	g_app_config.calibration = false;

	/* #471: the token is saved first, only then the claim latch flips, then the
	 * reboot (a second, no-op save). */
	run_action_reset();
	g_claim_active_saves_before = -1;
	zassert_equal(run_action(APP_CMD_ACTION_CLAIM_ACTIVE_SAVE), 1, "reboots");
	zassert_equal(g_claim_active_calls, 1, "claim window re-opened");
	zassert_equal(g_claim_active_saves_before, 1, "latch flips after the token save");
	zassert_equal(test_run_settings_save_calls, 2, "then save + reboot");
}

ZTEST(cmd, test_run_action_none_and_page_stream_do_nothing)
{
	run_action_reset();
	zassert_equal(run_action(APP_CMD_ACTION_NONE), 0, "NONE stays up");
	zassert_equal(run_action(APP_CMD_ACTION_PAGE_STREAM), 0, "PAGE_STREAM stays up");
	zassert_equal(run_action_calls(), 0, "no callee for NONE / PAGE_STREAM");
}

/* #503: a save that fails still reboots, as the sender was promised, and a
 * failed claim-token save never flips the claim latch. */
ZTEST(cmd, test_run_action_failed_save_still_reboots)
{
	static const enum app_cmd_action saves[] = {
		APP_CMD_ACTION_SETTINGS_SAVE,
		APP_CMD_ACTION_SECRET_KEY_SAVE,
		APP_CMD_ACTION_ENTER_CALIBRATION,
		APP_CMD_ACTION_CLAIM_ACTIVE_SAVE,
	};

	for (size_t i = 0; i < ARRAY_SIZE(saves); i++) {
		run_action_reset();
		test_run_settings_save_ret = -EIO;
		zassert_equal(run_action(saves[i]), 1, "action %d: reboots anyway", saves[i]);
		zassert_equal(test_run_settings_save_calls, 1, "action %d: one save attempt",
			      saves[i]);
		zassert_equal(g_claim_active_calls, 0, "action %d: latch untouched", saves[i]);
	}

	g_app_config.calibration = false;
}

/* NFC shows its LED result before exactly these: every action that ends in a
 * reboot, and none of the two that do not. */
ZTEST(cmd, test_action_reboots_classification)
{
	static const enum app_cmd_action reboots[] = {
		APP_CMD_ACTION_SETTINGS_SAVE,     APP_CMD_ACTION_REBOOT,
		APP_CMD_ACTION_DEVICE_RESET,      APP_CMD_ACTION_FACTORY_RESET,
		APP_CMD_ACTION_VENDOR_RESET,      APP_CMD_ACTION_ENTER_CALIBRATION,
		APP_CMD_ACTION_LRW_RESET,         APP_CMD_ACTION_SECRET_KEY_SAVE,
		APP_CMD_ACTION_CLAIM_ACTIVE_SAVE,
	};
	static const enum app_cmd_action stays[] = {
		APP_CMD_ACTION_NONE,
		APP_CMD_ACTION_LRW_JOIN,
		APP_CMD_ACTION_COUNTERS_SAVE,
		APP_CMD_ACTION_PAGE_STREAM,
	};

	for (size_t i = 0; i < ARRAY_SIZE(reboots); i++) {
		zassert_true(app_cmd_action_reboots(reboots[i]), "action %d reboots", reboots[i]);
	}
	for (size_t i = 0; i < ARRAY_SIZE(stays); i++) {
		zassert_false(app_cmd_action_reboots(stays[i]), "action %d does not reboot",
			      stays[i]);
	}
}

ZTEST_SUITE(cmd, NULL, NULL, NULL, NULL, NULL);

/* #430: AlarmEvent carries rule / slot / channel; sensor_type (field 11) is
 * sent only for a 1-Wire slot event, e.g. TYPE_SENSOR_MISMATCH (rule 0xFF)
 * with value = the detected type; a motherboard event stays without it. */
ZTEST(cmd, test_alarm_report_sensor_type_only_for_slot_events)
{
	const struct app_cmd_alarm_event ev[] = {
		{.rule = 0xFF,
		 .slot = 2,
		 .channel = 0,
		 .type = 5,
		 .sensor_type = 3,
		 .has_value = true,
		 .value = 2},
		{.rule = 3,
		 .slot = 0,
		 .channel = 1,
		 .type = 2,
		 .sensor_type = 1,
		 .has_value = true,
		 .value = 133},
		{.rule = 4,
		 .slot = 1,
		 .channel = 2,
		 .type = 1,
		 .sensor_type = 3,
		 .has_value = true,
		 .value = -500},
	};
	uint8_t out[64];
	size_t len = 0;

	zassert_ok(app_cmd_build_alarm_report(0, 3, false, ev, 3, 0, 1, out, sizeof(out), &len));

	AlarmReport r = AlarmReport_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, len - 1); /* skip version byte */

	zassert_true(pb_decode(&is, AlarmReport_fields, &r), "decode");
	zassert_equal(r.events_count, 3);
	zassert_equal(r.events[0].type, AlarmEvent_Type_TYPE_SENSOR_MISMATCH);
	zassert_equal(r.events[0].rule, 0xFF);
	zassert_equal(r.events[0].slot, 2);
	zassert_true(r.events[0].has_sensor_type && r.events[0].sensor_type == 3,
		     "expected type on the mismatch event");
	zassert_true(r.events[0].has_value && r.events[0].value == 2, "detected type");
	zassert_false(r.events[1].has_sensor_type, "motherboard event without sensor_type");
	zassert_equal(r.events[1].rule, 3);
	zassert_equal(r.events[1].channel, 1);
	zassert_true(r.events[2].has_sensor_type && r.events[2].sensor_type == 3);
	zassert_equal(r.events[2].slot, 1);
	zassert_equal(r.events[2].channel, 2);
	zassert_equal(r.events[2].value, -500);
}

/* F-HIL-11: more events than one report holds is -EMSGSIZE (the caller pages
 * the batch), never a silently truncated report. */
ZTEST(cmd, test_alarm_report_rejects_more_events_than_it_holds)
{
	struct app_cmd_alarm_event ev[9] = {0};
	uint8_t out[256];
	size_t len = 0;

	zassert_equal(app_cmd_build_alarm_report(0, 9, true, ev, 9, 0, 1, out, sizeof(out), &len),
		      -EMSGSIZE);
	zassert_ok(app_cmd_build_alarm_report(0, 8, true, ev, 8, 0, 1, out, sizeof(out), &len));
}

/* #498: the sensors ids folded into cap_gpio_mode / cap_gpio_input_a/_b
 * (3/4/7/19/20/21) are reserved; an old host's SetParam / GetParam on them gets
 * BAD_REQUEST with fault_field 300 + id, not a silent no-op ACK. */
ZTEST(cmd, test_removed_sensor_ids_are_bad_request)
{
	static const uint8_t ids[] = {3, 4, 7, 19, 20, 21};
	Response r;
	char hex[32];

	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		reset_cfg();
		/* seq5 set_param{sensors{<id>: 1}} */
		unsigned int key = ids[i] << 3; /* varint field key, wire type 0 */

		if (key < 0x80) {
			snprintf(hex, sizeof(hex), "080512042202%02x01", key);
		} else {
			snprintf(hex, sizeof(hex), "080512052203%02x%02x01", (key & 0x7f) | 0x80,
				 key >> 7);
		}
		handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
		zassert_equal(r.seq, 5, "id %u seq", ids[i]);
		zassert_equal(r.which_body, Response_error_tag, "set id %u not rejected", ids[i]);
		zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "set id %u",
			      ids[i]);
		zassert_equal(r.body.error.fault_field, 300 + ids[i], "set id %u fault", ids[i]);

		/* seq5 get_param{sensors_field: <id>} */
		snprintf(hex, sizeof(hex), "08051a0218%02x", ids[i]);
		handle_via(APP_CMD_TRANSPORT_NFC, hex, &r);
		zassert_equal(r.which_body, Response_error_tag, "get id %u not rejected", ids[i]);
		zassert_equal(r.body.error.code, Response_Error_Code_BAD_REQUEST, "get id %u",
			      ids[i]);
		zassert_equal(r.body.error.fault_field, 300 + ids[i], "get id %u fault", ids[i]);
	}

	/* The replacement fields still work: set cap_gpio_input_a (28) = pulse (3). */
	reset_cfg();
	handle_via(APP_CMD_TRANSPORT_NFC, "080512052203e00103", &r);
	zassert_not_equal(r.which_body, Response_error_tag, "id 28 rejected");
	zassert_equal(g_app_config.cap_gpio_input_a, APP_CONFIG_GPIO_INPUT_PULSE, "id 28 not set");
}

/* req_events errors split like req_history: malformed selector = BAD_REQUEST,
 * bad values = OUT_OF_RANGE, a valid one reaches the event log (stub: empty). */
ZTEST(cmd, test_req_events_errors)
{
	static const struct {
		const char *hex;
		Response_Error_Code code;
	} c[] = {
		{"08078a02031a0105", Response_Error_Code_BAD_REQUEST},            /* ranges [5] */
		{"08078a02071a020102220103", Response_Error_Code_BAD_REQUEST},    /* both */
		{"08078a02041a020a00", Response_Error_Code_OUT_OF_RANGE},         /* count 0 */
		{"08078a02081a06ffffffff0f02", Response_Error_Code_OUT_OF_RANGE}, /* wraps */
		{"08078a02082206ffffffff0f01", Response_Error_Code_OUT_OF_RANGE}, /* seq wraps */
		{"08078a02041a020a02", Response_Error_Code_HISTORY_UNAVAILABLE},  /* valid */
	};
	Response r;

	reset_cfg();
	for (size_t i = 0; i < ARRAY_SIZE(c); i++) {
		handle_via(APP_CMD_TRANSPORT_LRW, c[i].hex, &r);
		zassert_equal(r.which_body, Response_error_tag, "case %zu", i);
		zassert_equal(r.body.error.code, c[i].code, "case %zu: code %d", i,
			      r.body.error.code);
	}
}

/* Event log PoC: req_events_page over NFC returns one AlarmReport page with
 * the cursor fields; six worst-case events fit one NFC response. */
ZTEST(cmd, test_req_events_page_nfc)
{
	uint8_t out[256];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	/* seq=5, req_events_page (field 34) { start_seq = 10 } */
	const uint8_t req[] = {0x08, 0x05, 0x92, 0x02, 0x02, 0x08, 0x0a};

	reset_cfg();
	int ret = app_cmd_handle(APP_CMD_TRANSPORT_NFC, req, sizeof(req), out, sizeof(out),
				 &out_len, &action);
	zassert_equal(ret, 0, "app_cmd_handle ret %d", ret);
	zassert_true(out_len <= 231, "NFC page %u B over one FTM frame", (unsigned)out_len);

	Response r = Response_init_zero;
	pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);

	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_equal(r.which_body, Response_event_page_tag);
	const AlarmReport *e = &r.body.event_page;

	zassert_equal(e->events_count, 6);
	zassert_equal(e->first_seq, 10);
	zassert_true(e->has_more);
	zassert_equal(e->next_seq, 0xfffffff0u);
	zassert_false(e->events[0].has_seq, "first follows first_seq");
	zassert_true(e->events[1].has_seq);

	/* Not over LoRaWAN */
	size_t l2 = 0;

	ret = app_cmd_handle(APP_CMD_TRANSPORT_LRW, req, sizeof(req), out, sizeof(out), &l2,
			     &action);
	is = pb_istream_from_buffer(out + 1, l2 - 1);
	r = (Response)Response_init_zero;
	zassert_true(pb_decode(&is, Response_fields, &r), "decode");
	zassert_equal(r.which_body, Response_error_tag);
}
