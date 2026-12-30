/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_hall.h"
#include "app_alarm.h"
#include "app_counters.h"
#include "app_config.h"
#include "app_log.h"
#include "app_sensor_sim.h"

/* Zephyr includes */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

LOG_MODULE_REGISTER(app_hall, LOG_LEVEL_DBG);

static const struct gpio_dt_spec m_hall_left = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static const struct gpio_dt_spec m_hall_right = GPIO_DT_SPEC_GET(DT_ALIAS(sw1), gpios);

static struct app_hall_data m_hall_data;

K_MUTEX_DEFINE(m_hall_data_mutex);

#if defined(CONFIG_APP_SENSOR_SIM)
/* `sensor sim edge hall-*`: level read by the poll in place of the pin, -1 = pin. */
static atomic_t m_sim_left = ATOMIC_INIT(-1);
static atomic_t m_sim_right = ATOMIC_INIT(-1);

void app_hall_sim_set(bool left, int level)
{
	atomic_set(left ? &m_sim_left : &m_sim_right, level);
}

static bool sim_level(atomic_t *sim, bool pin)
{
	int v = (int)atomic_get(sim);

	return v < 0 ? pin : v != 0;
}
#else
#define sim_level(sim, pin) (pin)
#endif /* defined(CONFIG_APP_SENSOR_SIM) */
K_MUTEX_DEFINE(m_hall_gpio_mutex);

void app_hall_gpio_lock(void)
{
	k_mutex_lock(&m_hall_gpio_mutex, K_FOREVER);
}

void app_hall_gpio_unlock(void)
{
	k_mutex_unlock(&m_hall_gpio_mutex);
}

/* #340 M14: `prime` seeds m_hall_data from the real GPIO level without treating
 * it as a rise/fall edge — used once at init so a magnet already seated before
 * boot isn't reported as a brand-new activation on the first periodic poll. */
static int poll_impl(bool prime)
{
	int ret = 0;

	bool left_is_active = false;
	bool right_is_active = false;

	if (!g_app_config.cap_hall_left) {
		left_is_active = false;
	}

	if (!g_app_config.cap_hall_right) {
		right_is_active = false;
	}

	app_hall_gpio_lock();

	if (g_app_config.cap_hall_left) {
		ret = gpio_pin_configure_dt(&m_hall_left, GPIO_INPUT | GPIO_PULL_UP);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("gpio_pin_configure_dt", ret);
			goto restore;
		}
	}

	if (g_app_config.cap_hall_right) {
		ret = gpio_pin_configure_dt(&m_hall_right, GPIO_INPUT | GPIO_PULL_UP);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("gpio_pin_configure_dt", ret);
			goto restore;
		}
	}

	/* Let the pull-up settle before sampling. 2 us is borderline for the pin
	 * RC; 10 us costs nothing and is safely above it. */
	k_busy_wait(10);

	if (g_app_config.cap_hall_left) {
		int val = gpio_pin_get_dt(&m_hall_left);
		if (val < 0) {
			LOG_ERR_CALL_FAILED_INT("gpio_pin_get_dt", val);
			ret = val;
			goto restore;
		}
		/* gpio_pin_get_dt() already applies the devicetree GPIO_ACTIVE_LOW
		 * flag (sw0/hall_l), so val is 1 when the magnet is present — do not
		 * negate again (#352, matches app_calibration.c's read_hall_gpio()). */
		left_is_active = sim_level(&m_sim_left, val);
	}

	if (g_app_config.cap_hall_right) {
		int val = gpio_pin_get_dt(&m_hall_right);
		if (val < 0) {
			LOG_ERR_CALL_FAILED_INT("gpio_pin_get_dt", val);
			ret = val;
			goto restore;
		}
		right_is_active = sim_level(&m_sim_right, val);
	}

restore:
	if (g_app_config.cap_hall_left) {
		int err = gpio_pin_configure_dt(&m_hall_left, GPIO_INPUT | GPIO_PULL_DOWN);
		if (err) {
			LOG_ERR_CALL_FAILED_INT("gpio_pin_configure_dt", err);
			if (!ret) {
				ret = err;
			}
		}
	}

	if (g_app_config.cap_hall_right) {
		int err = gpio_pin_configure_dt(&m_hall_right, GPIO_INPUT | GPIO_PULL_DOWN);
		if (err) {
			LOG_ERR_CALL_FAILED_INT("gpio_pin_configure_dt", err);
			if (!ret) {
				ret = err;
			}
		}
	}

	app_hall_gpio_unlock();

	if (ret) {
		return ret;
	}

	k_mutex_lock(&m_hall_data_mutex, K_FOREVER);

	bool left_rise = !prime && (!m_hall_data.left_is_active && left_is_active);
	bool left_fall = !prime && (m_hall_data.left_is_active && !left_is_active);
	bool right_rise = !prime && (!m_hall_data.right_is_active && right_is_active);
	bool right_fall = !prime && (m_hall_data.right_is_active && !right_is_active);

	m_hall_data.left_is_active = left_is_active;
	m_hall_data.right_is_active = right_is_active;

	if (left_rise) {
		if (g_app_config.hall_left_counter) {
			m_hall_data.left_count++;
		}
		LOG_DBG("Left hall switch activated, count: %u", m_hall_data.left_count);
	} else if (left_fall) {
		LOG_DBG("Left hall switch deactivated");
	}

	if (right_rise) {
		if (g_app_config.hall_right_counter) {
			m_hall_data.right_count++;
		}
		LOG_DBG("Right hall switch activated, count: %u", m_hall_data.right_count);
	} else if (right_fall) {
		LOG_DBG("Right hall switch deactivated");
	}

	/* #610: keep the reset-surviving mirror in step with the counters. */
	if ((left_rise && g_app_config.hall_left_counter) ||
	    (right_rise && g_app_config.hall_right_counter)) {
		app_counters_mirror_hall(m_hall_data.left_count, m_hall_data.right_count);
	}

	k_mutex_unlock(&m_hall_data_mutex);

	/* Fire alarm events after releasing the data mutex: app_alarm_event() takes
	 * the alarm lock and may enqueue an uplink. Keeping it outside avoids the
	 * data->alarm nested lock order and holding the data lock over alarm work. */
	if (left_rise) {
		app_alarm_event(APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_STATE, true);
	} else if (left_fall) {
		app_alarm_event(APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_STATE, false);
	}
	if (right_rise) {
		app_alarm_event(APP_SENSOR_CH_MOTHERBOARD_HALL_RIGHT_STATE, true);
	} else if (right_fall) {
		app_alarm_event(APP_SENSOR_CH_MOTHERBOARD_HALL_RIGHT_STATE, false);
	}

	return 0;
}

static int poll(void)
{
	return poll_impl(false);
}

static void hall_poll_work_handler(struct k_work *work)
{
	if (!g_app_config.cap_hall_left && !g_app_config.cap_hall_right) {
		return;
	}

	int ret = poll();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("poll", ret);
	}
}

static K_WORK_DEFINE(m_hall_poll_work, hall_poll_work_handler);

static void hall_timer_handler(struct k_timer *timer)
{
	k_work_submit(&m_hall_poll_work);
}

static K_TIMER_DEFINE(m_hall_timer, hall_timer_handler, NULL);

int app_hall_init(void)
{
	int ret;

	if (!gpio_is_ready_dt(&m_hall_left)) {
		LOG_ERR("Hall left GPIO device not ready");
		return -ENODEV;
	}

	if (!gpio_is_ready_dt(&m_hall_right)) {
		LOG_ERR("Hall right GPIO device not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&m_hall_left, GPIO_INPUT | GPIO_PULL_DOWN);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("gpio_pin_configure_dt", ret);
		return ret;
	}

	ret = gpio_pin_configure_dt(&m_hall_right, GPIO_INPUT | GPIO_PULL_DOWN);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("gpio_pin_configure_dt", ret);
		return ret;
	}

	/* #340 M14: seed m_hall_data from the real level before the periodic timer's
	 * first tick, so a magnet already seated at boot isn't latched as a fresh
	 * activation edge (spurious counter increment + alarm event). */
	ret = poll_impl(true);
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("poll_impl", ret);
		return ret;
	}

	k_timer_start(&m_hall_timer, K_MSEC(100), K_MSEC(100));

	return 0;
}

int app_hall_get_data(struct app_hall_data *data)
{
	if (!data) {
		return -EINVAL;
	}

	k_mutex_lock(&m_hall_data_mutex, K_FOREVER);
	*data = m_hall_data;
	k_mutex_unlock(&m_hall_data_mutex);

	return 0;
}

void app_hall_reset_count(bool left, bool right)
{
	k_mutex_lock(&m_hall_data_mutex, K_FOREVER);
	if (left) {
		m_hall_data.left_count = 0;
	}
	if (right) {
		m_hall_data.right_count = 0;
	}
	app_counters_mirror_hall(m_hall_data.left_count, m_hall_data.right_count);
	k_mutex_unlock(&m_hall_data_mutex);
}

void app_hall_reset_counts(void)
{
	app_hall_reset_count(true, true);
}

void app_hall_set_counts(uint32_t left, uint32_t right)
{
	k_mutex_lock(&m_hall_data_mutex, K_FOREVER);
	m_hall_data.left_count = left;
	m_hall_data.right_count = right;
	k_mutex_unlock(&m_hall_data_mutex);
}
