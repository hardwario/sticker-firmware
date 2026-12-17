/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_counters.h"
#include "app_data.h"
#include "app_hall.h"
#include "app_input.h"
#include "app_log.h"
#include "app_radio.h"

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* Standard includes */
#include <errno.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(app_counters, LOG_LEVEL_INF);

/* v2.0/v2.1 kept the blob in the settings NVS (storage_partition); moved to the
 * data partition on the first boot of this firmware (#596). */
#define OLD_SETTINGS_KEY "counters/totals"
#define BLOB_VERSION     1

/* Serialized form stored in NVS. uint32 mirrors the width used throughout the
 * pipeline (sensor data / history / telemetry). */
struct counters_blob {
	uint8_t version;
	uint8_t _pad[3];
	uint32_t hall_left;
	uint32_t hall_right;
	uint32_t input_a;
	uint32_t input_b;
};

/* Snapshot of the last value written to NVS, used as the dirty-flag baseline. */
static struct counters_blob m_last_saved = {.version = BLOB_VERSION};
static bool m_loaded;
/* L-30: set when settings_load failed at boot. The persisted totalizers could not
 * be read, so the live counters started from 0; persisting them would overwrite
 * the last-good NVS value with 0 and destroy the totalizer baseline (billing
 * data). While set, app_counters_save() is a no-op — the good NVS value is left
 * intact and a later clean boot resumes from it. */
static bool m_persist_disabled;

/* Collect the live totalizers from app_hall / app_input into a blob. */
static void gather(struct counters_blob *blob)
{
	struct app_hall_data hall = {0};
	struct app_input_data input = {0};

	(void)app_hall_get_data(&hall);
	(void)app_input_get_data(&input);

	blob->version = BLOB_VERSION;
	blob->_pad[0] = blob->_pad[1] = blob->_pad[2] = 0;
	blob->hall_left = hall.left_count;
	blob->hall_right = hall.right_count;
	blob->input_a = input.input_a_count;
	blob->input_b = input.input_b_count;
}

/* #586: uptime of the last durable write; 0 = never this boot. */
static int64_t m_last_save_ms;

static int load(void)
{
	int ret = app_data_migrate(OLD_SETTINGS_KEY, APP_DATA_ID_COUNTERS,
				   sizeof(struct counters_blob));

	if (ret < 0) {
		LOG_ERR_CALL_FAILED_INT("app_data_migrate", ret);
		return ret;
	}

	struct counters_blob blob;

	ret = app_data_read(APP_DATA_ID_COUNTERS, &blob, sizeof(blob));
	if (ret == -ENOENT) {
		return 0;
	}
	if (ret < 0) {
		return ret;
	}
	if (ret != (int)sizeof(blob) || blob.version != BLOB_VERSION) {
		LOG_WRN("counters blob ignored (len=%d version=%u)", ret, blob.version);
		return 0;
	}

	m_last_saved = blob;
	m_loaded = true;
	return 0;
}

static int save(bool force, bool rate_limit)

{
	if (m_persist_disabled) {
		/* L-30: a boot load failure means we don't know the true baseline; never
		 * overwrite the last-good NVS value with the from-zero live counts. */
		return -EIO;
	}

	struct counters_blob blob;
	gather(&blob);

	if (!force && blob.hall_left == m_last_saved.hall_left &&
	    blob.hall_right == m_last_saved.hall_right && blob.input_a == m_last_saved.input_a &&
	    blob.input_b == m_last_saved.input_b) {
		/* Nothing changed since the last save — skip the write (flash wear). */
		return 0;
	}

	/* #586: a counting input changes the blob on every sample; persist it at
	 * most once per CONFIG_APP_COUNTERS_SAVE_INTERVAL. A power cut loses at
	 * most that window of pulses; planned reboots flush (LOG_WRN_REBOOTING). */
	if (!force && rate_limit && m_last_save_ms != 0 &&
	    k_uptime_get() - m_last_save_ms <
		    (int64_t)CONFIG_APP_COUNTERS_SAVE_INTERVAL * MSEC_PER_SEC) {
		return 0;
	}

	app_radio_flash_hold();
	int ret = app_data_write(APP_DATA_ID_COUNTERS, &blob, sizeof(blob));
	app_radio_flash_release();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_data_write", ret);
		return ret;
	}

	m_last_saved = blob;
	m_last_save_ms = k_uptime_get();
	if (m_last_save_ms == 0) {
		m_last_save_ms = 1;
	}
	LOG_DBG("Counters persisted: hl=%u hr=%u a=%u b=%u", blob.hall_left, blob.hall_right,
		blob.input_a, blob.input_b);
	return 0;
}

int app_counters_save(bool force)
{
	return save(force, true);
}

int app_counters_flush(void)
{
	return save(false, false);
}

int app_counters_init(void)
{
	int ret;

	/* #340 L10: app_hall_init()/app_input_init() (run earlier in main(), from
	 * app_sensor_init()) arm live GPIO-polling timers that start counting from
	 * zero immediately, so real pulses can accrue into the live counters before
	 * this function runs. Capture that boot-window baseline now and add the
	 * persisted totalizer as an offset below, instead of overwriting it. */
	struct app_hall_data hall_baseline = {0};
	struct app_input_data input_baseline = {0};
	(void)app_hall_get_data(&hall_baseline);
	(void)app_input_get_data(&input_baseline);

	ret = load();
	if (ret) {
		/* L-30: don't let the from-zero live counters be persisted over the
		 * last-good NVS value — disable saving until a clean boot reloads it. */
		LOG_ERR_CALL_FAILED_INT("load", ret);
		m_persist_disabled = true;
		return ret;
	}

	if (m_loaded) {
		uint32_t hall_left = m_last_saved.hall_left + hall_baseline.left_count;
		uint32_t hall_right = m_last_saved.hall_right + hall_baseline.right_count;
		uint32_t input_a = m_last_saved.input_a + input_baseline.input_a_count;
		uint32_t input_b = m_last_saved.input_b + input_baseline.input_b_count;

		app_hall_set_counts(hall_left, hall_right);
		app_input_set_counts(input_a, input_b);
		LOG_INF("Counters restored: hl=%u hr=%u a=%u b=%u", hall_left, hall_right, input_a,
			input_b);
	}

	return 0;
}

#if defined(CONFIG_ZTEST)
/* Simulated reboot: forget the RAM state. */
void app_counters_test_reset(void)
{
	memset(&m_last_saved, 0, sizeof(m_last_saved));
	m_last_saved.version = BLOB_VERSION;
	m_loaded = false;
	m_persist_disabled = false;
	m_last_save_ms = 0;
}
#endif /* defined(CONFIG_ZTEST) */
