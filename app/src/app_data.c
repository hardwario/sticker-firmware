/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_counters.h"
#include "app_data.h"
#if defined(CONFIG_LORAWAN_NVM_APP)
#include "app_lrw_nvm.h"
#endif
#include "app_log.h"

/* Zephyr includes */
#include <zephyr/drivers/flash.h>
#include <zephyr/fs/nvs.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>

/* Standard includes */
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(app_data, LOG_LEVEL_INF);

#define DATA_SECTOR_SIZE 2048
#define DATA_SECTORS     (FIXED_PARTITION_SIZE(data_partition) / DATA_SECTOR_SIZE)

/* Format marker. The area held history/event log pages before #596, so a
 * partition without the marker is erased once instead of trusting whatever an
 * NVS mount makes of the old bytes. */
#define ID_MAGIC    0xFFF0
#define DATA_MAGIC  0x44415431 /* "DAT1" */

/* The largest record (LoRaMac NVM Crypto, 56 B) plus margin. */
#define MIGRATE_MAX 64

BUILD_ASSERT(DATA_SECTORS >= 2, "data_partition needs at least 2 NVS sectors");

static struct nvs_fs m_fs;
static bool m_ready;
static struct app_data_stats m_stats;
static K_MUTEX_DEFINE(m_lock);

bool app_data_ready(void)
{
	return m_ready;
}

static int erase_all(void)
{
	const struct flash_area *fa;
	int ret = flash_area_open(FIXED_PARTITION_ID(data_partition), &fa);

	if (ret) {
		return ret;
	}
	ret = flash_area_erase(fa, 0, FIXED_PARTITION_SIZE(data_partition));
	flash_area_close(fa);
	return ret;
}

static int mount(void)
{
	m_fs.flash_device = FIXED_PARTITION_DEVICE(data_partition);
	if (!device_is_ready(m_fs.flash_device)) {
		return -ENODEV;
	}
	m_fs.offset = FIXED_PARTITION_OFFSET(data_partition);
	m_fs.sector_size = DATA_SECTOR_SIZE;
	m_fs.sector_count = DATA_SECTORS;
	return nvs_mount(&m_fs);
}

static int data_init(void)
{
	uint32_t magic = 0;
	int ret = mount();

	if (ret == 0 && nvs_read(&m_fs, ID_MAGIC, &magic, sizeof(magic)) == sizeof(magic) &&
	    magic == DATA_MAGIC) {
		m_ready = true;
		return 0;
	}

	/* First boot after the layout change (#596), or a damaged partition:
	 * runtime values only, so start empty. */
	LOG_WRN("data partition not formatted (mount %d): erasing", ret);
	ret = erase_all();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("erase_all", ret);
		return ret;
	}
	ret = mount();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("nvs_mount", ret);
		return ret;
	}
	magic = DATA_MAGIC;
	ret = nvs_write(&m_fs, ID_MAGIC, &magic, sizeof(magic));
	if (ret < 0) {
		LOG_ERR_CALL_FAILED_INT("nvs_write", ret);
		return ret;
	}
	m_ready = true;
	return 0;
}

int app_data_read(uint16_t id, void *buf, size_t len)
{
	if (!m_ready) {
		return -ENODEV;
	}
	k_mutex_lock(&m_lock, K_FOREVER);
	ssize_t ret = nvs_read(&m_fs, id, buf, len);
	k_mutex_unlock(&m_lock);
	return (int)ret;
}

int app_data_write(uint16_t id, const void *buf, size_t len)
{
	if (!m_ready) {
		return -ENODEV;
	}
	k_mutex_lock(&m_lock, K_FOREVER);
	ssize_t ret = nvs_write(&m_fs, id, buf, len);
	if (ret < 0) {
		m_stats.errors++;
	} else if (ret > 0) {
		m_stats.writes++;
		m_stats.bytes += len;
	}
	k_mutex_unlock(&m_lock);
	if (ret < 0) {
		LOG_ERR("Write of record %u failed: %d", id, (int)ret);
		return (int)ret;
	}
	return 0;
}

int app_data_delete(uint16_t id)
{
	if (!m_ready) {
		return -ENODEV;
	}
	k_mutex_lock(&m_lock, K_FOREVER);
	int ret = nvs_delete(&m_fs, id);
	if (ret) {
		m_stats.errors++;
	}
	k_mutex_unlock(&m_lock);
	return ret == -ENOENT ? 0 : ret;
}

struct migrate_ctx {
	uint8_t buf[MIGRATE_MAX];
	size_t len;
	bool found;
};

static int migrate_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
		      void *param)
{
	struct migrate_ctx *ctx = param;

	/* Only the exact key (no deeper names). */
	if (key != NULL && key[0] != '\0') {
		return 0;
	}
	if (len != ctx->len) {
		LOG_WRN("Old record ignored (len %u, expected %u)", (unsigned)len,
			(unsigned)ctx->len);
		return 0;
	}
	if (read_cb(cb_arg, ctx->buf, len) != (ssize_t)len) {
		return 0;
	}
	ctx->found = true;
	return 0;
}

int app_data_migrate(const char *key, uint16_t id, size_t len)
{
	static struct migrate_ctx ctx;
	uint8_t check[MIGRATE_MAX];

	if (!m_ready) {
		return -ENODEV;
	}
	if (len > sizeof(ctx.buf)) {
		return -EINVAL;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.len = len;
	int ret = settings_load_subtree_direct(key, migrate_cb, &ctx);

	if (ret) {
		return ret;
	}
	if (!ctx.found) {
		/* A wrong-size old value is dropped too, it can never be used. */
		(void)settings_delete(key);
		return 0;
	}

	ret = app_data_write(id, ctx.buf, len);
	if (ret) {
		return ret;
	}
	if (app_data_read(id, check, len) != (int)len || memcmp(check, ctx.buf, len) != 0) {
		LOG_ERR("Read-back of record %u failed, keeping %s", id, key);
		return -EIO;
	}

	ret = settings_delete(key);
	if (ret) {
		/* Harmless: the next boot moves the same value again. */
		LOG_WRN("settings_delete(%s) failed: %d", key, ret);
	}
	m_stats.migrated++;
	LOG_INF("Moved %s to data partition", key);
	return 1;
}

int app_data_erase_raw(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	m_ready = false;
	int ret = erase_all();
	k_mutex_unlock(&m_lock);
	return ret;
}

void app_data_get_stats(struct app_data_stats *out)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	*out = m_stats;
	if (m_ready) {
		ssize_t free = nvs_calc_free_space(&m_fs);

		out->free = free < 0 ? 0 : (uint32_t)free;
	}
	k_mutex_unlock(&m_lock);
}

void app_data_flush(void)
{
	(void)app_counters_flush();
#if defined(CONFIG_LORAWAN_NVM_APP)
	(void)app_lrw_nvm_flush();
#endif
}

static int app_data_sys_init(void)
{
	/* Right after app_config_init (APPLICATION 0): settings_subsys_init has run,
	 * and before main() starts calibration, the radio or the counters. */
	int ret = data_init();

	if (ret) {
		LOG_ERR("Data partition unavailable: %d (runtime values not persisted)", ret);
	}
	return 0;
}

SYS_INIT(app_data_sys_init, APPLICATION, 1);

#if defined(CONFIG_ZTEST)
/* Simulated reboot: forget the RAM state and mount again. */
int app_data_test_reboot(void)
{
	m_ready = false;
	memset(&m_fs, 0, sizeof(m_fs));
	memset(&m_stats, 0, sizeof(m_stats));
	return data_init();
}
#endif /* defined(CONFIG_ZTEST) */

#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>

static int cmd_data_stats(const struct shell *shell, size_t argc, char **argv)
{
	struct app_data_stats st;

	app_data_get_stats(&st);
	shell_print(shell, "ready %d writes %u bytes %u errors %u migrated %u free %u", m_ready,
		    st.writes, st.bytes, st.errors, st.migrated, st.free);
#if defined(CONFIG_LORAWAN_NVM_APP)
	struct app_lrw_nvm_stats ls;

	app_lrw_nvm_get_stats(&ls);
	shell_print(shell, "lrw events %u crypto-writes %u group-writes %u errors %u reserved %u",
		    ls.events, ls.crypto_writes, ls.group_writes, ls.errors, ls.reserved);
#endif
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_data,
			       SHELL_CMD_ARG(stats, NULL, "Runtime data store statistics.",
					     cmd_data_stats, 1, 0),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(data, &sub_data, "Runtime data store (data_partition).", NULL);
#endif /* defined(CONFIG_SHELL) */
