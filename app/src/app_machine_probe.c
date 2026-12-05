/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_machine_probe.h"
#include "app_log.h"
#include "app_w1_slots.h"
#include "app_w1.h"

/* STICKER includes */
#include <sticker/drivers/w1/ds28e17.h>

/* Zephyr includes */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/w1.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(app_machine_probe, LOG_LEVEL_DBG);

/* #340 M25: bounded retry around lis2dh12_init() in scan_callback() below. */
#define LIS2DH12_INIT_MAX_ATTEMPTS   3
#define LIS2DH12_INIT_RETRY_DELAY_MS 20

static uint8_t sht_crc8(const uint8_t *data, size_t len)
{
	uint8_t crc = 0xff;

	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int j = 0; j < 8; j++) {
			if (crc & 0x80) {
				crc = (crc << 1) ^ 0x31;
			} else {
				crc <<= 1;
			}
		}
	}

	return crc;
}

#define TMP112_I2C_ADDR  0x48
#define TMP112_INIT_TIME K_MSEC(10)
#define TMP112_CONV_TIME K_MSEC(50)

#define SHT30_I2C_ADDR  0x45
#define SHT30_INIT_TIME K_MSEC(100)
#define SHT30_CONV_TIME K_MSEC(100)

/* Machine Probe SHT sensor addresses (auto-detected at runtime) */
#define SHT43_I2C_ADDR 0x44
#define SHT33_I2C_ADDR 0x45

#define OPT3001_I2C_ADDR  0x44
#define OPT3001_INIT_TIME K_MSEC(10)
/* Single-shot conversion time. The convert config uses CT=0 (100 ms integration);
 * allow margin for the conversion-ready poll. Keeps the 1-Wire bus held ~150 ms
 * instead of 2 s per lux sample. */
#define OPT3001_CONV_TIME K_MSEC(150)

#define SI7210_I2C_ADDR 0x32

#define LIS2DH12_I2C_ADDR 0x19

#define LIS2DH12_CTRL_REG1     0x20
#define LIS2DH12_CTRL_REG2     0x21
#define LIS2DH12_CTRL_REG3     0x22
#define LIS2DH12_CTRL_REG4     0x23
#define LIS2DH12_CTRL_REG5     0x24
#define LIS2DH12_REFERENCE     0x26
#define LIS2DH12_STATUS_REG    0x27
#define LIS2DH12_INT1_CFG      0x30
#define LIS2DH12_INT1_SRC      0x31
#define LIS2DH12_INT1_THS      0x32
#define LIS2DH12_INT1_DURATION 0x33

/* Tilt-alert defaults — armed per probe inside the bus scan (see scan_callback)
 * so the alert survives runtime re-scans, not just the boot scan. */
#define MP_TILT_THRESHOLD 7
#define MP_TILT_DURATION  1

enum sht_type {
	SHT_TYPE_UNKNOWN = 0,
	SHT_TYPE_SHT30,
	SHT_TYPE_SHT43,
};

struct sensor {
	uint64_t serial_number;
	const struct device *dev;
	enum sht_type sht_type;
};

static K_MUTEX_DEFINE(m_lock);

static struct app_w1 m_w1;

static struct sensor m_sensors[] = {
	{.dev = DEVICE_DT_GET(DT_NODELABEL(machine_probe_0))},
	{.dev = DEVICE_DT_GET(DT_NODELABEL(machine_probe_1))},
	{.dev = DEVICE_DT_GET(DT_NODELABEL(machine_probe_2))},
	{.dev = DEVICE_DT_GET(DT_NODELABEL(machine_probe_3))},
};

BUILD_ASSERT(offsetof(struct sensor, serial_number) == 0,
	     "pick_instance reads the serial at offset 0");

static int m_count;

static int tmp112_init(const struct device *dev)
{
	int ret;

	uint8_t write_buf[3];

	write_buf[0] = 0x01;
	write_buf[1] = 0x01;
	write_buf[2] = 0x80;

	ret = ds28e17_i2c_write(dev, TMP112_I2C_ADDR, write_buf, 3);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int tmp112_convert(const struct device *dev)
{
	int ret;

	uint8_t write_buf[3];

	write_buf[0] = 0x01;
	write_buf[1] = 0x81;
	write_buf[2] = 0x80;

	ret = ds28e17_i2c_write(dev, TMP112_I2C_ADDR, write_buf, 3);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int tmp112_read(const struct device *dev, float *temperature)
{
	int ret;

	uint8_t write_buf[1];
	uint8_t read_buf[2];

	write_buf[0] = 0x01;

	ret = ds28e17_i2c_write_read(dev, TMP112_I2C_ADDR, write_buf, 1, read_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	if ((read_buf[0] & 0x81) != 0x81) {
		LOG_ERR("Conversion not done");
		return -EBUSY;
	}

	write_buf[0] = 0x00;

	ret = ds28e17_i2c_write_read(dev, TMP112_I2C_ADDR, write_buf, 1, read_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	if (temperature) {
		*temperature = ((int16_t)sys_get_be16(&read_buf[0]) >> 4) * 0.0625f;
	}

	return 0;
}

static int sht30_init(const struct device *dev)
{
	int ret;

	uint8_t write_buf[2];

	write_buf[0] = 0x30;
	write_buf[1] = 0xa2;

	ret = ds28e17_i2c_write(dev, SHT30_I2C_ADDR, write_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int sht30_convert(const struct device *dev)
{
	int ret;

	uint8_t write_buf[2];

	write_buf[0] = 0x24;
	write_buf[1] = 0x00;

	ret = ds28e17_i2c_write(dev, SHT30_I2C_ADDR, write_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int sht30_read(const struct device *dev, float *temperature, float *humidity)
{
	int ret;

	uint8_t read_buf[6];

	ret = ds28e17_i2c_read(dev, SHT30_I2C_ADDR, read_buf, 6);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_read", ret);
		return ret;
	}

	if (sht_crc8(&read_buf[0], 2) != read_buf[2] || sht_crc8(&read_buf[3], 2) != read_buf[5]) {
		LOG_ERR("CRC mismatch");
		return -EIO;
	}

	if (temperature) {
		*temperature = -45.f + 175.f * (float)sys_get_be16(&read_buf[0]) / 65535.f;
	}

	if (humidity) {
		*humidity = 100.f * (float)sys_get_be16(&read_buf[3]) / 65535.f;
	}

	return 0;
}

static int sht43_init(const struct device *dev)
{
	int ret;

	uint8_t write_buf[1];

	/* SHT43 soft reset command */
	write_buf[0] = 0x94;

	ret = ds28e17_i2c_write(dev, SHT43_I2C_ADDR, write_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int sht43_convert(const struct device *dev)
{
	int ret;

	uint8_t write_buf[1];

	/* SHT43 measure T & RH, high precision */
	write_buf[0] = 0xfd;

	ret = ds28e17_i2c_write(dev, SHT43_I2C_ADDR, write_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int sht43_read(const struct device *dev, float *temperature, float *humidity)
{
	int ret;

	uint8_t read_buf[6];

	ret = ds28e17_i2c_read(dev, SHT43_I2C_ADDR, read_buf, 6);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_read", ret);
		return ret;
	}

	if (sht_crc8(&read_buf[0], 2) != read_buf[2] || sht_crc8(&read_buf[3], 2) != read_buf[5]) {
		LOG_ERR("CRC mismatch");
		return -EIO;
	}

	if (temperature) {
		*temperature = -45.f + 175.f * (float)sys_get_be16(&read_buf[0]) / 65535.f;
	}

	if (humidity) {
		*humidity = -6.f + 125.f * (float)sys_get_be16(&read_buf[3]) / 65535.f;
		if (*humidity < 0.f) {
			*humidity = 0.f;
		} else if (*humidity > 100.f) {
			*humidity = 100.f;
		}
	}

	return 0;
}

static int sht_read_serial(const struct device *dev, uint32_t *serial_number,
			   enum sht_type *detected_type)
{
	int ret;

	uint8_t write_buf[2];
	uint8_t read_buf[6];

	/* Use write_read to keep the I2C transaction atomic — separate
	 * write + read causes a 1-Wire bus reset in between, which
	 * aborts the pending I2C state on the DS28E17. */

	/* Try SHT43 first (address 0x44, command 0x89) */
	write_buf[0] = 0x89;
	ret = ds28e17_i2c_write_read(dev, SHT43_I2C_ADDR, write_buf, 1, read_buf, 6);
	if (ret == 0 && sht_crc8(&read_buf[0], 2) == read_buf[2] &&
	    sht_crc8(&read_buf[3], 2) == read_buf[5]) {
		LOG_DBG("SHT43 detected");
		if (detected_type) {
			*detected_type = SHT_TYPE_SHT43;
		}
		goto parse_serial;
	}

	/* Fallback to SHT30/SHT33 (address 0x45, command 0x3780) */
	write_buf[0] = 0x37;
	write_buf[1] = 0x80;
	ret = ds28e17_i2c_write_read(dev, SHT33_I2C_ADDR, write_buf, 2, read_buf, 6);
	if (ret == 0 && sht_crc8(&read_buf[0], 2) == read_buf[2] &&
	    sht_crc8(&read_buf[3], 2) == read_buf[5]) {
		/* CRC-check the serial read (same as the SHT43 branch) — addr 0x45 can
		 * collide with an OPT3001 on some probes, so an un-validated response
		 * must not be accepted as an SHT. */
		LOG_DBG("SHT33 detected");
		if (detected_type) {
			*detected_type = SHT_TYPE_SHT30;
		}
		goto parse_serial;
	}

	LOG_ERR("No SHT sensor detected");
	return -ENODEV;

parse_serial:
	if (serial_number) {
		*serial_number = ((uint32_t)read_buf[0] << 24) | ((uint32_t)read_buf[1] << 16) |
				 ((uint32_t)read_buf[3] << 8) | (uint32_t)read_buf[4];
	}

	return 0;
}

static int opt3001_init(const struct device *dev)
{
	int ret;

	uint8_t write_buf[3];

	write_buf[0] = 0x01;
	write_buf[1] = 0xc8;
	write_buf[2] = 0x10;

	ret = ds28e17_i2c_write(dev, OPT3001_I2C_ADDR, write_buf, 3);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int opt3001_convert(const struct device *dev)
{
	int ret;

	uint8_t write_buf[3];

	write_buf[0] = 0x01;
	/* 0xC2 0x10: RN=auto, CT=0 (100 ms), M=01 single-shot. CT=1 (0xCA) would be
	 * an 800 ms integration — unnecessary here and it pins the 1-Wire bus. */
	write_buf[1] = 0xc2;
	write_buf[2] = 0x10;

	ret = ds28e17_i2c_write(dev, OPT3001_I2C_ADDR, write_buf, 3);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int opt3001_read(const struct device *dev, float *illuminance)
{
	int ret;

	uint8_t write_buf[1];
	uint8_t read_buf[2];

	write_buf[0] = 0x01;

	ret = ds28e17_i2c_write_read(dev, OPT3001_I2C_ADDR, write_buf, 1, read_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	if ((read_buf[0] & 0x06) != 0x00 || (read_buf[1] & 0x80) != 0x80) {
		LOG_ERR("Unexpected response");
		return -EIO;
	}

	write_buf[0] = 0x00;

	ret = ds28e17_i2c_write_read(dev, OPT3001_I2C_ADDR, write_buf, 1, read_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	if (illuminance) {
		uint16_t reg = sys_get_be16(&read_buf[0]);
		*illuminance = ((1 << (reg >> 12)) * (reg & 0xfff)) * 0.01f;
	}

	return 0;
}

static int si7210_read(const struct device *dev, float *magnetic_field)
{
	int ret;

	uint8_t write_buf[2];
	uint8_t read_buf[1];

	ret = ds28e17_i2c_read(dev, SI7210_I2C_ADDR, read_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_read", ret);
		return ret;
	}

	write_buf[0] = 0xc4;
	write_buf[1] = 0x04;

	ret = ds28e17_i2c_write(dev, SI7210_I2C_ADDR, write_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		goto sleep;
	}

	/* Wait for ONEBURST measurement to complete (~3ms typical) */
	k_sleep(K_MSEC(5));

	write_buf[0] = 0xc1;

	ret = ds28e17_i2c_write_read(dev, SI7210_I2C_ADDR, write_buf, 1, read_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		goto sleep;
	}

	uint8_t reg_dspsigm = read_buf[0];

	/* Dspsigm bit 7 is the "Fresh" flag: the Si7210 sets it when a new ONEBURST
	 * conversion result is available. The DS28E17 1-Wire readback is not
	 * CRC-protected, so a flipped bit on a long machine-probe cable could inject a
	 * silent bad field value (and a false hall alarm). If Fresh is clear the byte
	 * is stale or corrupt on the wire — reject the read rather than trust it (#219). */
	if (!(reg_dspsigm & BIT(7))) {
		LOG_WRN("Si7210 Dspsigm not fresh (0x%02x), discarding read", reg_dspsigm);
		ret = -EIO;
		goto sleep;
	}

	write_buf[0] = 0xc2;

	ret = ds28e17_i2c_write_read(dev, SI7210_I2C_ADDR, write_buf, 1, read_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		goto sleep;
	}

	uint8_t reg_dspsigl = read_buf[0];

	if (magnetic_field) {
		*magnetic_field = ((256 * (reg_dspsigm & 0x7f) + reg_dspsigl) - 16384) * 0.00125f;
	}

sleep:
	/* S-7 (#552): put the Si7210 back to sleep on every path after the wake-up
	 * read, error paths included. */
	write_buf[0] = 0xc4;
	write_buf[1] = 0x01;

	int err = ds28e17_i2c_write(dev, SI7210_I2C_ADDR, write_buf, 2);

	if (err) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", err);
	}

	return ret ? ret : err;
}

static int lis2dh12_init(const struct device *dev)
{
	int ret;

	uint8_t write_buf[2];

#define LIS2DH12_WRITE_REG(reg, val)                                                               \
	do {                                                                                       \
		write_buf[0] = reg;                                                                \
		write_buf[1] = val;                                                                \
		ret = ds28e17_i2c_write(dev, LIS2DH12_I2C_ADDR, write_buf, 2);                     \
		if (ret) {                                                                         \
			LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);                         \
			return ret;                                                                \
		}                                                                                  \
	} while (0)

	/* Reboot memory content */
	LIS2DH12_WRITE_REG(LIS2DH12_CTRL_REG5, 0x80);

	k_sleep(K_MSEC(10));

	/* Enable block data update and set scale to +/-4g */
	LIS2DH12_WRITE_REG(LIS2DH12_CTRL_REG4, 0x90);

	/* High-pass filter enabled for INT1 */
	LIS2DH12_WRITE_REG(LIS2DH12_CTRL_REG2, 0x01);

	/* Enable IA1 interrupt on INT1 pin */
	LIS2DH12_WRITE_REG(LIS2DH12_CTRL_REG3, 0x40);

	/* Latch INT1 interrupt request */
	LIS2DH12_WRITE_REG(LIS2DH12_CTRL_REG5, 0x08);

	/* 10 Hz, normal mode, X/Y/Z enabled */
	LIS2DH12_WRITE_REG(LIS2DH12_CTRL_REG1, 0x27);

#undef LIS2DH12_WRITE_REG

	k_sleep(K_MSEC(50));

	return 0;
}

static int lis2dh12_read(const struct device *dev, float *accel_x, float *accel_y, float *accel_z)
{
	int ret;

	uint8_t write_buf[1];
	uint8_t read_buf[7];

	write_buf[0] = 0x80 | LIS2DH12_STATUS_REG;

	ret = ds28e17_i2c_write_read(dev, LIS2DH12_I2C_ADDR, write_buf, 1, read_buf, 7);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	if (!(read_buf[0] & BIT(3))) {
		return -ENODATA;
	}

	int16_t sample_x = sys_get_le16(&read_buf[1]);
	int16_t sample_y = sys_get_le16(&read_buf[3]);
	int16_t sample_z = sys_get_le16(&read_buf[5]);

	/* S-6 (#552): FS = +-4 g (CTRL_REG4 0x90). LIS2DH12 datasheet (DocID025056,
	 * Table 4): 8 mg/digit at 10-bit normal mode on the left-justified 16-bit
	 * output = 0.125 mg/LSB, i.e. 8000 LSB/g (not 8192: that read 2.3 % low). */
	if (accel_x) {
		*accel_x = sample_x / 8000.f * 9.80665f;
	}

	if (accel_y) {
		*accel_y = sample_y / 8000.f * 9.80665f;
	}

	if (accel_z) {
		*accel_z = sample_z / 8000.f * 9.80665f;
	}

	return 0;
}

static int lis2dh12_enable_alert(const struct device *dev, int threshold, int duration)
{
	int ret;

	uint8_t write_buf[2];
	uint8_t read_buf[1];

	write_buf[0] = LIS2DH12_INT1_THS;
	write_buf[1] = threshold & BIT_MASK(7);

	ret = ds28e17_i2c_write(dev, LIS2DH12_I2C_ADDR, write_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	write_buf[0] = LIS2DH12_INT1_DURATION;
	write_buf[1] = duration & BIT_MASK(7);

	ret = ds28e17_i2c_write(dev, LIS2DH12_I2C_ADDR, write_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	write_buf[0] = LIS2DH12_REFERENCE;

	ret = ds28e17_i2c_write_read(dev, LIS2DH12_I2C_ADDR, write_buf, 1, read_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	write_buf[0] = LIS2DH12_INT1_CFG;
	write_buf[1] = 0x2a;

	ret = ds28e17_i2c_write(dev, LIS2DH12_I2C_ADDR, write_buf, 2);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write", ret);
		return ret;
	}

	return 0;
}

static int lis2dh12_get_interrupt(const struct device *dev, bool *is_active)
{
	int ret;

	uint8_t write_buf[1];
	uint8_t read_buf[1];

	write_buf[0] = LIS2DH12_INT1_SRC;

	ret = ds28e17_i2c_write_read(dev, LIS2DH12_I2C_ADDR, write_buf, 1, read_buf, 1);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_i2c_write_read", ret);
		return ret;
	}

	/* The DS28E17 1-Wire data readback is not CRC-protected and tilt is a single
	 * bit, so a flipped bit on a long cable would inject a false tilt alert.
	 * INT1_SRC bit 7 is reserved-zero: a set bit 7 means the byte was corrupted
	 * on the wire — discard it rather than trust the IA bit. (A true double-read
	 * can't help here: INT1_SRC is latched and clears on read.) */
	if (read_buf[0] & BIT(7)) {
		LOG_WRN("LIS2DH INT1_SRC readback corrupt (0x%02x), ignoring", read_buf[0]);
		*is_active = false;
		return 0;
	}

	*is_active = read_buf[0] & BIT(6) ? true : false;

	return 0;
}

static int scan_callback(struct w1_rom rom, void *user_data)
{
	int ret;

	if (rom.family != 0x19) {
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

	struct w1_slave_config config = {.rom = rom};
	ret = ds28e17_set_w1_config(m_sensors[idx].dev, config);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_set_w1_config", ret);
		return ret;
	}

	ret = ds28e17_write_config(m_sensors[idx].dev, DS28E17_I2C_SPEED_100_KHZ);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_write_config", ret);
		return ret;
	}

	/* #340 M25: a single transient I2C error (rail settling, bus contention)
	 * used to drop the whole probe (temp/humidity/illuminance/accel/tilt, not
	 * just tilt) for this scan, with no retry — permanently disabled until a
	 * manual rescan or reboot, since app_machine_probe_scan() only runs once at
	 * boot for an already-taught slot. Retry a bounded number of times with a
	 * short settle delay before giving up. */
	for (int attempt = 1; attempt <= LIS2DH12_INIT_MAX_ATTEMPTS; attempt++) {
		ret = lis2dh12_init(m_sensors[idx].dev);
		if (!ret) {
			break;
		}
		if (attempt < LIS2DH12_INIT_MAX_ATTEMPTS) {
			LOG_WRN("lis2dh12_init attempt %d/%d failed: %d, retrying", attempt,
				LIS2DH12_INIT_MAX_ATTEMPTS, ret);
			k_sleep(K_MSEC(LIS2DH12_INIT_RETRY_DELAY_MS));
		}
	}
	if (ret) {
		/* #485 S3: register the probe anyway. Dropping it lost its SHT, TMP112
		 * and OPT3001 channels too and left the slot ABSENT until a reboot,
		 * while #431 promises per-part reporting. The accelerometer channels
		 * read NaN instead; a LIS2DH12 that answers later in its power-down
		 * default is re-initialized by the -ENODATA path of
		 * app_machine_probe_read_accelerometer(). */
		LOG_WRN("Machine probe %llu: LIS2DH12 init failed (%d), registering without "
			"accelerometer",
			serial_number, ret);
	} else {
		/* Arm tilt detection here, on every scan (incl. runtime re-scan/enroll).
		 * lis2dh12_init just BOOTed CTRL_REG5 and wiped the INT1 config, so
		 * arming only from app_sensor_init would silently disable tilt after
		 * any later `w1 scan`. Non-fatal: register the probe even if arming
		 * fails. */
		ret = lis2dh12_enable_alert(m_sensors[idx].dev, MP_TILT_THRESHOLD,
					    MP_TILT_DURATION);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("lis2dh12_enable_alert", ret);
		}
	}

	/* Re-detect the SHT variant on every (re)scan: the cached sht_type is only
	 * probed while UNKNOWN, so a slot reused for a swapped probe would otherwise
	 * keep the previous part's type and issue the wrong SHT command (#267). */
	m_sensors[idx].sht_type = SHT_TYPE_UNKNOWN;
	m_sensors[idx].serial_number = serial_number;
	if (idx == m_count) {
		m_count++;
	}

	LOG_DBG("Registered serial number: %llu", serial_number);

	return 0;
}

int app_machine_probe_scan(void)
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
		res = ret;
		goto error;
	}

	m_count = 0;

	ret = app_w1_scan(&m_w1, dev, scan_callback, NULL);
	if (ret < 0) {
		LOG_ERR_CALL_FAILED_INT("app_w1_scan", ret);
		res = ret;
		goto error;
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

int app_machine_probe_get_count(void)
{
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	int count = m_count;
	k_mutex_unlock(&m_lock);

	return count;
}

/* Shared 1-Wire/DS28E17 access prologue+epilogue for every machine-probe read.
 * Was previously a COMM_PROLOGUE/COMM_EPILOGUE macro pair inlined into each of
 * the five read_* functions; pulling it into real functions saves ~1 KB of flash
 * (#220.D) with no behaviour change. On success the bus mutex stays held and the
 * 1-Wire master is acquired — the caller runs its sensor sequence, then must call
 * mp_comm_end() to release the bus and unlock. */
static int mp_comm_begin(int index, uint64_t *serial_number, const struct device **out_bus)
{
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&m_lock, K_FOREVER);
	if (index < 0 || index >= m_count || !m_count) {
		k_mutex_unlock(&m_lock);
		return -ERANGE;
	}
	static const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(ds2484));
	*out_bus = dev;
	if (!device_is_ready(dev)) {
		LOG_ERR("Device not ready");
		k_mutex_unlock(&m_lock);
		return -ENODEV;
	}
	if (serial_number) {
		*serial_number = m_sensors[index].serial_number;
	}
	int ret = app_w1_acquire(&m_w1, dev);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_w1_acquire", ret);
		goto error;
	}
	if (!device_is_ready(m_sensors[index].dev)) {
		LOG_ERR("Device not ready");
		ret = -ENODEV;
		goto error;
	}
	ret = ds28e17_write_config(m_sensors[index].dev, DS28E17_I2C_SPEED_100_KHZ);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("ds28e17_write_config", ret);
		goto error;
	}
	return 0;
error:
	/* Mirror the old macro: release on any post-lock failure, then unlock. */
	(void)app_w1_release(&m_w1, dev);
	k_mutex_unlock(&m_lock);
	return ret;
}

static int mp_comm_end(const struct device *bus, int res)
{
	int ret = app_w1_release(&m_w1, bus);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_w1_release", ret);
		res = res ? res : ret;
	}
	k_mutex_unlock(&m_lock);
	return res;
}

#define COMM_PROLOGUE                                                                              \
	const struct device *bus;                                                                  \
	int ret;                                                                                   \
	int res = mp_comm_begin(index, serial_number, &bus);                                       \
	if (res) {                                                                                 \
		return res;                                                                        \
	}

#define COMM_EPILOGUE                                                                              \
error:                                                                                             \
	return mp_comm_end(bus, res);

/* L-25: application-level plausibility gate, mirroring the onboard SHT4x (#202)
 * and DS18B20 (#180). A stuck machine-probe part can return a finite but
 * out-of-range value that would otherwise feed a false threshold alarm; reject
 * it to NaN instead, so the reading reads as absent (→ no_data watchdog) rather
 * than plausibly-wrong. */
#define MP_TEMP_MIN (-45.0f)
#define MP_TEMP_MAX 130.0f
#define MP_HUM_MIN  0.0f
#define MP_HUM_MAX  100.0f

int app_machine_probe_read_thermometer(int index, uint64_t *serial_number, float *temperature)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (temperature) {
		*temperature = NAN;
	}

	COMM_PROLOGUE

	if (!res) {
		ret = tmp112_init(m_sensors[index].dev);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("tmp112_init", ret);
			res = ret;
			goto error;
		}
	}

	k_sleep(TMP112_INIT_TIME);

	if (!res) {
		ret = tmp112_convert(m_sensors[index].dev);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("tmp112_convert", ret);
			res = ret;
			goto error;
		}
	}

	k_sleep(TMP112_CONV_TIME);

	if (!res) {
		ret = tmp112_read(m_sensors[index].dev, temperature);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("tmp112_read", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && temperature) {
		LOG_DBG("Temperature: %s%d.%02d C", APP_FP2(*temperature));
		if (*temperature < MP_TEMP_MIN || *temperature > MP_TEMP_MAX) {
			LOG_WRN("Implausible machine-probe temperature %s%d.%02d C rejected (L-25)",
				APP_FP2(*temperature));
			*temperature = NAN;
		}
	}

	COMM_EPILOGUE
}

int app_machine_probe_read_hygrometer(int index, uint64_t *serial_number, float *temperature,
				      float *humidity)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (temperature) {
		*temperature = NAN;
	}

	if (humidity) {
		*humidity = NAN;
	}

	COMM_PROLOGUE

	if (!res && m_sensors[index].sht_type == SHT_TYPE_UNKNOWN) {
		ret = sht_read_serial(m_sensors[index].dev, NULL, &m_sensors[index].sht_type);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("sht_read_serial", ret);
			res = ret;
			goto error;
		}
	}

	if (!res) {
		if (m_sensors[index].sht_type == SHT_TYPE_SHT43) {
			ret = sht43_init(m_sensors[index].dev);
		} else {
			ret = sht30_init(m_sensors[index].dev);
		}
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("sht_init", ret);
			res = ret;
			goto error;
		}
	}

	k_sleep(SHT30_INIT_TIME);

	if (!res) {
		if (m_sensors[index].sht_type == SHT_TYPE_SHT43) {
			ret = sht43_convert(m_sensors[index].dev);
		} else {
			ret = sht30_convert(m_sensors[index].dev);
		}
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("sht_convert", ret);
			res = ret;
			goto error;
		}
	}

	k_sleep(SHT30_CONV_TIME);

	if (!res) {
		if (m_sensors[index].sht_type == SHT_TYPE_SHT43) {
			ret = sht43_read(m_sensors[index].dev, temperature, humidity);
		} else {
			ret = sht30_read(m_sensors[index].dev, temperature, humidity);
		}
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("sht_read", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && temperature) {
		LOG_DBG("Temperature: %s%d.%02d C", APP_FP2(*temperature));
		if (*temperature < MP_TEMP_MIN || *temperature > MP_TEMP_MAX) {
			LOG_WRN("Implausible machine-probe temperature %s%d.%02d C rejected (L-25)",
				APP_FP2(*temperature));
			*temperature = NAN;
		}
	}

	if (!res && humidity) {
		LOG_DBG("Humidity: %s%d.%01d %%", APP_FP1(*humidity));
		if (*humidity < MP_HUM_MIN || *humidity > MP_HUM_MAX) {
			LOG_WRN("Implausible machine-probe humidity %s%d.%01d %% rejected (L-25)",
				APP_FP1(*humidity));
			*humidity = NAN;
		}
	}

	COMM_EPILOGUE
}

int app_machine_probe_read_hygrometer_serial(int index, uint64_t *serial_number,
					     uint32_t *sht_serial_number)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (sht_serial_number) {
		*sht_serial_number = 0;
	}

	COMM_PROLOGUE

	if (!res) {
		ret = sht_read_serial(m_sensors[index].dev, sht_serial_number,
				      &m_sensors[index].sht_type);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("sht_read_serial", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && sht_serial_number) {
		LOG_DBG("Serial number: %u", *sht_serial_number);
	}

	COMM_EPILOGUE
}

int app_machine_probe_read_lux_meter(int index, uint64_t *serial_number, float *illuminance)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (illuminance) {
		*illuminance = NAN;
	}

	COMM_PROLOGUE

	if (!res) {
		ret = opt3001_init(m_sensors[index].dev);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("opt3001_init", ret);
			res = ret;
			goto error;
		}
	}

	k_sleep(OPT3001_INIT_TIME);

	if (!res) {
		ret = opt3001_convert(m_sensors[index].dev);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("opt3001_convert", ret);
			res = ret;
			goto error;
		}
	}

	k_sleep(OPT3001_CONV_TIME);

	if (!res) {
		ret = opt3001_read(m_sensors[index].dev, illuminance);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("opt3001_read", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && illuminance) {
		LOG_DBG("Illuminance: %d lux", APP_FP0(*illuminance));
	}

	COMM_EPILOGUE
}

int app_machine_probe_read_magnetometer(int index, uint64_t *serial_number, float *magnetic_field)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (magnetic_field) {
		*magnetic_field = NAN;
	}

	COMM_PROLOGUE

	if (!res) {
		ret = si7210_read(m_sensors[index].dev, magnetic_field);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("si7210_read", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && magnetic_field) {
		LOG_DBG("Magnetic field: %s%d.%02d mT", APP_FP2(*magnetic_field));
	}

	COMM_EPILOGUE
}

int app_machine_probe_read_accelerometer(int index, uint64_t *serial_number, float *accel_x,
					 float *accel_y, float *accel_z, int *orientation)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (accel_x) {
		*accel_x = NAN;
	}

	if (accel_y) {
		*accel_y = NAN;
	}

	if (accel_z) {
		*accel_z = NAN;
	}

	if (orientation) {
		*orientation = INT_MAX;
	}

	COMM_PROLOGUE

	if (!res) {
		ret = lis2dh12_read(m_sensors[index].dev, accel_x, accel_y, accel_z);
		if (ret == -ENODATA) {
			/* The chip answers but does not sample: it lost power (probe
			 * unplugged and plugged back, brownout) and is back in its
			 * power-down default, with the tilt alert disarmed too. The
			 * scan-time setup does not run again for a bound slot, so redo
			 * it here; the next sample reads again. */
			LOG_WRN("Machine probe idx %d: LIS2DH12 not sampling, re-initializing",
				index);
			ret = lis2dh12_init(m_sensors[index].dev);
			if (!ret) {
				ret = lis2dh12_enable_alert(m_sensors[index].dev, MP_TILT_THRESHOLD,
							    MP_TILT_DURATION);
			}
			if (ret) {
				LOG_ERR_CALL_FAILED_INT("lis2dh12 re-init", ret);
			}
			res = -ENODATA;
			goto error;
		}
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("lis2dh12_read", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && accel_x) {
		LOG_DBG("Acceleration in X-axis: %s%d.%03d m/s^2", APP_FP3(*accel_x));
	}

	if (!res && accel_y) {
		LOG_DBG("Acceleration in Y-axis: %s%d.%03d m/s^2", APP_FP3(*accel_y));
	}

	if (!res && accel_z) {
		LOG_DBG("Acceleration in Z-axis: %s%d.%03d m/s^2", APP_FP3(*accel_z));
	}

	COMM_EPILOGUE
}

int app_machine_probe_get_tilt_alert(int index, uint64_t *serial_number, bool *is_active)
{
	if (serial_number) {
		*serial_number = UINT64_MAX;
	}

	if (is_active) {
		*is_active = false;
	}

	COMM_PROLOGUE

	if (!res && is_active) {
		ret = lis2dh12_get_interrupt(m_sensors[index].dev, is_active);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("lis2dh12_get_interrupt", ret);
			res = ret;
			goto error;
		}
	}

	if (!res && is_active) {
		LOG_DBG("Alert active: %s", *is_active ? "true" : "false");
	}

	COMM_EPILOGUE
}
