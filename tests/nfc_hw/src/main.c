/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * native_sim suite linking the REAL app_nfc.c against an emulated ST25DV (see
 * emul_st25dv.c) — issue #361. First two tests establish that the harness
 * itself works; the rest cover the claim window (#415): a provisioned device is
 * ACTIVE by default and a decrypted command — secret_key or vendor_token — no
 * longer closes it (the #308 implicit close is gone; only claim_done does).
 */

#include "app_nfc.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_led.h"

#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "emul_st25dv.h"

/* Claim window states are exposed as APP_NFC_CLAIM_ACTIVE / APP_NFC_CLAIM_DONE
 * (app_nfc.h); app_nfc_claim_state_get() returns the raw uint8_t. */

static void nfc_hw_before(void *fixture)
{
	ARG_UNUSED(fixture);
	st25dv_emul_reset();
	memset(&g_app_config, 0, sizeof(g_app_config));
	/* app_nfc.c's claim state (m_claim_state) is a private static that survives
	 * across tests in the same ztest binary — CONFIG_SETTINGS_NONE makes
	 * app_nfc_init()'s settings_load_subtree("clm") a no-op, so it does NOT
	 * reset to the ACTIVE default on its own. Force it back explicitly. */
	app_nfc_claim_active("test");
}

/* #471: the claim latch fails closed. Legacy 0/1 open the window, 2 closes it;
 * an unknown byte, a wrong length or a failed read close it too, so corrupted
 * NVS on a claimed unit never re-exposes the claim_token. */
ZTEST(nfc_hw, test_clm_latch_fails_closed)
{
	static const struct {
		uint8_t value;
		size_t len;
		int read_ret;
		uint8_t expect;
	} cases[] = {
		{0, 1, 0, APP_NFC_CLAIM_ACTIVE},    {1, 1, 0, APP_NFC_CLAIM_ACTIVE},
		{2, 1, 0, APP_NFC_CLAIM_DONE},      {0x7F, 1, 0, APP_NFC_CLAIM_DONE},
		{0xFF, 1, 0, APP_NFC_CLAIM_DONE},   {1, 2, 0, APP_NFC_CLAIM_DONE},
		{1, 1, -EIO, APP_NFC_CLAIM_DONE},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		uint8_t buf[2] = {cases[i].value, cases[i].value};

		app_nfc_claim_active("test");
		(void)app_nfc_test_clm_load(buf, cases[i].len, cases[i].read_ret);
		zassert_equal(app_nfc_claim_state_get(), cases[i].expect,
			      "case %zu (value %u len %zu read %d): state %u", i, cases[i].value,
			      cases[i].len, cases[i].read_ret, app_nfc_claim_state_get());
	}
}

ZTEST(nfc_hw, test_init_succeeds_on_empty_tag)
{
	zassert_equal(app_nfc_init(), 0, "app_nfc_init failed against the emulated ST25DV");
}

/* ---- FTM mailbox (#313) ---------------------------------------------------- */

#define GPO_RF_PUT_MSG_EN 0x10
#define GPO_RF_WRITE_EN   0x40
#define GPO_EN            0x80
#define MB_CTRL_MB_EN     0x01
#define MB_CTRL_HOST_PUT  0x02
#define MB_CTRL_RF_PUT    0x04

/* AES-CCM(secret_key = 000102..0f, serial 0, counter 1..2) of Command{get_info}
 * and AES-CCM(vendor_token = 101112..1f, counter 3) of the same — direction
 * request, from sticker_nfc_frame.py, same wire contract as tests/nfc_crypto. */
#define KEY_HEX        "000102030405060708090a0b0c0d0e0f"
#define VND_KEY_HEX    "101112131415161718191a1b1c1d1e1f"
#define GETINFO_C1     "00000000000000019798f777cd12b7b425c5893eb72a63479ec93ec8"
#define GETINFO_C2     "0000000000000002a74df0cb60de2c4225f8dd4459690b9125da17ec"
#define VND_GETINFO_C3 "0000000000000003548d0343ec24ecb0eaeadfa4b80aa2b4c35a5376"

static size_t unhex_local(const char *hex, uint8_t *out, size_t cap)
{
	size_t n = 0;

	for (; hex[0] && hex[1] && n < cap; hex += 2, n++) {
		char b[3] = {hex[0], hex[1], 0};

		out[n] = (uint8_t)strtoul(b, NULL, 16);
	}
	return n;
}

/* The "phone": drives the RF side of the mailbox from a cooperative thread so it
 * interleaves with app_nfc_poll()'s (blocking) mb_serve_locked() running in the
 * test thread. Each entry is one [chan][wire] request; the reply is read back
 * and its channel byte captured. After the last request it drops the RF field so
 * the session ends. */
struct mb_phone {
	const uint8_t *const *reqs;
	const size_t *req_lens;
	size_t n;
	bool no_read; /* put the requests but never read a reply (phone lifted early) */
	uint8_t reply_chan[8];
	size_t reply_len[8];
	int put_err[8];
	enum app_nfc_led_state led_during; /* LED state right after the first request */
};

static K_THREAD_STACK_DEFINE(phone_stack, 3072);
static struct k_thread phone_thread;

static void mb_phone_fn(void *a, void *b, void *c)
{
	struct mb_phone *ph = a;
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_msleep(50); /* let app_nfc_poll() reach its serve loop first */
	st25dv_emul_rf_set_mb_en(true);

	for (size_t i = 0; i < ph->n; i++) {
		ph->put_err[i] = st25dv_emul_rf_put_message(ph->reqs[i], ph->req_lens[i]);
		if (ph->put_err[i]) {
			continue;
		}
		if (ph->no_read) {
			/* Wait until the firmware has answered, then "lift" without reading. */
			for (int spin = 0; spin < 150 && !(st25dv_emul_mb_ctrl() & MB_CTRL_HOST_PUT);
			     spin++) {
				k_msleep(5);
			}
			if (i == 0) {
				ph->led_during = app_nfc_led_state_get();
			}
			continue;
		}
		/* Poll for the firmware's reply (bounded). */
		uint8_t reply[256];
		size_t rlen = 0;

		for (int spin = 0; spin < 150; spin++) {
			if (st25dv_emul_rf_read_message(reply, sizeof(reply), &rlen) == 0) {
				ph->reply_chan[i] = reply[0];
				ph->reply_len[i] = rlen;
				break;
			}
			k_msleep(5);
		}
		if (i == 0) {
			ph->led_during = app_nfc_led_state_get(); /* session still running */
		}
	}

	/* Give a rejected-frame case a moment to be seen as "no reply", then drop the
	 * field so mb_serve_locked() exits and app_nfc_poll() returns. */
	k_msleep(50);
	st25dv_emul_set_field_on(false);
}

/* Init with the mailbox authorised + a field present, and the crypto identity
 * the golden frames are sealed against. */
static void mb_bring_up(const char *key_hex)
{
	zassert_equal(app_nfc_init(), 0, "app_nfc_init failed");
	zassert_true(app_nfc_mailbox_available(), "MB_MODE should be authorised at boot");

	g_app_config.serial_number = 0;
	g_app_config.nonce_counter = 0;
	if (key_hex) {
		unhex_local(key_hex, g_app_config.secret_key, sizeof(g_app_config.secret_key));
	}
	unhex_local(VND_KEY_HEX, g_app_config.vendor_token, sizeof(g_app_config.vendor_token));
	/* Field stays OFF here; the caller turns the RF field on for the mailbox
	 * session. The claim window is ACTIVE by default (nfc_hw_before). */
}

static struct mb_phone run_phone_opt(const uint8_t *const *reqs, const size_t *lens, size_t n,
				      bool no_read)
{
	static struct mb_phone ph;

	ph = (struct mb_phone){.reqs = reqs, .req_lens = lens, .n = n, .no_read = no_read};

	k_thread_create(&phone_thread, phone_stack, K_THREAD_STACK_SIZEOF(phone_stack), mb_phone_fn,
			&ph, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	int ret = app_nfc_poll();

	zassert_true(ret == 0, "app_nfc_poll returned %d", ret);
	k_thread_join(&phone_thread, K_FOREVER);
	return ph;
}

static struct mb_phone run_phone(const uint8_t *const *reqs, const size_t *lens, size_t n)
{
	return run_phone_opt(reqs, lens, n, false);
}

ZTEST(nfc_hw, test_mb_boot_authorises_ftm_and_configures_gpo)
{
	zassert_equal(app_nfc_init(), 0, "app_nfc_init failed");

	zassert_true(app_nfc_mailbox_available(), "mailbox should be available");
	zassert_true(st25dv_emul_mb_mode(), "MB_MODE (static) must be set at boot");

	uint8_t gpo = st25dv_emul_gpo_reg();

	zassert_true(gpo & GPO_RF_PUT_MSG_EN, "GPO RF_PUT_MSG_EN must be set (0x%02x)", gpo);
	zassert_true(gpo & GPO_EN, "GPO_EN must be set (0x%02x)", gpo);
	zassert_true(gpo & GPO_RF_WRITE_EN, "GPO RF_WRITE_EN must be set (0x%02x)", gpo);
	zassert_false(st25dv_emul_mb_ctrl() & MB_CTRL_MB_EN, "MB_EN must be 0 at boot");

	struct app_cmd_info info;

	app_cmd_get_info(&info);
	zassert_false(info.device_status & APP_DEVICE_STATUS_MAILBOX_DOWN,
		      "MAILBOX_DOWN must be clear on a healthy unit");
}

ZTEST(nfc_hw, test_mb_boot_pwd_fail_marks_unavailable)
{
	st25dv_emul_set_pwd_fail(true);

	zassert_equal(app_nfc_init(), 0, "app_nfc_init must still succeed (degraded)");
	zassert_false(app_nfc_mailbox_available(),
		      "mailbox must be unavailable when MB_MODE fails");
	zassert_false(st25dv_emul_mb_mode(), "MB_MODE must not be set when the password fails");

	struct app_cmd_info info;

	app_cmd_get_info(&info);
	zassert_true(info.device_status & APP_DEVICE_STATUS_MAILBOX_DOWN,
		     "device_status must flag MAILBOX_DOWN (bit 13) for the production tester");
}

ZTEST(nfc_hw, test_mb_boot_clears_stuck_mb_en)
{
	/* Simulate a mailbox left enabled by an aborted session that survived a
	 * reset. First init authorises MB_MODE; then force MB_EN on (as a stuck
	 * session would leave it) and check a second init (a reboot) clears it. */
	zassert_equal(app_nfc_init(), 0, "first init");
	st25dv_emul_rf_set_mb_en(true);
	zassert_true(st25dv_emul_mb_ctrl() & MB_CTRL_MB_EN, "precondition: MB_EN set");

	/* A second init (a reboot) must clear the stuck MB_EN before touching EEPROM. */
	zassert_equal(app_nfc_init(), 0, "second init");
	zassert_false(st25dv_emul_mb_ctrl() & MB_CTRL_MB_EN,
		      "boot must clear a stuck MB_EN (0x%02x)", st25dv_emul_mb_ctrl());
}

/* HW validation (phone kept on the tag across an NFC-triggered reboot): the
 * field's GPO edge came before the IRQ was armed and the chip is released
 * (VCC_ON=0), so the phone cannot enable the mailbox. Init must arm one poll
 * pass, or the poll thread waits for the next field change (K_FOREVER). */
ZTEST(nfc_hw, test_mb_boot_with_field_present_arms_initial_poll)
{
	st25dv_emul_set_field_on(true);
	while (app_nfc_wait_event(0) == 0) {
		/* drop the edge of the field set above: at boot it was never seen */
	}
	zassert_equal(app_nfc_init(), 0, "app_nfc_init");
	int armed = app_nfc_wait_event(0);

	st25dv_emul_set_field_on(false);
	zassert_equal(armed, 0, "init must arm an initial poll pass for a field present at boot");
}

/* The phone for the boot-session test: its request is already in the mailbox, so
 * it only waits for the reply, reads it, and lifts. */
struct boot_phone {
	uint8_t reply_chan;
	size_t reply_len;
};

static void boot_phone_fn(void *a, void *b, void *c)
{
	struct boot_phone *ph = a;
	uint8_t reply[256];
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	for (int spin = 0; spin < 200; spin++) {
		if (st25dv_emul_rf_read_message(reply, sizeof(reply), &ph->reply_len) == 0) {
			ph->reply_chan = reply[0];
			break;
		}
		k_msleep(5);
	}
	k_msleep(50);
	st25dv_emul_set_field_on(false);
}

/* HW validation (#414, settings save with the phone kept on the tag): init's own
 * access powered the chip, the phone enabled the mailbox and put its first request
 * at once, and init then cleared MB_EN ("left enabled at boot") and released the
 * chip (LPD high: the VCC loss clears MB_EN too), so the request went unanswered.
 * On an already-configured tag under a field, init must leave the phone's session
 * alone and keep the chip powered, and the initial poll pass must serve it. */
ZTEST(nfc_hw, test_mb_boot_keeps_phone_session_under_field)
{
	const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));

	memset(g_app_config.claim_token, 0xAB, sizeof(g_app_config.claim_token));
	mb_bring_up(KEY_HEX); /* first boot: MB_MODE + GPO written to the EEPROM */
	zassert_equal(gpio_emul_output_get(gpio0, 1), 1, "no field: init must release the chip");

	/* Reboot with the phone on the tag: MB_EN + [0x03] get_basic_info already in. */
	uint8_t frame[] = {0x03, 0x08, 0x01, 0xF2, 0x01, 0x00};

	st25dv_emul_set_field_on(true);
	st25dv_emul_rf_set_mb_en(true);
	zassert_equal(st25dv_emul_rf_put_message(frame, sizeof(frame)), 0, "RF put");
	while (app_nfc_wait_event(0) == 0) {
		/* drop the field edge: at boot it came before the IRQ was armed */
	}

	zassert_equal(app_nfc_init(), 0, "app_nfc_init (reboot)");
	uint8_t ctrl = st25dv_emul_mb_ctrl();

	zassert_true(ctrl & MB_CTRL_MB_EN, "init cleared the phone's MB_EN (0x%02x)", ctrl);
	zassert_true(ctrl & MB_CTRL_RF_PUT, "init dropped the phone's request (0x%02x)", ctrl);
	zassert_equal(gpio_emul_output_get(gpio0, 1), 0, "init released the chip under a field");
	zassert_equal(app_nfc_wait_event(0), 0, "initial poll pass not armed");

	static struct boot_phone ph;

	ph = (struct boot_phone){0};
	k_thread_create(&phone_thread, phone_stack, K_THREAD_STACK_SIZEOF(phone_stack),
			boot_phone_fn, &ph, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_equal(app_nfc_poll(), 0, "app_nfc_poll");
	k_thread_join(&phone_thread, K_FOREVER);

	zassert_true(ph.reply_len > 1, "the boot-time request got no reply (%zu B)", ph.reply_len);
	zassert_equal(ph.reply_chan, 0x03, "reply channel byte");
	zassert_equal(gpio_emul_output_get(gpio0, 1), 1, "field gone: the poll must release the chip");
}

ZTEST(nfc_hw, test_mb_session_cmd_keeps_claim_active_and_advances_nonce)
{
	memset(g_app_config.claim_token, 0xAB, sizeof(g_app_config.claim_token));
	mb_bring_up(KEY_HEX);
	zassert_equal(app_nfc_claim_state_get(), APP_NFC_CLAIM_ACTIVE,
		      "a provisioned unit is claim-active by default");
	st25dv_emul_set_field_on(true); /* now the phone arrives */

	uint8_t req[64];
	size_t rl = unhex_local(GETINFO_C1, req, sizeof(req));
	uint8_t frame[65];

	frame[0] = 0x01; /* chan: owner command */
	memcpy(&frame[1], req, rl);
	const uint8_t *reqs[] = {frame};
	const size_t lens[] = {rl + 1};

	struct mb_phone ph = run_phone(reqs, lens, 1);

	zassert_equal(ph.put_err[0], 0, "RF put failed: %d", ph.put_err[0]);
	zassert_true(ph.reply_len[0] > 1, "no reply received (%zu B)", ph.reply_len[0]);
	zassert_equal(ph.reply_chan[0], 0x01, "reply channel byte");
	zassert_equal(g_app_config.nonce_counter, 1, "nonce must advance to 1");
	zassert_equal(app_nfc_claim_state_get(), APP_NFC_CLAIM_ACTIVE,
		      "#415: a decrypted owner command must NOT close the claim window");
}

ZTEST(nfc_hw, test_mb_session_vendor_keeps_claim_active)
{
	memset(g_app_config.claim_token, 0xAB, sizeof(g_app_config.claim_token));
	mb_bring_up(KEY_HEX);
	zassert_equal(app_nfc_claim_state_get(), APP_NFC_CLAIM_ACTIVE,
		      "a provisioned unit is claim-active by default");
	st25dv_emul_set_field_on(true); /* now the phone arrives */

	uint8_t req[64];
	size_t rl = unhex_local(VND_GETINFO_C3, req, sizeof(req));
	uint8_t frame[65];

	frame[0] = 0x02; /* chan: vendor command */
	memcpy(&frame[1], req, rl);
	g_app_config.nonce_counter = 2; /* accept counter 3 */
	const uint8_t *reqs[] = {frame};
	const size_t lens[] = {rl + 1};

	struct mb_phone ph = run_phone(reqs, lens, 1);

	zassert_equal(ph.put_err[0], 0, "RF put failed: %d", ph.put_err[0]);
	zassert_true(ph.reply_len[0] > 1, "no reply received");
	zassert_equal(ph.reply_chan[0], 0x02, "reply channel byte");
	zassert_equal(app_nfc_claim_state_get(), APP_NFC_CLAIM_ACTIVE,
		      "a vendor command leaves the claim window active (#316/#415)");
}

ZTEST(nfc_hw, test_mb_bad_channel_prefix_rejected)
{
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);

	uint8_t req[64];
	size_t rl = unhex_local(GETINFO_C1, req, sizeof(req));
	uint8_t frame[65];

	/* 0x04 is not a defined channel (0x01 owner / 0x02 vendor / 0x03 plaintext);
	 * an unknown prefix gets no reply and advances nothing. */
	frame[0] = 0x04;
	memcpy(&frame[1], req, rl);
	const uint8_t *reqs[] = {frame};
	const size_t lens[] = {rl + 1};

	struct mb_phone ph = run_phone(reqs, lens, 1);

	zassert_equal(ph.put_err[0], 0, "RF put failed");
	zassert_equal(ph.reply_len[0], 0, "an unknown channel must get no reply (%zu B)",
		      ph.reply_len[0]);
	zassert_equal(g_app_config.nonce_counter, 0, "a rejected frame must not advance the nonce");
}

/* #415/#313: the plaintext channel 0x03 routes a raw Command to the plain_text
 * transport. get_basic_info (the mailbox-only replacement for the inf record)
 * answers with no key and no nonce advance. */
ZTEST(nfc_hw, test_mb_session_plain_get_basic_info)
{
	memset(g_app_config.claim_token, 0xAB, sizeof(g_app_config.claim_token));
	g_app_config.serial_number = 0x12345678;
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);

	/* [0x03] Command{ seq=1, get_basic_info={} } — field 30 (0xF2 0x01), empty. */
	uint8_t frame[] = {0x03, 0x08, 0x01, 0xF2, 0x01, 0x00};
	const uint8_t *reqs[] = {frame};
	const size_t lens[] = {sizeof(frame)};

	struct mb_phone ph = run_phone(reqs, lens, 1);

	zassert_equal(ph.put_err[0], 0, "RF put failed: %d", ph.put_err[0]);
	zassert_true(ph.reply_len[0] > 1, "no basic_info reply (%zu B)", ph.reply_len[0]);
	zassert_equal(ph.reply_chan[0], 0x03, "reply channel byte");
	zassert_equal(g_app_config.nonce_counter, 0, "plain_text must not touch the nonce");
}

/* ---- Field-present hold bounds (#414 review) ------------------------------- */

/* AES-CCM(secret_key = KEY_HEX, serial 0) of Command{seq=1, settings_save={}} at
 * counter 1 and Command{seq=2, reboot={}} at counter 2 — direction request, from
 * sticker_nfc_frame.py (same wire contract as GETINFO_C1/C2 above). */
#define SETTINGS_SAVE_C1 "00000000000000019798e777424a9f4ff48ecc4bde43a43564b14f84"
#define REBOOT_C2        "0000000000000002a74de8cb01a98c6fc3706b64ccf2cf0abd7d2de9"

/* [0x03] Command{ seq=1, get_basic_info={} } — see test_mb_session_plain_get_basic_info. */
static const uint8_t PLAIN_GET_BASIC_INFO[] = {0x03, 0x08, 0x01, 0xF2, 0x01, 0x00};

/* A second cooperative thread for the hold tests: sleeps `delay_ms` while the
 * test thread sits in app_nfc_poll()'s field-present hold, then either probes
 * app_cmd_get_info() (the m_work_q GetInfo path) or runs one plaintext mailbox
 * exchange, recording when it finished. It never drops the field — the test
 * decides whether the hold must end on its own. */
struct hold_probe {
	int32_t delay_ms;
	bool exchange; /* true: one mailbox exchange; false: app_cmd_get_info() */
	bool authed;   /* exchange: owner get_info (GETINFO_C1) instead of plain basic_info */
	int64_t done_ms;
	uint32_t device_status;
	size_t reply_len;
};

static void hold_probe_fn(void *a, void *b, void *c)
{
	struct hold_probe *pr = a;
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_msleep(pr->delay_ms);
	if (pr->exchange) {
		uint8_t frame[65];
		size_t flen;

		if (pr->authed) {
			frame[0] = 0x01; /* chan: owner command */
			flen = 1 + unhex_local(GETINFO_C1, &frame[1], sizeof(frame) - 1);
		} else {
			memcpy(frame, PLAIN_GET_BASIC_INFO, sizeof(PLAIN_GET_BASIC_INFO));
			flen = sizeof(PLAIN_GET_BASIC_INFO);
		}
		st25dv_emul_rf_set_mb_en(true);
		if (st25dv_emul_rf_put_message(frame, flen) == 0) {
			uint8_t reply[256];

			for (int spin = 0; spin < 150; spin++) {
				if (st25dv_emul_rf_read_message(reply, sizeof(reply),
								&pr->reply_len) == 0) {
					break;
				}
				k_msleep(5);
			}
		}
	} else {
		struct app_cmd_info info;

		app_cmd_get_info(&info);
		pr->device_status = info.device_status;
	}
	pr->done_ms = k_uptime_get();
}

static int64_t run_hold(struct hold_probe *pr)
{
	int64_t t0 = k_uptime_get();

	k_thread_create(&phone_thread, phone_stack, K_THREAD_STACK_SIZEOF(phone_stack),
			hold_probe_fn, pr, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	int ret = app_nfc_poll();
	int64_t elapsed = k_uptime_get() - t0;

	zassert_equal(ret, 0, "app_nfc_poll returned %d", ret);
	k_thread_join(&phone_thread, K_FOREVER);
	pr->done_ms -= t0;
	return elapsed;
}

/* Finding 1: app_cmd_get_info() runs on m_work_q (GetInfo-on-join, the
 * clock-sync Info, a LoRaWAN get_info downlink) and reads the claim state. It
 * must not wait on the NFC access lock the poll thread holds for a whole
 * field-present hold / mailbox session — m_work_q's 30 s liveness heartbeat would
 * go stale and the IWDG reset the device. */
ZTEST(nfc_hw, test_get_info_does_not_wait_on_a_held_field)
{
	memset(g_app_config.claim_token, 0xAB, sizeof(g_app_config.claim_token));
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true); /* a phone parked on the tag, no mailbox */

	struct hold_probe pr = {.delay_ms = 1000, .exchange = false};

	run_hold(&pr);
	st25dv_emul_set_field_on(false);

	zassert_true(pr.done_ms < 2000,
		     "app_cmd_get_info() blocked on the NFC lock until %lld ms (probe at 1000 ms)",
		     (long long)pr.done_ms);
	zassert_true(pr.device_status & APP_DEVICE_STATUS_CLAIM_ACTIVE,
		     "claim-active bit read while the poll thread held the tag");
}

/* Finding 2: a field held with no mailbox traffic (a phone left lying on the
 * STICKER) must not keep the chip powered, the CPU out of Stop2 and the access
 * lock taken forever — the hold ends after 120 s. */
ZTEST(nfc_hw, test_field_held_without_mailbox_releases_after_120s)
{
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);

	struct hold_probe pr = {.delay_ms = 0, .exchange = false};
	int64_t elapsed = run_hold(&pr);

	st25dv_emul_set_field_on(false);
	zassert_true(elapsed >= 120000 && elapsed < 122000,
		     "field-present hold ended after %lld ms (expected ~120 s)",
		     (long long)elapsed);
}

/* Finding 2, "longer communication": authenticated mailbox traffic restarts the
 * 120 s hold, so an exchange late in a long tap is served and the release comes
 * 120 s after it, not 120 s after the tap started. */
ZTEST(nfc_hw, test_field_hold_restarts_after_mailbox_traffic)
{
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);

	struct hold_probe pr = {.delay_ms = 100000, .exchange = true, .authed = true};
	int64_t elapsed = run_hold(&pr);

	st25dv_emul_set_field_on(false);
	zassert_true(pr.reply_len > 1, "the exchange at 100 s got no reply (%zu B)", pr.reply_len);
	zassert_true(elapsed >= 100000 + 120000 && elapsed < 100000 + 120000 + 6000,
		     "hold ended after %lld ms (expected ~120 s after the exchange)",
		     (long long)elapsed);
}

/* #485 C6: an unauthenticated (plaintext) exchange is served but must not extend
 * the hold, or anyone with a phone could keep the chip powered and the CPU out
 * of Stop2 indefinitely by repeating get_basic_info. */
ZTEST(nfc_hw, test_field_hold_not_extended_by_plaintext_traffic)
{
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);

	struct hold_probe pr = {.delay_ms = 100000, .exchange = true, .authed = false};
	int64_t elapsed = run_hold(&pr);

	st25dv_emul_set_field_on(false);
	zassert_true(pr.reply_len > 1, "the plain exchange at 100 s got no reply (%zu B)",
		     pr.reply_len);
	zassert_true(elapsed >= 120000 && elapsed < 126000,
		     "hold ended after %lld ms (expected ~120 s from the tap, not extended)",
		     (long long)elapsed);
}

/* Finding 2: without FTM authorised the phone can never enable the mailbox, so
 * app_nfc_poll() returns at once instead of holding the field-present loop. */
ZTEST(nfc_hw, test_poll_returns_at_once_when_mailbox_unavailable)
{
	st25dv_emul_set_pwd_fail(true);
	zassert_equal(app_nfc_init(), 0, "app_nfc_init must still succeed (degraded)");
	zassert_false(app_nfc_mailbox_available(), "precondition: mailbox unavailable");
	st25dv_emul_set_field_on(true);

	int64_t t0 = k_uptime_get();

	zassert_equal(app_nfc_poll(), 0, "app_nfc_poll");
	int64_t elapsed = k_uptime_get() - t0;

	st25dv_emul_set_field_on(false);
	zassert_true(elapsed < 100, "app_nfc_poll held the tag for %lld ms", (long long)elapsed);
}

/* Finding 3: the phone for the deferred-action test. Sends settings_save, reads
 * the Ack, then — still holding its field — re-enables the mailbox the firmware
 * just cleared and sends a reboot, as a phone driver that re-arms MB_EN would. */
struct action_phone {
	size_t reply1_len;
	int put2_err;
	size_t reply2_len;
};

static void action_phone_fn(void *a, void *b, void *c)
{
	struct action_phone *ph = a;
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	uint8_t frame[65];
	uint8_t reply[256];
	size_t rl;

	k_msleep(50); /* let app_nfc_poll() reach its hold loop first */
	st25dv_emul_rf_set_mb_en(true);
	frame[0] = 0x01;
	rl = unhex_local(SETTINGS_SAVE_C1, &frame[1], sizeof(frame) - 1);
	if (st25dv_emul_rf_put_message(frame, rl + 1) == 0) {
		for (int spin = 0; spin < 150; spin++) {
			if (st25dv_emul_rf_read_message(reply, sizeof(reply), &ph->reply1_len) ==
			    0) {
				break;
			}
			k_msleep(5);
		}
	}

	/* Wait for the firmware to close the session (clears MB_EN), then re-arm it. */
	for (int spin = 0; spin < 400 && (st25dv_emul_mb_ctrl() & MB_CTRL_MB_EN); spin++) {
		k_msleep(5);
	}
	st25dv_emul_rf_set_mb_en(true);
	rl = unhex_local(REBOOT_C2, &frame[1], sizeof(frame) - 1);
	ph->put2_err = st25dv_emul_rf_put_message(frame, rl + 1);
	for (int spin = 0; spin < 200; spin++) {
		if (st25dv_emul_rf_read_message(reply, sizeof(reply), &ph->reply2_len) == 0) {
			break;
		}
		k_msleep(5);
	}
	st25dv_emul_set_field_on(false);
}

/* Finding 3: a deferred action ends app_nfc_poll() right after its session, even
 * while the phone still holds the field — so the poll thread runs it at once, and
 * a follow-up command can neither run against the unapplied state nor replace the
 * action (here: a reboot dropping the acked settings save). */
ZTEST(nfc_hw, test_mb_deferred_action_ends_poll_while_field_held)
{
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);

	static struct action_phone ph;

	ph = (struct action_phone){0};
	while (app_nfc_wait_event(0) == 0) {
		/* drain GPO events left by earlier tests: the re-arm check below */
	}
	k_thread_create(&phone_thread, phone_stack, K_THREAD_STACK_SIZEOF(phone_stack),
			action_phone_fn, &ph, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_equal(app_nfc_poll(), 0, "app_nfc_poll");
	enum app_cmd_action action = app_nfc_take_cmd_action();

	k_thread_join(&phone_thread, K_FOREVER);

	zassert_true(ph.reply1_len > 1, "settings_save got no Ack (%zu B)", ph.reply1_len);
	zassert_equal(action, APP_CMD_ACTION_SETTINGS_SAVE, "staged action %d replaced", action);
	zassert_equal(g_app_config.nonce_counter, 1, "the follow-up reboot must not have run");
	zassert_equal(ph.reply2_len, 0, "the follow-up command must get no reply");
	zassert_equal(app_nfc_take_cmd_action(), APP_CMD_ACTION_NONE, "action taken once");
	zassert_equal(app_nfc_wait_event(0), 0,
		      "the poll must be re-armed so a non-rebooting action resumes the tap");
}

/* #552 K-1: the reply write of an action command fails (all I2C retries). The
 * command already ran and its Ack is cached, so a retransmission would only
 * replay the Ack - the action must still be staged, not silently dropped. */
ZTEST(nfc_hw, test_mb_deferred_action_survives_failed_reply_write)
{
	mb_bring_up(KEY_HEX);
	st25dv_emul_set_field_on(true);
	(void)app_nfc_take_cmd_action();
	/* Counter 2 (reboot): an earlier test's counter-1 reply may still be cached. */
	g_app_config.nonce_counter = 1;
	st25dv_emul_inject_mb_write_fail(1000);

	uint8_t frame[65];
	size_t rl = unhex_local(REBOOT_C2, &frame[1], sizeof(frame) - 1);

	frame[0] = 0x01;
	const uint8_t *reqs[] = {frame};
	const size_t lens[] = {rl + 1};
	struct mb_phone ph = run_phone(reqs, lens, 1);

	st25dv_emul_inject_mb_write_fail(0);
	zassert_equal(ph.put_err[0], 0, "RF put failed: %d", ph.put_err[0]);
	zassert_equal(ph.reply_len[0], 0, "no reply can have been written");
	zassert_equal(g_app_config.nonce_counter, 2, "the command must have run");
	zassert_equal(app_nfc_take_cmd_action(), APP_CMD_ACTION_REBOOT,
		      "the deferred action was lost with the failed reply write");
}

/* ---- NFC interaction LED (#414) --------------------------------------------- */

extern int g_led_ch[3]; /* stubs.c: last state per channel, indexed R=0, G=1, Y=2 */
extern int g_led_hold;  /* stubs.c: last app_led_hold() value */

#define LED_RESULT_MS 2000
#define LED_DETECT_MS 5000

/* Let any LED state left by an earlier test time out (all states are bounded). */
static void led_settle(void)
{
	k_msleep(LED_DETECT_MS + 100);
	zassert_equal(app_nfc_led_state_get(), APP_NFC_LED_OFF, "LED did not settle");
	zassert_equal(g_led_hold, 0, "indicator still held with the NFC LED off");
}

static void assert_led(bool r, bool g, bool y, const char *what)
{
	zassert_equal(g_led_ch[APP_LED_CHANNEL_R], r, "%s: red %d", what,
		      g_led_ch[APP_LED_CHANNEL_R]);
	zassert_equal(g_led_ch[APP_LED_CHANNEL_G], g, "%s: green %d", what,
		      g_led_ch[APP_LED_CHANNEL_G]);
	zassert_equal(g_led_ch[APP_LED_CHANNEL_Y], y, "%s: yellow %d", what,
		      g_led_ch[APP_LED_CHANNEL_Y]);
}

/* Session: green blink while running, green + yellow for 2 s after a successful
 * last exchange, then off; app_nfc_led_result_wait() returns once it is over. */
ZTEST(nfc_hw, test_led_session_ok_green_yellow_2s)
{
	mb_bring_up(KEY_HEX);
	led_settle();
	st25dv_emul_set_field_on(true);

	const uint8_t *reqs[] = {PLAIN_GET_BASIC_INFO};
	const size_t lens[] = {sizeof(PLAIN_GET_BASIC_INFO)};
	struct mb_phone ph = run_phone(reqs, lens, 1);

	zassert_true(ph.reply_len[0] > 1, "no reply");
	zassert_equal(ph.led_during, APP_NFC_LED_SESSION, "session must blink (state %d)",
		      ph.led_during);
	zassert_equal(app_nfc_led_state_get(), APP_NFC_LED_RESULT_OK, "result state %d",
		      app_nfc_led_state_get());
	assert_led(false, true, true, "result OK");
	zassert_equal(g_led_hold, 1, "the result must hold the indicator");

	int64_t t0 = k_uptime_get();

	app_nfc_led_result_wait();
	int64_t waited = k_uptime_get() - t0;

	zassert_true(waited >= LED_RESULT_MS - 200 && waited <= LED_RESULT_MS + 200,
		     "result shown %lld ms", (long long)waited);
	zassert_equal(app_nfc_led_state_get(), APP_NFC_LED_OFF, "off after the result");
	assert_led(false, false, false, "after result");

	t0 = k_uptime_get();
	app_nfc_led_result_wait();
	zassert_true(k_uptime_get() - t0 < 50, "wait must return at once with no result");
}

/* Last request rejected (unknown channel, no reply) -> red for 2 s. */
ZTEST(nfc_hw, test_led_session_last_rejected_red)
{
	static const uint8_t bad[] = {0x04, 0x08, 0x01, 0xF2, 0x01, 0x00};

	mb_bring_up(KEY_HEX);
	led_settle();
	st25dv_emul_set_field_on(true);

	const uint8_t *reqs[] = {bad};
	const size_t lens[] = {sizeof(bad)};

	run_phone(reqs, lens, 1);
	zassert_equal(app_nfc_led_state_get(), APP_NFC_LED_RESULT_ERR, "result state %d",
		      app_nfc_led_state_get());
	assert_led(true, false, false, "result error");
	k_msleep(LED_RESULT_MS + 100);
	assert_led(false, false, false, "after result");
}

/* The last exchange decides: a rejected frame followed by a good one ends OK. */
ZTEST(nfc_hw, test_led_rejected_then_ok_ends_ok)
{
	static const uint8_t bad[] = {0x04, 0x08, 0x01, 0xF2, 0x01, 0x00};

	mb_bring_up(KEY_HEX);
	led_settle();
	st25dv_emul_set_field_on(true);

	const uint8_t *reqs[] = {bad, PLAIN_GET_BASIC_INFO};
	const size_t lens[] = {sizeof(bad), sizeof(PLAIN_GET_BASIC_INFO)};
	struct mb_phone ph = run_phone(reqs, lens, 2);

	zassert_true(ph.reply_len[1] > 1, "no reply to the good frame");
	zassert_equal(app_nfc_led_state_get(), APP_NFC_LED_RESULT_OK, "result state %d",
		      app_nfc_led_state_get());
}

/* A reply the phone never read (lifted too early) makes the session end red. */
ZTEST(nfc_hw, test_led_unread_reply_is_error)
{
	mb_bring_up(KEY_HEX);
	led_settle();
	st25dv_emul_set_field_on(true);

	const uint8_t *reqs[] = {PLAIN_GET_BASIC_INFO};
	const size_t lens[] = {sizeof(PLAIN_GET_BASIC_INFO)};

	run_phone_opt(reqs, lens, 1, true);
	zassert_equal(app_nfc_led_state_get(), APP_NFC_LED_RESULT_ERR, "result state %d",
		      app_nfc_led_state_get());
}

/* Samples the LED at two moments while the test thread sits in the field-present
 * hold (no mailbox); ends the hold by dropping the field. */
static enum app_nfc_led_state m_led_at_1s, m_led_at_6s;
static int m_led_g_at_1s;
static int m_led_hold_at_1s;

static void led_probe_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_msleep(1000);
	m_led_at_1s = app_nfc_led_state_get();
	m_led_g_at_1s = g_led_ch[APP_LED_CHANNEL_G];
	m_led_hold_at_1s = g_led_hold;
	k_msleep(5000);
	m_led_at_6s = app_nfc_led_state_get();
	st25dv_emul_set_field_on(false);
}

/* Phone on the tag but no mailbox session: green, capped at 5 s. */
ZTEST(nfc_hw, test_led_detected_green_capped_5s)
{
	mb_bring_up(KEY_HEX);
	led_settle();
	st25dv_emul_set_field_on(true);

	k_thread_create(&phone_thread, phone_stack, K_THREAD_STACK_SIZEOF(phone_stack),
			led_probe_fn, NULL, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_equal(app_nfc_poll(), 0, "app_nfc_poll");
	k_thread_join(&phone_thread, K_FOREVER);

	zassert_equal(m_led_at_1s, APP_NFC_LED_DETECTED, "state at 1 s: %d", m_led_at_1s);
	zassert_equal(m_led_g_at_1s, 1, "green must be on at 1 s");
	zassert_equal(m_led_hold_at_1s, 1, "\"detected\" must hold the indicator");
	zassert_equal(m_led_at_6s, APP_NFC_LED_OFF, "state at 6 s: %d", m_led_at_6s);
}

/* ---- Debug-shell user-EEPROM access (`nfc read|write|clear`) --------------- */

/* Run one shell command on the dummy backend; returns its result, output in *out. */
static int nfc_shell(const char *cmd, const char **out)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	size_t len;

	shell_backend_dummy_clear_output(sh);
	int ret = shell_execute_cmd(sh, cmd);

	*out = shell_backend_dummy_get_output(sh, &len);
	return ret;
}

/* write lands byte-exact (also across a 16 B write chunk), read prints it at the
 * right offset, clear zeroes all 512 B — e.g. stale v1.4.x NDEF on a reflashed
 * unit — and a couple of arbitration NACKs are ridden out. */
ZTEST(nfc_hw, test_shell_eeprom_write_read_clear)
{
	const char *out;
	uint8_t mem[ST25DV_EMUL_MEM_SIZE];
	static const uint8_t cc[] = {0xE1, 0x40, 0x40, 0x01};
	static const uint8_t cross[] = {0x01, 0x02, 0x03, 0x04, 0x05};

	zassert_equal(app_nfc_init(), 0, "app_nfc_init");

	zassert_equal(nfc_shell("nfc write 0 e1404001", &out), 0, "write: %s", out);
	st25dv_emul_mem_get(mem, 0, sizeof(cc));
	zassert_mem_equal(mem, cc, sizeof(cc), "CC not written");

	st25dv_emul_inject_write_fail(2);
	zassert_equal(nfc_shell("nfc write 14 0102030405", &out), 0, "write across chunk: %s",
		      out);
	st25dv_emul_mem_get(mem, 14, sizeof(cross));
	zassert_mem_equal(mem, cross, sizeof(cross), "chunk-crossing write mismatch");

	zassert_equal(nfc_shell("nfc read 12 8", &out), 0, "read: %s", out);
	zassert_not_null(strstr(out, "0000000C: 00 00 01 02 03 04 05 00"), "read output: %s",
			 out);

	memset(mem, 0xA5, sizeof(mem));
	st25dv_emul_mem_set(mem, 0, sizeof(mem));
	zassert_equal(nfc_shell("nfc clear", &out), 0, "clear: %s", out);
	st25dv_emul_mem_get(mem, 0, sizeof(mem));
	for (size_t i = 0; i < sizeof(mem); i++) {
		zassert_equal(mem[i], 0, "byte %zu not cleared (0x%02x)", i, mem[i]);
	}
}

/* The EEPROM is single-port and refuses writes while FTM is on: every command is
 * refused under an RF field, MB_EN is cleared before a write, and ranges past
 * the 512 B EEPROM are rejected. */
ZTEST(nfc_hw, test_shell_eeprom_guards)
{
	const char *out;
	uint8_t b;

	zassert_equal(app_nfc_init(), 0, "app_nfc_init");

	st25dv_emul_set_field_on(true);
	zassert_equal(nfc_shell("nfc write 0 aa", &out), -EBUSY, "write under a field");
	zassert_equal(nfc_shell("nfc read 0 4", &out), -EBUSY, "read under a field");
	zassert_equal(nfc_shell("nfc clear", &out), -EBUSY, "clear under a field");
	st25dv_emul_mem_get(&b, 0, 1);
	zassert_equal(b, 0, "nothing may be written under a field");
	st25dv_emul_set_field_on(false);

	st25dv_emul_rf_set_mb_en(true);
	zassert_equal(nfc_shell("nfc write 0 aa", &out), 0, "write with MB_EN left on: %s", out);
	zassert_false(st25dv_emul_mb_ctrl() & MB_CTRL_MB_EN, "MB_EN must be cleared first");
	st25dv_emul_mem_get(&b, 0, 1);
	zassert_equal(b, 0xAA, "write did not land");

	zassert_equal(nfc_shell("nfc read 500 20", &out), -EINVAL, "read past 512 B");
	zassert_equal(nfc_shell("nfc read 0 4294967295", &out), -EINVAL, "read len wrap");
	zassert_equal(nfc_shell("nfc write 510 010203", &out), -EINVAL, "write past 512 B");
	zassert_equal(nfc_shell("nfc write 0 zz", &out), -EINVAL, "bad hex");
}

ZTEST_SUITE(nfc_hw, NULL, NULL, nfc_hw_before, NULL, NULL);
