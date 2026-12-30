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
#include <zephyr/sys/crc.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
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

/* #610: the totals mirrored in RAM that survives a reset (not a power loss), so
 * an unplanned reset (IWDG, fault, NRST/SWD) loses no pulse counted since the
 * last rate-limited NVS write. Refreshed on every counter change; armed only
 * once app_counters_init() has restored the totals, so the from-zero boot-window
 * counts can never overwrite it. Bump MIRROR_MAGIC when the layout changes. */
#define MIRROR_MAGIC 0x434E5431 /* "CNT1" */

struct counters_mirror {
	uint32_t magic;
	uint32_t hall_left;
	uint32_t hall_right;
	uint32_t input_a;
	uint32_t input_b;
	uint32_t crc;
};

static __noinit struct counters_mirror m_mirror;

/* Never 0, so it lives in .data: one more .bss byte costs the release image 64 B
 * of section alignment and drops it below the CI RAM floor (see #608). */
#define MIRROR_DISARMED 1
#define MIRROR_ARMED    2
static uint8_t m_mirror_state = MIRROR_DISARMED;

static uint32_t mirror_crc(const struct counters_mirror *m)
{
	return crc32_ieee((const uint8_t *)m, offsetof(struct counters_mirror, crc));
}

static bool mirror_valid(const struct counters_mirror *m)
{
	return m->magic == MIRROR_MAGIC && m->crc == mirror_crc(m);
}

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

/* Store one pair (hall or input) and reseal. Short and lock-free apart from the
 * IRQ lock, so the callers update it inside their own data mutex: the order of
 * the writes then follows the order of the counter changes. */
static void mirror_store(uint32_t *first, uint32_t v0, uint32_t v1)
{
	unsigned int key = irq_lock();

	if (m_mirror_state == MIRROR_ARMED) {
		first[0] = v0;
		first[1] = v1;
		m_mirror.magic = MIRROR_MAGIC;
		m_mirror.crc = mirror_crc(&m_mirror);
	}
	irq_unlock(key);
}

void app_counters_mirror_hall(uint32_t left, uint32_t right)
{
	mirror_store(&m_mirror.hall_left, left, right);
}

void app_counters_mirror_input(uint32_t input_a, uint32_t input_b)
{
	mirror_store(&m_mirror.input_a, input_a, input_b);
}

void app_counters_mirror_update(void)
{
	struct counters_blob blob;

	gather(&blob);
	app_counters_mirror_hall(blob.hall_left, blob.hall_right);
	app_counters_mirror_input(blob.input_a, blob.input_b);
}

void app_counters_mirror_invalidate(void)
{
	unsigned int key = irq_lock();

	m_mirror_state = MIRROR_DISARMED;
	m_mirror.magic = 0;
	irq_unlock(key);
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

int app_counters_init(bool cold_boot)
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

	/* #610: take the mirror only after a reset (RAM is undefined after a power
	 * loss) and only if it is not behind the stored totals. */
	struct counters_mirror mirror = m_mirror;
	bool use_mirror = !cold_boot && mirror_valid(&mirror);

	ret = load();
	if (ret && !use_mirror) {
		/* L-30: don't let the from-zero live counters be persisted over the
		 * last-good NVS value — disable saving until a clean boot reloads it.
		 * The mirror stays disarmed for the same reason. */
		LOG_ERR_CALL_FAILED_INT("load", ret);
		m_persist_disabled = true;
		return ret;
	}

	if (use_mirror && ret == 0 && m_loaded &&
	    (mirror.hall_left < m_last_saved.hall_left ||
	     mirror.hall_right < m_last_saved.hall_right || mirror.input_a < m_last_saved.input_a ||
	     mirror.input_b < m_last_saved.input_b)) {
		LOG_WRN("Counters mirror behind storage, ignored");
		use_mirror = false;
	}

	const char *src = NULL;
	uint32_t hall_left = 0, hall_right = 0, input_a = 0, input_b = 0;

	if (use_mirror) {
		/* A known baseline even if the NVS read failed (the mirror holds the
		 * absolute totals), so persisting is safe again. */
		if (ret) {
			LOG_WRN("Counters storage unreadable (%d), using RAM mirror", ret);
		}
		m_persist_disabled = false;
		src = "mirror";
		hall_left = mirror.hall_left;
		hall_right = mirror.hall_right;
		input_a = mirror.input_a;
		input_b = mirror.input_b;
	} else if (m_loaded) {
		src = "storage";
		hall_left = m_last_saved.hall_left;
		hall_right = m_last_saved.hall_right;
		input_a = m_last_saved.input_a;
		input_b = m_last_saved.input_b;
	}

	if (src) {
		hall_left += hall_baseline.left_count;
		hall_right += hall_baseline.right_count;
		input_a += input_baseline.input_a_count;
		input_b += input_baseline.input_b_count;

		app_hall_set_counts(hall_left, hall_right);
		app_input_set_counts(input_a, input_b);
		LOG_INF("Counters restored (%s): hl=%u hr=%u a=%u b=%u", src, hall_left, hall_right,
			input_a, input_b);
	}

	m_mirror_state = MIRROR_ARMED;
	app_counters_mirror_update();

	if (use_mirror) {
		/* Make the recovered pulses durable now, not a rate-limit window later. */
		(void)save(false, false);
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
	m_mirror_state = MIRROR_DISARMED;
}

/* Simulated power loss: RAM content is gone. */
void app_counters_test_power_loss(void)
{
	app_counters_test_reset();
	memset(&m_mirror, 0xA5, sizeof(m_mirror));
}
#endif /* defined(CONFIG_ZTEST) */
