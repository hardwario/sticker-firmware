/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* #596 runtime data store: format, migration from the settings NVS, the
 * rate-limited counters and the LoRaWAN FCntUp block reservation across
 * simulated reboots and power cuts. */

#include "app_counters.h"
#include "app_data.h"
#include "app_lrw_nvm.h"
#include "stubs.h"

#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/ztest.h>

#include <utilities.h>

#include <string.h>

#define STEP CONFIG_APP_LRW_NVM_FCNT_STEP

#define K_CRYPTO "lorawan/nvm/Crypto"
#define K_MAC1   "lorawan/nvm/MacGroup1"
#define K_MAC2   "lorawan/nvm/MacGroup2"
#define K_CNT    "counters/totals"

/* app_counters.c on-flash blob (v1). */
struct counters_blob {
	uint8_t version;
	uint8_t _pad[3];
	uint32_t hall_left, hall_right, input_a, input_b;
};

static int exists_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
		     void *param)
{
	if (key == NULL || key[0] == '\0') {
		*(bool *)param = true;
	}
	return 0;
}

static bool settings_has(const char *key)
{
	bool found = false;

	zassert_ok(settings_load_subtree_direct(key, exists_cb, &found));
	return found;
}

static void seal(void)
{
	LoRaMacCryptoNvmData_t *c = &stub_nvm.Crypto;

	c->Crc32 = Crc32((uint8_t *)c, sizeof(*c) - sizeof(c->Crc32));
}

/* One confirmed MAC cycle of an uplink, as LoRaMac reports it. */
static uint32_t uplink(void)
{
	stub_nvm.Crypto.FCntList.FCntUp++;
	stub_nvm.MacGroup1.AdrAckCounter++;
	seal();
	lorawan_nvm_data_mgmt_event(LORAMAC_NVM_NOTIFY_FLAG_CRYPTO |
				    LORAMAC_NVM_NOTIFY_FLAG_MAC_GROUP1);
	return stub_nvm.Crypto.FCntList.FCntUp;
}

/* Power cut / reset: RAM state gone, everything reloads from flash. */
static void reboot(void)
{
	memset(&stub_nvm, 0, sizeof(stub_nvm));
	zassert_ok(app_data_test_reboot());
	app_lrw_nvm_test_reset();
	app_counters_test_power_loss();
	stub_hall_left = stub_hall_right = stub_input_a = stub_input_b = 0;
}

static void restore(void)
{
	zassert_ok(lorawan_nvm_data_restore());
}

static void *setup(void)
{
	zassert_ok(settings_subsys_init());
	return NULL;
}

static void before(void *f)
{
	ARG_UNUSED(f);
	(void)settings_delete(K_CRYPTO);
	(void)settings_delete(K_MAC1);
	(void)settings_delete(K_MAC2);
	(void)settings_delete(K_CNT);
	zassert_ok(app_data_erase_raw());
	reboot();
	zassert_true(app_data_ready());
}

ZTEST(data_store, test_garbage_partition_is_formatted)
{
	const struct flash_area *fa;
	uint8_t junk[64];

	memset(junk, 0x5a, sizeof(junk));
	zassert_ok(flash_area_open(FIXED_PARTITION_ID(data_partition), &fa));
	zassert_ok(flash_area_erase(fa, 0, fa->fa_size));
	zassert_ok(flash_area_write(fa, 0, junk, sizeof(junk)));
	zassert_ok(flash_area_write(fa, 2048 - sizeof(junk), junk, sizeof(junk)));
	flash_area_close(fa);

	zassert_ok(app_data_test_reboot());
	zassert_true(app_data_ready());

	uint32_t v = 7, r = 0;

	zassert_equal(app_data_read(APP_DATA_ID_COUNTERS, &r, sizeof(r)), -ENOENT);
	zassert_ok(app_data_write(APP_DATA_ID_COUNTERS, &v, sizeof(v)));
	zassert_ok(app_data_test_reboot());
	zassert_equal(app_data_read(APP_DATA_ID_COUNTERS, &r, sizeof(r)), sizeof(r));
	zassert_equal(r, 7);
}

ZTEST(data_store, test_migrate_moves_and_deletes)
{
	uint8_t old[20], got[20];

	for (size_t i = 0; i < sizeof(old); i++) {
		old[i] = i + 1;
	}
	zassert_ok(settings_save_one(K_CNT, old, sizeof(old)));

	zassert_equal(app_data_migrate(K_CNT, APP_DATA_ID_COUNTERS, sizeof(old)), 1);
	zassert_false(settings_has(K_CNT));
	zassert_equal(app_data_read(APP_DATA_ID_COUNTERS, got, sizeof(got)), sizeof(got));
	zassert_mem_equal(got, old, sizeof(old));

	/* Idempotent: nothing left to move, the record stays. */
	zassert_equal(app_data_migrate(K_CNT, APP_DATA_ID_COUNTERS, sizeof(old)), 0);
	zassert_equal(app_data_read(APP_DATA_ID_COUNTERS, got, sizeof(got)), sizeof(got));
}

ZTEST(data_store, test_migrate_wrong_size_dropped)
{
	uint8_t old[12] = {1};
	uint8_t got[20];

	zassert_ok(settings_save_one(K_CNT, old, sizeof(old)));
	zassert_equal(app_data_migrate(K_CNT, APP_DATA_ID_COUNTERS, 20), 0);
	zassert_false(settings_has(K_CNT));
	zassert_equal(app_data_read(APP_DATA_ID_COUNTERS, got, sizeof(got)), -ENOENT);
}

ZTEST(data_store, test_counters_migrate_rate_limit_flush)
{
	struct counters_blob old = {.version = 1, .hall_left = 10, .input_a = 500};
	struct app_data_stats st;

	zassert_ok(settings_save_one(K_CNT, &old, sizeof(old)));
	zassert_ok(app_counters_init(true));
	zassert_false(settings_has(K_CNT));
	zassert_equal(stub_hall_left, 10);
	zassert_equal(stub_input_a, 500);

	/* First change is written, the next ones wait for the interval. */
	stub_input_a = 501;
	zassert_ok(app_counters_save(false));
	app_data_get_stats(&st);
	uint32_t w0 = st.writes;

	for (int i = 0; i < 100; i++) {
		stub_input_a++;
		zassert_ok(app_counters_save(false));
		k_sleep(K_SECONDS(1));
	}
	app_data_get_stats(&st);
	zassert_equal(st.writes, w0, "rate limit broken: %u writes", st.writes - w0);

	k_sleep(K_SECONDS(CONFIG_APP_COUNTERS_SAVE_INTERVAL));
	zassert_ok(app_counters_save(false));
	app_data_get_stats(&st);
	zassert_equal(st.writes, w0 + 1);

	/* Planned reboot: flush writes the exact value at once. */
	stub_input_a = 9999;
	app_data_flush();
	reboot();
	zassert_ok(app_counters_init(true));
	zassert_equal(stub_input_a, 9999);
	zassert_equal(stub_hall_left, 10);
}

/* #610: reset without power loss — RAM (and the mirror) survives. */
static void soft_reset(void)
{
	memset(&stub_nvm, 0, sizeof(stub_nvm));
	zassert_ok(app_data_test_reboot());
	app_lrw_nvm_test_reset();
	app_counters_test_reset();
	stub_hall_left = stub_hall_right = stub_input_a = stub_input_b = 0;
}

static uint32_t stored_input_a(void)
{
	struct counters_blob b;

	zassert_equal(app_data_read(APP_DATA_ID_COUNTERS, &b, sizeof(b)), (int)sizeof(b));
	return b.input_a;
}

/* Stored totals 10/500, then 100 pulses inside the rate-limit window. */
static void count_past_last_save(void)
{
	stub_hall_left = 10;
	stub_input_a = 500;
	zassert_ok(app_counters_init(true));
	zassert_ok(app_counters_save(true));
	stub_input_a = 600;
	zassert_ok(app_counters_save(false)); /* rate-limited: not written */
	app_counters_mirror_update();
	zassert_equal(stored_input_a(), 500);
}

ZTEST(data_store, test_counters_mirror_survives_reset)
{
	count_past_last_save();
	soft_reset();
	stub_input_a = 3; /* boot-window pulses before app_counters_init() */
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 603);
	zassert_equal(stub_hall_left, 10);
	zassert_equal(stored_input_a(), 603, "recovered total not persisted");

	/* The mirror keeps following: a second reset loses nothing either. */
	stub_input_a = 650;
	app_counters_mirror_update();
	soft_reset();
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 650);
}

ZTEST(data_store, test_counters_mirror_ignored_on_power_on)
{
	count_past_last_save();
	soft_reset();
	stub_input_a = 3;
	zassert_ok(app_counters_init(true));
	zassert_equal(stub_input_a, 503);
}

ZTEST(data_store, test_counters_mirror_garbage_after_power_loss)
{
	count_past_last_save();
	reboot();
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 500);
}

ZTEST(data_store, test_counters_mirror_behind_storage_ignored)
{
	count_past_last_save();
	/* Storage got ahead of the mirror (e.g. a stale mirror of another image). */
	stub_input_a = 700;
	zassert_ok(app_counters_flush());
	soft_reset();
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 700);
}

ZTEST(data_store, test_counters_mirror_invalidate)
{
	count_past_last_save();
	app_counters_mirror_invalidate();
	soft_reset();
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 500);
}

ZTEST(data_store, test_counters_mirror_not_armed_before_init)
{
	count_past_last_save();
	soft_reset();
	/* The live counters restart from zero; a change before the restore must
	 * not overwrite the mirror. */
	stub_input_a = 2;
	app_counters_mirror_update();
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 602);
}

ZTEST(data_store, test_counters_mirror_reset_counters)
{
	count_past_last_save();
	/* ResetCounters: live value cleared (mirror refreshed), then saved. */
	stub_input_a = 0;
	app_counters_mirror_update();
	zassert_ok(app_counters_save(true));
	soft_reset();
	zassert_ok(app_counters_init(false));
	zassert_equal(stub_input_a, 0, "mirror resurrected cleared counter");
}

ZTEST(data_store, test_lrw_migrate_crypto)
{
	stub_nvm.Crypto.DevNonce = 42;
	stub_nvm.Crypto.FCntList.FCntUp = 100;
	seal();
	zassert_ok(settings_save_one(K_CRYPTO, &stub_nvm.Crypto, sizeof(stub_nvm.Crypto)));
	stub_nvm.MacGroup1.AdrAckCounter = 3;
	zassert_ok(settings_save_one(K_MAC1, &stub_nvm.MacGroup1, sizeof(stub_nvm.MacGroup1)));

	reboot();
	restore();
	zassert_false(settings_has(K_CRYPTO));
	zassert_false(settings_has(K_MAC1));
	zassert_equal(stub_nvm.Crypto.DevNonce, 42);
	zassert_equal(stub_nvm.Crypto.FCntList.FCntUp, 100);
	zassert_equal(stub_nvm.MacGroup1.AdrAckCounter, 3);

	/* Session continues: next uplink 101 reserves a new block. */
	zassert_equal(uplink(), 101);

	struct app_lrw_nvm_stats s;

	app_lrw_nvm_get_stats(&s);
	zassert_equal(s.reserved, 101 + STEP);
}

ZTEST(data_store, test_lrw_reservation_writes_once_per_block)
{
	struct app_lrw_nvm_stats s;

	stub_nvm.Crypto.DevNonce = 1;
	seal();
	restore(); /* empty store: no valid Crypto */

	for (int i = 0; i < 10 * STEP; i++) {
		(void)uplink();
	}
	app_lrw_nvm_get_stats(&s);
	zassert_equal(s.crypto_writes, 10, "crypto writes %u", s.crypto_writes);
	zassert_true(s.reserved >= stub_nvm.Crypto.FCntList.FCntUp);
}

ZTEST(data_store, test_lrw_power_cuts_never_reuse_fcnt)
{
	uint32_t last = 0;

	stub_nvm.Crypto.DevNonce = 5;
	seal();
	restore();

	for (int boot = 0; boot < 20; boot++) {
		/* A varying number of uplinks, then a power cut (no flush). */
		for (int i = 0; i < 7 + boot * 5; i++) {
			uint32_t f = uplink();

			zassert_true(f > last, "boot %d: FCnt %u after %u", boot, f, last);
			if (i == 0 && boot > 0) {
				zassert_true(f - last <= STEP + 1, "gap %u", f - last);
			}
			last = f;
		}
		reboot();
		restore();
		zassert_equal(stub_nvm.Crypto.DevNonce, 5);
	}
}

ZTEST(data_store, test_lrw_devnonce_change_written_at_once)
{
	struct app_lrw_nvm_stats s;

	stub_nvm.Crypto.DevNonce = 1;
	seal();
	restore();
	(void)uplink();
	app_lrw_nvm_get_stats(&s);
	uint32_t w = s.crypto_writes;

	/* Rejoin: DevNonce moves, FCnt restarts inside the old block. */
	stub_nvm.Crypto.DevNonce = 2;
	stub_nvm.Crypto.FCntList.FCntUp = 0;
	seal();
	lorawan_nvm_data_mgmt_event(LORAMAC_NVM_NOTIFY_FLAG_CRYPTO);
	app_lrw_nvm_get_stats(&s);
	zassert_equal(s.crypto_writes, w + 1);

	reboot();
	restore();
	zassert_equal(stub_nvm.Crypto.DevNonce, 2);
}

/* N-4: a reset between the JoinRequest and its JoinAccept (LoRaMac notifies
 * the new DevNonce only when the join ends) must not repeat the DevNonce. */
ZTEST(data_store, test_lrw_devnonce_reserved_before_join)
{
	stub_nvm.Crypto.DevNonce = 5;
	seal();
	restore();
	zassert_ok(app_lrw_nvm_reserve_devnonce());

	/* Power cut inside the join window: no notification came. */
	reboot();
	restore();
	zassert_equal(stub_nvm.Crypto.DevNonce, 6, "the sent DevNonce must be restored");

	/* The next join reserves 7, so it never sends 6 again. */
	zassert_ok(app_lrw_nvm_reserve_devnonce());
	reboot();
	restore();
	zassert_equal(stub_nvm.Crypto.DevNonce, 7);
}

ZTEST(data_store, test_lrw_flush_stores_exact)
{
	stub_nvm.Crypto.DevNonce = 1;
	seal();
	restore();
	for (int i = 0; i < 5; i++) {
		(void)uplink();
	}
	app_data_flush();
	reboot();
	restore();
	zassert_equal(stub_nvm.Crypto.FCntList.FCntUp, 5);
	zassert_equal(stub_nvm.MacGroup1.AdrAckCounter, 5);
}

ZTEST(data_store, test_lrw_delete_freezes)
{
	stub_nvm.Crypto.DevNonce = 1;
	seal();
	restore();
	(void)uplink();

	zassert_ok(app_lrw_nvm_delete(0xFFFF));
	(void)uplink(); /* must not bring the old session back */
	app_data_flush();

	reboot();
	restore();
	zassert_equal(stub_nvm.Crypto.DevNonce, 0);
	zassert_equal(stub_nvm.Crypto.FCntList.FCntUp, 0);
}

ZTEST(data_store, test_lrw_cold_group_in_settings)
{
	restore();
	stub_nvm.MacGroup2.Region = 5;
	lorawan_nvm_data_mgmt_event(LORAMAC_NVM_NOTIFY_FLAG_MAC_GROUP2);
	zassert_true(settings_has(K_MAC2));

	reboot();
	restore();
	zassert_equal(stub_nvm.MacGroup2.Region, 5);
}

ZTEST_SUITE(data_store, NULL, setup, before, NULL, NULL);
