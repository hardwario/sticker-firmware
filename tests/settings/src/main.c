/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* app_settings.c (#553): the save path and the reset ladder against stubs. A
 * reboot is a longjmp back into the case, so a case sees what ran before it. */

#include "app_alarm_rules.h"
#include "app_config.h"
#include "app_counters.h"
#include "app_hall.h"
#include "app_history.h"
#include "app_input.h"
#include "app_nfc.h"
#include "app_radio.h"
#include "app_settings.h"

#include <zephyr/settings/settings.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/ztest.h>

#include <setjmp.h>
#include <string.h>

/* ---- call log ------------------------------------------------------------ */

enum ev {
	EV_HOLD = 1,
	EV_RELEASE,
	EV_SAVE,
	EV_SAVE_ONE,
	EV_CFG_RESET,
	EV_RULES_CLEAR,
	EV_RULES_SAVE,
	EV_HALL_RESET,
	EV_INPUT_RESET,
	EV_COUNTERS_SAVE,
	EV_HISTORY_CLEAR,
	EV_RESET_LINK,
	EV_CLAIM_DONE,
	EV_REBOOT,
};

#define LOG_MAX 32
static enum ev m_log[LOG_MAX];
static int m_n;
static int m_hold_depth;
static int m_hold_max;

static int m_save_ret;
static int m_save_one_ret;
static int m_cfg_reset_ret;
static int m_counters_ret;
static int m_rules_ret;
static char m_save_one_key[48];
static uint8_t m_save_one_val[32];
static size_t m_save_one_len;
static bool m_save_one_held;

static jmp_buf m_reboot_jmp;

static void ev(enum ev e)
{
	if (m_n < LOG_MAX) {
		m_log[m_n++] = e;
	}
}

static int find(enum ev e)
{
	for (int i = 0; i < m_n; i++) {
		if (m_log[i] == e) {
			return i;
		}
	}
	return -1;
}

static bool seen(enum ev e)
{
	return find(e) >= 0;
}

/* ---- stubs ---------------------------------------------------------------- */

struct app_config g_app_config;

struct app_config *app_config(void)
{
	return &g_app_config;
}

void app_radio_flash_hold(void)
{
	ev(EV_HOLD);
	m_hold_depth++;
	m_hold_max = MAX(m_hold_max, m_hold_depth);
}

void app_radio_flash_release(void)
{
	ev(EV_RELEASE);
	m_hold_depth--;
}

int settings_save(void)
{
	ev(EV_SAVE);
	return m_save_ret;
}

int settings_save_one(const char *name, const void *value, size_t val_len)
{
	ev(EV_SAVE_ONE);
	strncpy(m_save_one_key, name, sizeof(m_save_one_key) - 1);
	m_save_one_len = MIN(val_len, sizeof(m_save_one_val));
	memcpy(m_save_one_val, value, m_save_one_len);
	m_save_one_held = m_hold_depth > 0;
	return m_save_one_ret;
}

int app_config_device_reset(void)
{
	ev(EV_CFG_RESET);
	return m_cfg_reset_ret;
}

int app_config_factory_reset(void)
{
	ev(EV_CFG_RESET);
	return m_cfg_reset_ret;
}

int app_config_vendor_reset(void)
{
	ev(EV_CFG_RESET);
	/* secret_key is not in the vendor tier: the real reset zeroes it. */
	memset(g_app_config.secret_key, 0, sizeof(g_app_config.secret_key));
	return m_cfg_reset_ret;
}

void app_alarm_rules_clear_all(void)
{
	ev(EV_RULES_CLEAR);
}

int app_alarm_rules_save(void)
{
	ev(EV_RULES_SAVE);
	return m_rules_ret;
}

void app_hall_reset_counts(void)
{
	ev(EV_HALL_RESET);
}

void app_input_reset_counts(void)
{
	ev(EV_INPUT_RESET);
}

int app_counters_save(bool force)
{
	ARG_UNUSED(force);
	ev(EV_COUNTERS_SAVE);
	return m_counters_ret;
}

void app_counters_mirror_invalidate(void)
{
}

void app_history_clear(void)
{
	ev(EV_HISTORY_CLEAR);
}

void app_history_flush(void)
{
}

/* #596: LOG_WRN_REBOOTING also flushes the runtime data store. */
void app_data_flush(void)
{
}

void app_radio_reset_link(void)
{
	ev(EV_RESET_LINK);
}

void app_nfc_claim_done(const char *reason)
{
	ARG_UNUSED(reason);
	ev(EV_CLAIM_DONE);
}

FUNC_NORETURN void sys_reboot(int type)
{
	ARG_UNUSED(type);
	ev(EV_REBOOT);
	longjmp(m_reboot_jmp, 1);
}

/* Run `call`; true when it rebooted. */
#define REBOOTS(call)                                                                              \
	({                                                                                         \
		bool rebooted_ = true;                                                             \
		if (setjmp(m_reboot_jmp) == 0) {                                                   \
			(void)(call);                                                              \
			rebooted_ = false;                                                         \
		}                                                                                  \
		rebooted_;                                                                         \
	})

static void before(void *f)
{
	ARG_UNUSED(f);
	memset(m_log, 0, sizeof(m_log));
	m_n = 0;
	m_hold_depth = 0;
	m_hold_max = 0;
	m_save_ret = 0;
	m_save_one_ret = 0;
	m_cfg_reset_ret = 0;
	m_counters_ret = 0;
	m_rules_ret = 0;
	m_save_one_key[0] = '\0';
	m_save_one_len = 0;
	m_save_one_held = false;
	memset(&g_app_config, 0, sizeof(g_app_config));
}

ZTEST_SUITE(settings, NULL, NULL, before, NULL, NULL);

/* ---- save ------------------------------------------------------------------ */

/* The save runs clear of a radio exchange; without reboot it returns. */
ZTEST(settings, test_save_without_reboot)
{
	int ret = -1;

	zassert_false(REBOOTS(ret = app_settings_save(false)));
	zassert_ok(ret);
	zassert_true(find(EV_HOLD) < find(EV_SAVE) && find(EV_SAVE) < find(EV_RELEASE));
	zassert_equal(m_hold_depth, 0, "hold released");
}

/* Saved and rebooted, in that order. */
ZTEST(settings, test_save_with_reboot)
{
	zassert_true(REBOOTS(app_settings_save(true)));
	zassert_true(find(EV_SAVE) < find(EV_REBOOT));
	zassert_equal(m_hold_depth, 0);
}

/* A failed save never reboots (the caller reports the error). */
ZTEST(settings, test_failed_save_does_not_reboot)
{
	int ret = 0;

	m_save_ret = -EIO;
	zassert_false(REBOOTS(ret = app_settings_save(true)));
	zassert_equal(ret, -EIO);
	zassert_equal(m_hold_depth, 0, "hold released on failure too");
}

/* The NFC nonce counter is one key, written under the flash hold. */
ZTEST(settings, test_nonce_counter_single_key)
{
	g_app_config.nonce_counter = 0x01020304;
	zassert_ok(app_settings_save_nonce_counter());
	zassert_str_equal(m_save_one_key, "config/nonce-counter");
	zassert_equal(m_save_one_len, sizeof(g_app_config.nonce_counter));
	zassert_mem_equal(m_save_one_val, &g_app_config.nonce_counter, m_save_one_len);
	zassert_true(m_save_one_held);
	zassert_false(seen(EV_SAVE), "no full save");

	m_save_one_ret = -ENOSPC;
	zassert_equal(app_settings_save_nonce_counter(), -ENOSPC);
}

/* ---- reset ladder ---------------------------------------------------------- */

/* device_reset: a refused config reset changes nothing; otherwise rules go and
 * the unit reboots, keeping counters, history and the LoRaWAN session. */
ZTEST(settings, test_device_reset)
{
	int ret = 0;

	m_cfg_reset_ret = -EIO;
	zassert_false(REBOOTS(ret = app_settings_device_reset()));
	zassert_equal(ret, -EIO);
	zassert_false(seen(EV_RULES_CLEAR));

	before(NULL);
	zassert_true(REBOOTS(app_settings_device_reset()));
	zassert_true(seen(EV_RULES_CLEAR) && seen(EV_RULES_SAVE));
	zassert_false(seen(EV_COUNTERS_SAVE), "counters kept");
	zassert_false(seen(EV_HISTORY_CLEAR), "history kept");
	zassert_false(seen(EV_RESET_LINK), "LoRaWAN NVM kept");
}

/* device_reset reboots even when the rule save fails (no half-applied reset). */
ZTEST(settings, test_device_reset_reboots_on_rule_save_failure)
{
	m_rules_ret = -EIO;
	zassert_true(REBOOTS(app_settings_device_reset()));
}

/* factory_reset: counters and history go too, and the link (NVM) is reset
 * before the reboot. */
ZTEST(settings, test_factory_reset)
{
	zassert_true(REBOOTS(app_settings_factory_reset()));
	zassert_true(seen(EV_RULES_CLEAR));
	zassert_true(seen(EV_HALL_RESET) && seen(EV_INPUT_RESET) && seen(EV_COUNTERS_SAVE));
	zassert_true(seen(EV_HISTORY_CLEAR));
	zassert_true(find(EV_RESET_LINK) >= 0 && find(EV_RESET_LINK) < find(EV_REBOOT));
}

/* vendor_reset refuses before anything destructive: not allowed, or no key. */
ZTEST(settings, test_vendor_reset_refused)
{
	const uint8_t zero[sizeof(g_app_config.secret_key)] = {0};
	uint8_t key[sizeof(g_app_config.secret_key)];
	int ret = 0;

	memset(key, 0x5a, sizeof(key));
	g_app_config.vendor_reset_allow = false;
	zassert_false(REBOOTS(ret = app_settings_vendor_reset(key)));
	zassert_equal(ret, -EACCES);

	g_app_config.vendor_reset_allow = true;
	zassert_false(REBOOTS(ret = app_settings_vendor_reset(zero)));
	zassert_equal(ret, -EACCES);
	zassert_false(REBOOTS(ret = app_settings_vendor_reset(NULL)));
	zassert_equal(ret, -EACCES);
	zassert_equal(m_n, 0, "nothing ran");
}

/* vendor_reset: the new secret key is applied and saved alone, the claim
 * window closed, counters and history wiped, the link reset, then reboot. */
ZTEST(settings, test_vendor_reset)
{
	uint8_t key[sizeof(g_app_config.secret_key)];

	memset(key, 0xa5, sizeof(key));
	g_app_config.vendor_reset_allow = true;
	zassert_true(REBOOTS(app_settings_vendor_reset(key)));
	zassert_mem_equal(g_app_config.secret_key, key, sizeof(key));
	zassert_str_equal(m_save_one_key, "config/secret-key");
	zassert_mem_equal(m_save_one_val, key, m_save_one_len);
	zassert_true(find(EV_CFG_RESET) < find(EV_SAVE_ONE), "key saved after the reset");
	zassert_true(seen(EV_CLAIM_DONE));
	zassert_true(seen(EV_COUNTERS_SAVE) && seen(EV_HISTORY_CLEAR));
	zassert_true(find(EV_RESET_LINK) < find(EV_REBOOT));
}

/* A failed key save after the reset began reboots with the link reset, and
 * goes no further. */
ZTEST(settings, test_vendor_reset_key_save_failure_reboots)
{
	uint8_t key[sizeof(g_app_config.secret_key)];

	memset(key, 0xa5, sizeof(key));
	g_app_config.vendor_reset_allow = true;
	m_save_one_ret = -EIO;
	zassert_true(REBOOTS(app_settings_vendor_reset(key)));
	zassert_true(seen(EV_RESET_LINK));
	zassert_false(seen(EV_COUNTERS_SAVE), "stopped at the key");
	zassert_false(seen(EV_CLAIM_DONE));
}
