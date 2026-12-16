/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_ds18b20.h"
#include "app_log.h"
#include "app_w1_slots.h"
#include "app_w1.h"

/* Zephyr includes */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/w1_sensor.h>
#include <zephyr/drivers/w1.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(app_ds18b20, LOG_LEVEL_DBG);

struct sensor {
	uint64_t serial_number;
	const struct device *dev;
};

static K_MUTEX_DEFINE(m_lock);

static struct app_w1 m_w1;

static struct sensor m_sensors[] = {
	{.dev = DEVICE_DT_GET(DT_NODELABEL(ds18b20_0))},
	{.dev = DEVICE_DT_GET(DT_NODELABEL(ds18b20_1))},
	{.dev = DEVICE_DT_GET(DT_NODELABEL(ds18b20_2))},
	{.dev = DEVICE_DT_GET(DT_NODELABEL(ds18b20_3))},
};

BUILD_ASSERT(offsetof(struct sensor, serial_number) == 0,
	     "pick_instance reads the serial at offset 0");

static int m_count;

static int scan_callback(struct w1_rom rom, void *user_data)
{
	int ret;

	if (rom.family != 0x28) {
		return 0;
	}

	uint64_t serial_number = sys_get_le48(rom.serial);

	/* S-2 (#552): a taught ROM never loses its instance to scan order. */
	int idx = app_w1_slots_pick_instance(serial_number, m_sensors, sizeof(m_sensors[0]),
					     m_count, ARRAY_SIZE(m_sensors));

	if (idx < 0) {
		LOG_WRN("No more space for additional device: %llu", serial_number);
		return 0;
	}

	if (!device_is_ready(m_sensors[idx].dev)) {
		LOG_ERR("Device not ready");
		return -ENODEV;
	}

	struct sensor_value val;
	w1_rom_to_sensor_value(&rom, &val);

	ret = sensor_attr_set(m_sensors[idx].dev, SENSOR_CHAN_ALL, SENSOR_ATTR_W1_ROM, &val);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("sensor_attr_set", ret);
		return ret;
	}

	m_sensors[idx].serial_number = serial_number;
	if (idx == m_count) {
		if (idx == m_count) {
			m_count++;
		}
	}

	LOG_DBG("Registered serial number: %llu", serial_number);

	return 0;
}

int app_ds18b20_scan(void)
{
	int ret;
	int res = 0;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	static const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(ds2484));

	if (!device_is_ready(dev)) {
		LOG_ERR("Device not ready");
		k_mutex_unlock(&m_lock);
		return -ENODEV;
	}

	ret = app_w1_acquire(&m_w1, dev);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_w1_acquire", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	m_count = 0;

	ret = app_w1_scan(&m_w1, dev, scan_callback, NULL);
	if (ret < 0) {
		LOG_ERR_CALL_FAILED_INT("app_w1_scan", ret);
		res = ret;
	}

	ret = app_w1_release(&m_w1, dev);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_w1_release", ret);
		res = res ? res : ret;
	}

	k_mutex_unlock(&m_lock);

	return res;
}

int app_ds18b20_get_count(void)
{
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	int count = m_count;
	k_mutex_unlock(&m_lock);

	return count;
}

int app_ds18b20_read(int index, uint64_t *serial_number, float *temperature)
{
	int ret;
	int res = 0;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	if (index < 0 || index >= m_count || !m_count) {
		k_mutex_unlock(&m_lock);
		return -ERANGE;
	}

	static const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(ds2484));

	if (!device_is_ready(dev)) {
		LOG_ERR("Device not ready");
		k_mutex_unlock(&m_lock);
		return -ENODEV;
	}

	if (serial_number) {
		*serial_number = m_sensors[index].serial_number;
	}

	ret = app_w1_acquire(&m_w1, dev);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_w1_acquire", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	if (!device_is_ready(m_sensors[index].dev)) {
		LOG_ERR("Device not ready");
		res = -ENODEV;
		goto error;
	}

	ret = sensor_sample_fetch(m_sensors[index].dev);
	if (ret) {
		/* #553: one retry; a single 1-Wire glitch (CRC, presence) must not
		 * cost the whole sample. */
		LOG_WRN("DS18B20 %d fetch failed (%d); retrying", index, ret);
		ret = sensor_sample_fetch(m_sensors[index].dev);
	}
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("sensor_sample_fetch", ret);
		res = ret;
		goto error;
	}

	struct sensor_value val;
	ret = sensor_channel_get(m_sensors[index].dev, SENSOR_CHAN_AMBIENT_TEMP, &val);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("sensor_channel_get", ret);
		res = ret;
		goto error;
	}

	float temperature_ = val.val1 + val.val2 / 1000000.f;

	LOG_DBG("Temperature: %s%d.%02d C", APP_FP2(temperature_));

	if (temperature) {
		*temperature = temperature_;
	}

error:
	ret = app_w1_release(&m_w1, dev);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_w1_release", ret);
		res = res ? res : ret;
	}

	k_mutex_unlock(&m_lock);

	return res;
}
