/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_accel.h"
#include "app_log.h"
#include "app_buzzer.h"
#include "app_ds18b20.h"
#include "app_hall.h"
#include "app_input.h"
#include "app_led.h"
#include "app_radio_lrw.h"
#include "app_nfc.h"
#include "app_radio.h"
#if defined(CONFIG_RADIO_P2P)
#include "app_radio_p2p.h"
#endif
#include "app_report.h"
#include "app_machine_probe.h"
#include "app_sensor.h"
#include "app_sht4x.h"
#include "app_ccm.h"
#include "app_cmd.h"
#include "app_compose.h"
#include "app_config.h"
#include "app_history.h"
#include "app_data.h"
#include "app_w1_slots.h"

/* Nanopb (ats cmd history bench driver) */
#include <pb_decode.h>
#include <pb_encode.h>
#include "src/app_config.pb.h"

/* Zephyr includes */
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

LOG_MODULE_REGISTER(app_ats, LOG_LEVEL_DBG);

#define SHELL_PFX                     "ats"
#define SENSOR_CHECK_POLL_INTERVAL_MS 300 /* Poll interval for sensor check in milliseconds */

static struct k_work_delayable g_led_cycle_work;
static volatile bool g_led_cycle_stop = false;
static volatile int g_led_cycle_remaining = 0;
static volatile int g_led_cycle_state = 0; /* 0=red, 1=yellow, 2=green, 3=off */

static void led_cycle_work_handler(struct k_work *work)
{
	if (g_led_cycle_stop || g_led_cycle_remaining <= 0) {
		/* Turn off all LEDs and stop */
		app_led_set(APP_LED_CHANNEL_R, 0);
		app_led_set(APP_LED_CHANNEL_Y, 0);
		app_led_set(APP_LED_CHANNEL_G, 0);
		g_led_cycle_remaining = 0;
		return;
	}

	switch (g_led_cycle_state) {
	case 0: /* Red on */
		app_led_set(APP_LED_CHANNEL_R, 1);
		app_led_set(APP_LED_CHANNEL_Y, 0);
		app_led_set(APP_LED_CHANNEL_G, 0);
		g_led_cycle_state = 1;
		k_work_schedule(&g_led_cycle_work, K_MSEC(1000));
		break;

	case 1: /* Yellow on */
		app_led_set(APP_LED_CHANNEL_R, 0);
		app_led_set(APP_LED_CHANNEL_Y, 1);
		app_led_set(APP_LED_CHANNEL_G, 0);
		g_led_cycle_state = 2;
		k_work_schedule(&g_led_cycle_work, K_MSEC(1000));
		break;

	case 2: /* Green on */
		app_led_set(APP_LED_CHANNEL_R, 0);
		app_led_set(APP_LED_CHANNEL_Y, 0);
		app_led_set(APP_LED_CHANNEL_G, 1);
		g_led_cycle_state = 3;
		k_work_schedule(&g_led_cycle_work, K_MSEC(1000));
		break;

	case 3: /* All off */
		app_led_set(APP_LED_CHANNEL_R, 0);
		app_led_set(APP_LED_CHANNEL_Y, 0);
		app_led_set(APP_LED_CHANNEL_G, 0);
		g_led_cycle_remaining--;
		g_led_cycle_state = 0;

		if (g_led_cycle_remaining > 0 && !g_led_cycle_stop) {
			k_work_schedule(&g_led_cycle_work, K_MSEC(1000));
		}
		break;
	}
}

static void cmd_cycle_led(const struct shell *shell, size_t argc, char **argv)
{
	int cycles = 1; /* Default to 1 cycle if no parameter */

	if (argc >= 2) {
		cycles = atoi(argv[1]);
	}

	if (cycles == 0) {
		/* Stop immediately */
		g_led_cycle_stop = true;
		g_led_cycle_remaining = 0;
		k_work_cancel_delayable(&g_led_cycle_work);
		app_led_set(APP_LED_CHANNEL_R, 0);
		app_led_set(APP_LED_CHANNEL_Y, 0);
		app_led_set(APP_LED_CHANNEL_G, 0);
		shell_print(shell, SHELL_PFX " LED cycle stopped");
		return;
	}

	if (cycles < 1 || cycles > 99) {
		shell_error(shell, "Invalid cycle count. Use 1-99 or 0 to stop.");
		return;
	}

	/* Start new cycle */
	g_led_cycle_stop = false;
	g_led_cycle_remaining = cycles;
	g_led_cycle_state = 0;
	shell_print(shell, SHELL_PFX " Starting %d LED cycle(s)", cycles);

	k_work_schedule(&g_led_cycle_work, K_NO_WAIT);
}

static void cmd_switch_led(const struct shell *shell, size_t argc, char **argv)
{
	enum app_led_channel channel;

	if (strcmp(argv[1], "red") == 0) {
		channel = APP_LED_CHANNEL_R;

	} else if (strcmp(argv[1], "green") == 0) {
		channel = APP_LED_CHANNEL_G;

	} else if (strcmp(argv[1], "yellow") == 0) {
		channel = APP_LED_CHANNEL_Y;

	} else {
		shell_error(shell, "invalid channel name");
		shell_help(shell);
		return;
	}

	if (strcmp(argv[2], "on") == 0) {
		app_led_set(channel, true);

	} else if (strcmp(argv[2], "off") == 0) {
		app_led_set(channel, false);

	} else {
		shell_error(shell, "invalid command");
		shell_help(shell);
	}
}

static int cmd_print_serial_numbers(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

#if defined(CONFIG_SHT4X) || defined(CONFIG_W1)
	int ret;
#endif /* defined(CONFIG_SHT4X) || defined(CONFIG_W1) */
#if defined(CONFIG_W1)
	int count;
#endif /* defined(CONFIG_W1) */

#if defined(CONFIG_SHT4X)
	/* SHT40 (onboard temperature/humidity sensor) */
	uint32_t sht40_serial;
	ret = app_sht4x_read_serial(&sht40_serial);
	if (ret) {
		shell_error(shell, "Failed to read SHT40 serial: %d", ret);
	} else {
		shell_print(shell, "SHT40 serial: %u", sht40_serial);
	}
#endif /* defined(CONFIG_SHT4X) */

#if defined(CONFIG_W1)
	/* DS18B20 sensors (T1, T2) */
	count = app_ds18b20_get_count();
	shell_print(shell, "DS18B20 count: %d", count);

	for (int i = 0; i < count; i++) {
		uint64_t serial_number;
		float temperature;

		ret = app_ds18b20_read(i, &serial_number, &temperature);
		if (ret) {
			shell_error(shell, "Failed to read DS18B20 sensor %d: %d", i, ret);
			continue;
		}

		shell_print(shell, "DS18B20[%d] serial: %llu", i, serial_number);
	}

#if defined(CONFIG_DS28E17)
	/* Machine Probe sensors (MP1, MP2) */
	count = app_machine_probe_get_count();
	shell_print(shell, "Machine Probe count: %d", count);

	for (int i = 0; i < count; i++) {
		uint64_t serial_number;
		float temperature;
		float humidity;

		ret = app_machine_probe_read_hygrometer(i, &serial_number, &temperature, &humidity);
		if (ret) {
			shell_error(shell, "Failed to read Machine Probe sensor %d: %d", i, ret);
			continue;
		}

		shell_print(shell, "Machine Probe[%d] serial: %llu", i, serial_number);

		/* Read SHT serial from machine probe */
		uint32_t sht_serial;
		ret = app_machine_probe_read_hygrometer_serial(i, &serial_number, &sht_serial);
		if (ret) {
			shell_error(shell, "Failed to read Machine Probe SHT serial %d: %d", i,
				    ret);
		} else {
			shell_print(shell, "Machine Probe[%d] SHT serial: %u", i, sht_serial);
		}
	}
#endif /* defined(CONFIG_DS28E17) */
#endif /* defined(CONFIG_W1) */

	return 0;
}

static int cmd_reset_sample(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	app_hall_reset_counts();
	app_input_reset_counts();

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);

	APP_SENSOR_MB_U(&g_app_sensor_data, PIR_COUNT) = 0;
	APP_SENSOR_MB_U(&g_app_sensor_data, HALL_LEFT_COUNT) = 0;
	APP_SENSOR_MB_U(&g_app_sensor_data, HALL_RIGHT_COUNT) = 0;
	APP_SENSOR_MB_U(&g_app_sensor_data, INPUT_A_COUNT) = 0;
	APP_SENSOR_MB_U(&g_app_sensor_data, INPUT_B_COUNT) = 0;

	k_mutex_unlock(&g_app_sensor_data_lock);

	shell_print(shell, SHELL_PFX " Sensor counters reset");

	return 0;
}

static void print_available_sensors(const struct shell *shell)
{
	shell_print(shell, "Available sensors:");
	shell_print(shell, "  ---Float sensors---:");
	shell_print(shell, "    voltage, temperature, humidity, illuminance, altitude, pressure");
	shell_print(shell, "    input-a-voltage, input-b-voltage");
	shell_print(shell, "    sN-{temperature,humidity,illuminance,magnetic-field} (N=1..4)");
	shell_print(shell, "  ---Integer sensors---:");
	shell_print(shell, "    orientation");
	shell_print(shell, "  ---Counter sensors---:");
	shell_print(shell, "    motion-count, hall-left-count, hall-right-count");
	shell_print(shell, "    input-a-count, input-b-count");
	shell_print(shell, "  ---Boolean sensors---:");
	shell_print(shell, "    sN-tilt-alert (N=1..4)");
	shell_print(shell, "    hall-left-is-active, hall-right-is-active");
	shell_print(shell, "    input-a-is-active, input-b-is-active");
}

/* Sensor-value kind for the generic `sensors check` resolver. */
enum sval_kind {
	SVAL_NONE = 0,
	SVAL_FLOAT,
	SVAL_UINT,
	SVAL_INT,
	SVAL_BOOL,
};

/* Resolve a sensor name to its current value from g_app_sensor_data and return
 * its kind (SVAL_NONE if unknown). Caller must hold g_app_sensor_data_lock.
 * Slot sensors are `sN-<quantity>` (N=1..4 -> w1[N-1]), single source of truth
 * for both the initial snapshot and the monitor loop. */
static enum sval_kind resolve_sensor(const char *name, float *f, uint32_t *u, int *iv, bool *bv)
{
	const struct app_sensor_data *d = &g_app_sensor_data;

	/* The tester-facing names and units are kept as they were before the
	 * channel model (#430): pressure stays kPa, orientation an int. */
	if (strcmp(name, "voltage") == 0) {
		*f = APP_SENSOR_MB_F(d, BATTERY_VOLTAGE);
		return SVAL_FLOAT;
	} else if (strcmp(name, "temperature") == 0) {
		*f = APP_SENSOR_MB_F(d, TEMPERATURE);
		return SVAL_FLOAT;
	} else if (strcmp(name, "humidity") == 0) {
		*f = APP_SENSOR_MB_F(d, HUMIDITY);
		return SVAL_FLOAT;
	} else if (strcmp(name, "illuminance") == 0) {
		*f = APP_SENSOR_MB_F(d, ILLUMINANCE);
		return SVAL_FLOAT;
	} else if (strcmp(name, "altitude") == 0) {
		*f = APP_SENSOR_MB_F(d, ALTITUDE);
		return SVAL_FLOAT;
	} else if (strcmp(name, "input-a-voltage") == 0) {
		*f = APP_SENSOR_MB_F(d, INPUT_A_VOLTAGE);
		return SVAL_FLOAT;
	} else if (strcmp(name, "input-b-voltage") == 0) {
		*f = APP_SENSOR_MB_F(d, INPUT_B_VOLTAGE);
		return SVAL_FLOAT;
	} else if (strcmp(name, "pressure") == 0) {
		*f = APP_SENSOR_MB_F(d, PRESSURE) / 10.0f; /* hPa -> kPa */
		return SVAL_FLOAT;
	} else if (strcmp(name, "orientation") == 0) {
		float o = APP_SENSOR_MB_F(d, ACCEL_ORIENTATION);

		*iv = isnan(o) ? INT_MAX : (int)o;
		return SVAL_INT;
	} else if (strcmp(name, "motion-count") == 0) {
		*u = APP_SENSOR_MB_U(d, PIR_COUNT);
		return SVAL_UINT;
	} else if (strcmp(name, "hall-left-count") == 0) {
		*u = APP_SENSOR_MB_U(d, HALL_LEFT_COUNT);
		return SVAL_UINT;
	} else if (strcmp(name, "hall-right-count") == 0) {
		*u = APP_SENSOR_MB_U(d, HALL_RIGHT_COUNT);
		return SVAL_UINT;
	} else if (strcmp(name, "input-a-count") == 0) {
		*u = APP_SENSOR_MB_U(d, INPUT_A_COUNT);
		return SVAL_UINT;
	} else if (strcmp(name, "input-b-count") == 0) {
		*u = APP_SENSOR_MB_U(d, INPUT_B_COUNT);
		return SVAL_UINT;
	} else if (strcmp(name, "hall-left-is-active") == 0) {
		*bv = APP_SENSOR_MB_F(d, HALL_LEFT_STATE) == 1.0f;
		return SVAL_BOOL;
	} else if (strcmp(name, "hall-right-is-active") == 0) {
		*bv = APP_SENSOR_MB_F(d, HALL_RIGHT_STATE) == 1.0f;
		return SVAL_BOOL;
	} else if (strcmp(name, "input-a-is-active") == 0) {
		*bv = APP_SENSOR_MB_F(d, INPUT_A_STATE) == 1.0f;
		return SVAL_BOOL;
	} else if (strcmp(name, "input-b-is-active") == 0) {
		*bv = APP_SENSOR_MB_F(d, INPUT_B_STATE) == 1.0f;
		return SVAL_BOOL;
	}

	/* Slot sensors: sN-<quantity>, N=1..4 -> w1[N-1]. */
	if (name[0] == 's' && name[1] >= '1' && name[1] <= '4' && name[2] == '-') {
		const struct app_sensor_w1 *s = &d->w1[name[1] - '1'];
		const char *q = name + 3;

		if (strcmp(q, "temperature") == 0) {
			*f = app_sensor_w1_f(s, APP_SENSOR_CH_MACHINE_PROBE_TEMPERATURE);
			return SVAL_FLOAT;
		} else if (strcmp(q, "humidity") == 0) {
			*f = app_sensor_w1_f(s, APP_SENSOR_CH_MACHINE_PROBE_HUMIDITY);
			return SVAL_FLOAT;
		} else if (strcmp(q, "illuminance") == 0) {
			*f = app_sensor_w1_f(s, APP_SENSOR_CH_MACHINE_PROBE_ILLUMINANCE);
			return SVAL_FLOAT;
		} else if (strcmp(q, "magnetic-field") == 0) {
			*f = app_sensor_w1_f(s, APP_SENSOR_CH_MACHINE_PROBE_MAGNETIC_FIELD);
			return SVAL_FLOAT;
		} else if (strcmp(q, "tilt-alert") == 0) {
			*bv = app_sensor_w1_f(s, APP_SENSOR_CH_MACHINE_PROBE_TILT) == 1.0f;
			return SVAL_BOOL;
		}
	}

	return SVAL_NONE;
}

static void cmd_check_sensor(const struct shell *shell, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(shell, "Usage: tester sensors check <sensor-name> [timeout-sec]");
		print_available_sensors(shell);
		return;
	}

	const char *sensor_name = argv[1];
	int timeout_sec = 10; /* Default timeout */

	if (argc >= 3) {
		timeout_sec = atoi(argv[2]);
		if (timeout_sec <= 0) {
			shell_error(shell, "Invalid timeout value");
			return;
		}
	}

	float pf = 0.0f, cf = 0.0f;
	uint32_t pu = 0, cu = 0;
	int pi = 0, ci = 0;
	bool pb = false, cb = false;

	/* Snapshot the initial value (and learn the sensor's kind). */
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	enum sval_kind kind = resolve_sensor(sensor_name, &pf, &pu, &pi, &pb);
	k_mutex_unlock(&g_app_sensor_data_lock);

	if (kind == SVAL_NONE) {
		shell_error(shell, "Unknown sensor: %s", sensor_name);
		print_available_sensors(shell);
		return;
	}

	shell_print(shell, SHELL_PFX " Monitoring '%s' for %d seconds...", sensor_name,
		    timeout_sec);

	int64_t start_time = k_uptime_get();
	int64_t timeout_ms = timeout_sec * 1000;

	while ((k_uptime_get() - start_time) < timeout_ms) {
		app_sensor_sample();

		k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
		resolve_sensor(sensor_name, &cf, &cu, &ci, &cb);
		k_mutex_unlock(&g_app_sensor_data_lock);

		switch (kind) {
		case SVAL_FLOAT:
			if (cf != pf) {
				shell_print(shell, SHELL_PFX " %s: %s%d.%02d", sensor_name,
					    APP_FP2(cf));
				pf = cf;
			}
			break;
		case SVAL_UINT:
			if (cu != pu) {
				shell_print(shell, SHELL_PFX " %s: %u", sensor_name, cu);
				pu = cu;
			}
			break;
		case SVAL_INT:
			if (ci != pi) {
				shell_print(shell, SHELL_PFX " %s: %d", sensor_name, ci);
				pi = ci;
			}
			break;
		case SVAL_BOOL:
			if (cb != pb) {
				shell_print(shell, SHELL_PFX " %s: %s", sensor_name,
					    cb ? "true" : "false");
				pb = cb;
			}
			break;
		default:
			break;
		}

		k_sleep(K_MSEC(SENSOR_CHECK_POLL_INTERVAL_MS));
	}

	shell_print(shell, SHELL_PFX " Monitoring timeout");
}

/* Print "label: value unit" or "label: nan" when the reading is NaN
 * (absent/unsupported sensor), so the output mirrors the on-wire telemetry. */
static void print_float(const struct shell *shell, const char *label, float v, const char *unit)
{
	if (isnan(v)) {
		shell_print(shell, "  %-16s nan", label);
	} else {
		shell_print(shell, "  %-16s %s%d.%02d %s", label, APP_FP2(v), unit);
	}
}

static int cmd_print_sample(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	app_sensor_sample();

	/* #340 L13: snapshot the whole struct under the lock so every field below
	 * reflects one consistent point in time, instead of reading the live,
	 * unlocked global across ~20 fields — unlike every other reader here
	 * (the sensor-watch loop, app_sensor_sample()'s own writers), which take
	 * g_app_sensor_data_lock. A concurrent sample on another thread mid-write
	 * could otherwise produce a torn read (mixed pre/post-sample values). */
	struct app_sensor_data snapshot;

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	snapshot = g_app_sensor_data;
	k_mutex_unlock(&g_app_sensor_data_lock);

	const struct app_sensor_data *d = &snapshot;

	/* On-device sensors + the device's own discrete inputs. */
	shell_print(shell, "== Device ==");
	print_float(shell, "voltage:", APP_SENSOR_MB_F(d, BATTERY_VOLTAGE), "V");
	print_float(shell, "temperature:", APP_SENSOR_MB_F(d, TEMPERATURE), "C");
	print_float(shell, "humidity:", APP_SENSOR_MB_F(d, HUMIDITY), "%");
	/* kPa, as the tester has always read it (the channel itself is hPa). */
	print_float(shell, "pressure:", APP_SENSOR_MB_F(d, PRESSURE) / 10.0f, "kPa");
	print_float(shell, "altitude:", APP_SENSOR_MB_F(d, ALTITUDE), "m");
	print_float(shell, "illuminance:", APP_SENSOR_MB_F(d, ILLUMINANCE), "lux");
	/* orientation + raw axes are meaningful only with the accelerometer enabled;
	 * read live (the onboard accel x/y/z are not cached in g_app_sensor_data). */
#if defined(CONFIG_LIS2DH)
	if (g_app_config.cap_accelerometer) {
		float ax = NAN, ay = NAN, az = NAN;
		float ori_f = APP_SENSOR_MB_F(d, ACCEL_ORIENTATION);
		int ori = isnan(ori_f) ? INT_MAX : (int)ori_f;
		(void)app_accel_read(&ax, &ay, &az, &ori);
		shell_print(shell, "  %-16s %d", "orientation:", ori);
		shell_print(shell, "  %-16s x=%s%d.%02d y=%s%d.%02d z=%s%d.%02d m/s^2",
			    "accel:", APP_FP2(ax), APP_FP2(ay), APP_FP2(az));
	} else
#endif /* defined(CONFIG_LIS2DH) */
	{
		shell_print(shell, "  %-16s nan", "orientation:");
		shell_print(shell, "  %-16s nan", "accel:");
	}
	shell_print(shell, "  %-16s %u", "motion-count:", APP_SENSOR_MB_U(d, PIR_COUNT));
	shell_print(shell, "  %-16s %u", "accel-motion:", APP_SENSOR_MB_U(d, ACCEL_COUNT));
	shell_print(shell, "  %-16s count=%u active=%s",
		    "hall-left:", APP_SENSOR_MB_U(d, HALL_LEFT_COUNT),
		    APP_SENSOR_MB_F(d, HALL_LEFT_STATE) == 1.0f ? "true" : "false");
	shell_print(shell, "  %-16s count=%u active=%s",
		    "hall-right:", APP_SENSOR_MB_U(d, HALL_RIGHT_COUNT),
		    APP_SENSOR_MB_F(d, HALL_RIGHT_STATE) == 1.0f ? "true" : "false");
	shell_print(shell, "  %-16s count=%u active=%s",
		    "input-a:", APP_SENSOR_MB_U(d, INPUT_A_COUNT),
		    APP_SENSOR_MB_F(d, INPUT_A_STATE) == 1.0f ? "true" : "false");
	shell_print(shell, "  %-16s count=%u active=%s",
		    "input-b:", APP_SENSOR_MB_U(d, INPUT_B_COUNT),
		    APP_SENSOR_MB_F(d, INPUT_B_STATE) == 1.0f ? "true" : "false");
	/* #396: input-referred (divider-corrected); nan unless the pin mode is
	 * analog (cap-gpio-input-a/-b, #498). */
	print_float(shell, "input-a-voltage:", APP_SENSOR_MB_F(d, INPUT_A_VOLTAGE), "V");
	print_float(shell, "input-b-voltage:", APP_SENSOR_MB_F(d, INPUT_B_VOLTAGE), "V");

#if defined(CONFIG_W1)
	/* 1-Wire ROM-bound slots s1..s4 — only the quantities the bound sensor
	 * actually provides are non-NaN (a thermometer shows temperature only; a
	 * machine probe shows the full cluster). */
	for (int i = 0; i < APP_W1_SLOT_COUNT; i++) {
		/* Expected type (#430): an absent / mismatched slot keeps its name. */
		enum app_w1_slot_type type =
			(enum app_w1_slot_type)app_w1_slot_get_expected_type(i);
		const struct app_sensor_w1 *s = &d->w1[i];

		if (type == APP_W1_SLOT_EMPTY) {
			shell_print(shell, "== s%d: empty ==", i + 1);
			continue;
		}
#define W1(NAME) app_sensor_w1_f(s, APP_SENSOR_CH_MACHINE_PROBE_##NAME)
		shell_print(shell, "== s%d: %s%s ==", i + 1, app_w1_slot_type_name(type),
			    s->present                                               ? ""
			    : app_w1_slot_get_state(i) == APP_W1_SLOT_STATE_MISMATCH ? " (MISMATCH)"
										     : " (absent)");
		print_float(shell, "temperature:", W1(TEMPERATURE), "C");
		print_float(shell, "temperature-aux:", W1(TEMPERATURE_AUX), "C");
		print_float(shell, "humidity:", W1(HUMIDITY), "%");
		print_float(shell, "illuminance:", W1(ILLUMINANCE), "lux");
		print_float(shell, "magnetic-field:", W1(MAGNETIC_FIELD), "mT");
		if (!isnan(W1(ACCEL_X)) || !isnan(W1(ACCEL_Y)) || !isnan(W1(ACCEL_Z))) {
			shell_print(shell, "  %-16s x=%s%d.%02d y=%s%d.%02d z=%s%d.%02d m/s^2",
				    "accel:", APP_FP2(W1(ACCEL_X)), APP_FP2(W1(ACCEL_Y)),
				    APP_FP2(W1(ACCEL_Z)));
		}
		shell_print(shell, "  %-16s %s",
			    "tilt-alert:", W1(TILT) == 1.0f ? "true" : "false");
#undef W1
	}
#endif /* defined(CONFIG_W1) */

	return 0;
}

#if defined(CONFIG_LORAWAN) || defined(CONFIG_RADIO_P2P)

#if defined(CONFIG_LORAWAN)
static const char *lrw_state_to_str(enum app_radio_state state)
{
	switch (state) {
	case APP_RADIO_STATE_IDLE:
		return "IDLE";
	case APP_RADIO_STATE_JOINING:
		return "JOINING";
	case APP_RADIO_STATE_HEALTHY:
		return "HEALTHY";
	case APP_RADIO_STATE_WARNING:
		return "WARNING";
	case APP_RADIO_STATE_RECONNECT:
		return "RECONNECT";
	case APP_RADIO_STATE_DISABLED:
		return "DISABLED";
	default:
		return "UNKNOWN";
	}
}
#endif /* defined(CONFIG_LORAWAN) */

#if defined(CONFIG_RADIO_P2P)
static const char *p2p_state_to_str(enum p2p_link_state state)
{
	switch (state) {
	case P2P_LINK_UNPAIRED:
		return "UNPAIRED";
	case P2P_LINK_JOINING:
		return "JOINING";
	case P2P_LINK_PAIRED:
		return "PAIRED";
	default:
		return "UNKNOWN";
	}
}
#endif /* defined(CONFIG_RADIO_P2P) */

/* Universal across whichever stack radio_mode selected at boot (app_radio
 * facade, #118) -- the one status command a tester runs regardless of
 * build/config. LoRaWAN exposes rich link diagnostics (devaddr/fcnt/rssi/
 * margin/...); P2P its TOWER session, the gateway's RSSI of the last ACKed
 * uplink and the last LinkCheckAns (doc/p2p.md). */
static int cmd_radio_status(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

#if defined(CONFIG_RADIO_P2P)
	if (app_radio_get_kind() == APP_RADIO_P2P) {
		struct app_radio_p2p_info info;

		app_radio_p2p_get_info(&info);

		shell_print(shell, "kind: P2P");
		shell_print(shell, "state: %s", p2p_state_to_str(info.link_state));
		shell_print(shell, "app_key: %s",
			    info.app_key_set ? "set" : "MISSING (radio refused to start)");
		shell_print(shell, "addr: %08x", info.addr);
		shell_print(shell, "net_id: %08x", info.net_id);
		shell_print(shell, "rx_delay: %u s", info.rx_delay_s);
		shell_print(shell, "sf: %u (config %d)", info.sf,
			    g_app_config.p2p_spreading_factor);
		shell_print(shell, "tx power: %d dBm (%s)", info.tx_power_dbm,
			    info.tx_power_assigned ? "assigned" : "config");
		shell_print(shell, "fcnt: %u", info.fcnt);
		shell_print(shell, "dev_nonce: %u", info.dev_nonce);
		shell_print(shell, "gw_last: %u", info.gw_last);
		shell_print(shell, "ack retry pending: %u", info.ack_retry_pending);
		if (info.last_ack_valid) {
			shell_print(shell, "last ack rssi (gateway): %d dBm", info.last_ack_rssi);
		} else {
			shell_print(shell, "last ack rssi (gateway): n/a");
		}
		if (info.lc_valid) {
			shell_print(shell,
				    "link check: rssi %d dBm, snr %d dB, margin %d dB, gw %u",
				    info.lc_rssi, info.lc_snr, info.lc_margin, info.lc_gw_count);
		} else {
			shell_print(shell, "link check: n/a");
		}
		if (info.home_gw_valid) {
			shell_print(shell, "home gateway: %08x (flags 0x%02x)", info.home_gw_addr,
				    info.home_gw_flags);
		} else {
			shell_print(shell, "home gateway: n/a");
		}
		shell_print(shell, "max payload: %u B", app_radio_get_max_payload());
		return 0;
	}
#endif /* defined(CONFIG_RADIO_P2P) */
#if defined(CONFIG_LORAWAN)
	struct app_radio_lrw_info info;
	int ret = app_radio_lrw_get_info(&info);

	if (ret) {
		shell_error(shell, "Failed to get LRW info: %d", ret);
		return ret;
	}

	shell_print(shell, "kind: LoRaWAN");
	shell_print(shell, "state: %s", lrw_state_to_str(info.state));
	shell_print(shell, "devaddr: %08x", info.dev_addr);
	shell_print(shell, "fcnt up: %u", info.fcnt_up);
	shell_print(shell, "datarate: DR%d", info.datarate);
	shell_print(shell, "tx power: %d (0 = max)", info.tx_power);
	shell_print(shell, "rssi: %d dBm", info.rssi);
	shell_print(shell, "snr: %d dB", info.snr);
	shell_print(shell, "margin: %u dB", info.margin);
	shell_print(shell, "gateways: %u", info.gw_count);
	shell_print(shell, "messages: %d", info.message_count);
	shell_print(shell, "healthy->warning: %d/%d", info.consecutive_lc_fail,
		    info.thresh_warning);
	shell_print(shell, "warning->reconnect: %d/%d", info.warning_lc_fail_total,
		    info.thresh_reconnect);

	return 0;
#else
	return -ENODEV;
#endif /* defined(CONFIG_LORAWAN) */
}

#if defined(CONFIG_LORAWAN)
static int cmd_lrw_check(const struct shell *shell, size_t argc, char **argv)
{
	app_radio_force_link_check();
	app_report_trigger();
	shell_print(shell, "Sending data with link check request");
	return 0;
}

static int cmd_lrw_reset(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int ret = app_radio_lrw_reset_nvm();
	if (ret) {
		shell_warn(shell, "NVM clear reported errors: %d", ret);
	}
	shell_print(shell, "LoRaWAN frame counters + DevNonce reset; rebooting...");
	/* N-2: LoRaWAN NVM is frozen here, the counters persist */
	app_data_flush();
	k_sleep(K_MSEC(200)); /* let the shell flush */
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

/* app_compose.c documents app_compose_ex()/app_compose_reset() as running
 * "solely on m_work_q" (owned by app_radio_lrw.c) and mutating static state
 * (m_active/m_pending/m_snapshot/a static frame buffer) with no lock on that
 * assumption. Calling app_compose_ex() directly from the shell thread below
 * would race the real telemetry TX path, which composes on m_work_q too. So
 * each frame is composed as a work item on m_work_q (via
 * app_radio_lrw_run_on_work_q()); the shell thread blocks on it (k_work_flush),
 * prints that one frame, and loops for the next — mirroring the original
 * per-frame streaming print, one m_work_q round-trip per frame instead of
 * buffering the whole multi-frame report (which a full report can run to
 * several KB of static RAM the debug build cannot spare). */
struct compose_result {
	uint8_t budget;
	uint8_t buf[243];
	size_t len;
	bool more;
	int ret; /* app_compose_ex() error, 0 on success */
};

static struct compose_result m_compose_result;
static struct k_work m_compose_work;

/* Runs on m_work_q — must not touch the shell pointer (not the caller's
 * thread by the time this executes). Composes exactly one frame per call;
 * app_compose_ex()'s own static state tracks progress across calls. */
static void compose_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	struct compose_result *res = &m_compose_result;

	res->ret = app_compose_ex(res->buf, sizeof(res->buf), &res->len, &res->more, res->budget);
}

/* Build the telemetry uplink WITHOUT sending it and dump the raw fPort-2 bytes
 * (decodable with decoder.js) — lets the tester verify exactly what would go on the
 * wire. Samples first so the payload reflects the current sensors. Optional
 * budget arg picks the data-rate payload size (default 51 = EU868 DR0); needed
 * because the live budget is 0 before a join. */
static int cmd_lrw_compose(const struct shell *shell, size_t argc, char **argv)
{
	uint8_t budget = 51;

	if (argc >= 2) {
		int b = atoi(argv[1]);
		if (b < 1 || b > 242) {
			shell_error(shell, "budget must be 1..242 B");
			return -EINVAL;
		}
		budget = (uint8_t)b;
	}

	app_sensor_sample();

	struct compose_result *res = &m_compose_result;
	bool more = true;
	int frame = 0;

	shell_print(shell, "Telemetry uplink (fPort 2, budget %u B):", budget);
	while (more) {
		res->budget = budget;

		int sret = app_radio_lrw_run_on_work_q(&m_compose_work);
		if (sret < 0) {
			shell_error(shell, "compose submit failed: %d", sret);
			return sret;
		}

		struct k_work_sync sync;
		k_work_flush(&m_compose_work, &sync);

		if (res->ret) {
			shell_error(shell, "compose failed: %d", res->ret);
			return res->ret;
		}
		if (res->len == 0) {
			shell_print(shell, "  (nothing to report)");
			break;
		}
		shell_fprintf(shell, SHELL_NORMAL, "  frame %d (%zu B): ", frame++, res->len);
		for (size_t i = 0; i < res->len; i++) {
			shell_fprintf(shell, SHELL_NORMAL, "%02x", res->buf[i]);
		}
		shell_fprintf(shell, SHELL_NORMAL, "\n");
		more = res->more;
	}
	return 0;
}

/* Debug: drive the state machine by injecting a synthetic link-check outcome,
 * so HEALTHY->WARNING->RECONNECT->rejoin (and the late-LC-in-RECONNECT guard)
 * can be exercised on the bench without a real RF outage. */
static int cmd_lrw_lc(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	bool ok;

	if (strcmp(argv[1], "ok") == 0) {
		ok = true;
	} else if (strcmp(argv[1], "fail") == 0) {
		ok = false;
	} else {
		shell_error(shell, "usage: radio lc ok|fail");
		return -EINVAL;
	}

	app_radio_lrw_debug_inject_lc(ok);
	shell_print(shell, "Injected link-check %s (see 'ats radio status')", argv[1]);
	return 0;
}
#endif /* defined(CONFIG_LORAWAN) */

#if defined(CONFIG_RADIO_P2P)
/* Bench two-STICKER rig (doc/p2p.md §14): drives the reference receiver on a
 * second STICKER without a real gateway/central. Not registered when P2P
 * transport is compiled out (flash-tight debug builds, doc/p2p.md §11). */
static int cmd_p2p_listen(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	bool enable;

	if (strcmp(argv[1], "on") == 0) {
		enable = true;
	} else if (strcmp(argv[1], "off") == 0) {
		enable = false;
	} else {
		shell_error(shell, "usage: radio listen on|off");
		return -EINVAL;
	}

	int ret = app_radio_p2p_listen(enable);
	if (ret) {
		shell_error(shell, "listen %s failed: %d", enable ? "on" : "off", ret);
		return ret;
	}
	shell_print(shell, "P2P listen %s", enable ? "ON" : "OFF");
	return 0;
}

/* Clears the persisted pairing and reboots -- the P2P analogue of
 * cmd_lrw_reset(), named to match P2P's own join/JoinRequest/JoinAccept
 * vocabulary rather than "pairing". The reset tiers that drop the network
 * session clear it too (factory_reset, vendor_reset, lrw_reset: all go through
 * app_radio_reset_link()); device_reset keeps it, as it keeps the LoRaWAN
 * session. For a LIVE re-join that doesn't need a reboot, see the top-level
 * `join` command (app_radio_rejoin()) instead. */
static int cmd_radio_unjoin(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int ret = app_radio_p2p_unjoin();

	if (ret) {
		shell_warn(shell, "Unjoin reported errors: %d", ret);
	}
	shell_print(shell, "P2P pairing cleared; rebooting...");
	app_history_flush();
	app_data_flush();
	k_sleep(K_MSEC(200)); /* let the shell flush */
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

/* Debug: exercise the confirmed-uplink repetition and retry path (doc/p2p.md)
 * without a real RF outage, same idea as `ats radio lc` for the LoRaWAN
 * link-check FSM. */
static int cmd_radio_ack_drop(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	int n = atoi(argv[1]);

	if (n < 0) {
		shell_error(shell, "count must be >= 0");
		return -EINVAL;
	}

	app_radio_p2p_debug_drop_acks((uint32_t)n);
	shell_print(shell, "Next %d confirmed-uplink ACK(s) will appear dropped", n);
	return 0;
}

/* Build (frame + encrypt) telemetry frames WITHOUT transmitting or advancing
 * the frame counter -- lets a bench tech inspect the exact bytes that would
 * go on air. The P2P counterpart of cmd_lrw_compose(); dispatched from the
 * same universal `compose` entry as cmd_radio_compose() below. */
static int cmd_p2p_compose(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	app_sensor_sample();

	bool more = true;
	int frame = 0;

	shell_print(shell, "P2P TELEMETRY frame preview:");
	while (more) {
		uint8_t buf[P2P_FRAME_MAX];
		size_t len = 0;

		int ret = app_radio_p2p_debug_compose(buf, sizeof(buf), &len, &more);

		if (ret == -ENOTCONN) {
			shell_error(shell, "not paired yet");
			return ret;
		}
		if (ret) {
			shell_error(shell, "compose failed: %d", ret);
			return ret;
		}
		if (len == 0) {
			shell_print(shell, "  (nothing to report)");
			break;
		}
		shell_fprintf(shell, SHELL_NORMAL, "  frame %d (%zu B): ", frame++, len);
		for (size_t i = 0; i < len; i++) {
			shell_fprintf(shell, SHELL_NORMAL, "%02x", buf[i]);
		}
		shell_fprintf(shell, SHELL_NORMAL, "\n");
	}
	return 0;
}
#endif /* defined(CONFIG_RADIO_P2P) */

/* Debug: telemetry never reaches the air while the radio work queue drains,
 * to exercise the M-2 stale-uplink rejoin (needs CONFIG_WATCHDOG). */
static int cmd_radio_tx_mute(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	bool on = strcmp(argv[1], "on") == 0;

	if (!on && strcmp(argv[1], "off") != 0) {
		shell_error(shell, "Usage: tx_mute on|off");
		return -EINVAL;
	}

	app_radio_debug_tx_mute(on);
	shell_print(shell, "Telemetry TX %s", on ? "muted" : "unmuted");
	return 0;
}

static int cmd_radio_bulk_cap(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	uint32_t ms = (uint32_t)strtoul(argv[1], NULL, 10);

	app_radio_debug_bulk_cap(ms);
	shell_print(shell, "Bulk cap %u ms/h (0 = computed)", ms);
	return 0;
}

/* Universal `compose`, same dispatch idiom as cmd_radio_status(): a name
 * collision would otherwise be unavoidable on a dual-stack build, since both
 * cmd_lrw_compose() and cmd_p2p_compose() would need to register under the
 * same `ats radio compose` slot. */
static int cmd_radio_compose(const struct shell *shell, size_t argc, char **argv)
{
#if defined(CONFIG_RADIO_P2P)
	if (app_radio_get_kind() == APP_RADIO_P2P) {
		return cmd_p2p_compose(shell, argc, argv);
	}
#endif /* defined(CONFIG_RADIO_P2P) */
#if defined(CONFIG_LORAWAN)
	return cmd_lrw_compose(shell, argc, argv);
#else
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_error(shell, "no radio stack compiled in");
	return -ENODEV;
#endif /* defined(CONFIG_LORAWAN) */
}

/* Single ATS entry point for both radio stacks (#118): `ats radio status`
 * and `ats radio compose` work no matter which one radio_mode picked at
 * boot; the rest are necessarily stack-specific (LoRaWAN link-check/NVM
 * reset vs. P2P's pairing/retry/timing bench helpers) and only compiled in
 * for the stack that provides them. */
SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_radio,
	SHELL_CMD_ARG(status, NULL, "Print radio status (LoRaWAN or P2P).", cmd_radio_status, 1, 0),
	SHELL_CMD_ARG(compose, NULL,
		      "Build a telemetry frame without sending; dump hex. "
		      "Usage: compose [budget] (budget: LoRaWAN only)",
		      cmd_radio_compose, 1, 1),
	SHELL_CMD_ARG(
		bulk_cap, NULL,
		"Debug: fixed cap of bulk air per hour (#569). Usage: bulk_cap <ms> (0 = off)",
		cmd_radio_bulk_cap, 2, 0),
	SHELL_CMD_ARG(tx_mute, NULL,
		      "Debug: telemetry fails before the air (M-2 test). Usage: tx_mute on|off",
		      cmd_radio_tx_mute, 2, 0),
#if defined(CONFIG_LORAWAN)
	SHELL_CMD_ARG(check, NULL, "Send data with link check.", cmd_lrw_check, 1, 0),
	SHELL_CMD_ARG(lc, NULL, "Debug: inject link-check result. Usage: lc ok|fail", cmd_lrw_lc, 2,
		      0),
	SHELL_CMD_ARG(reset, NULL, "Reset LoRaWAN frame counters + DevNonce (reboots).",
		      cmd_lrw_reset, 1, 0),
#endif /* defined(CONFIG_LORAWAN) */
#if defined(CONFIG_RADIO_P2P)
	SHELL_CMD_ARG(listen, NULL,
		      "Toggle continuous-RX reference receiver (bench two-STICKER rig, "
		      "doc/p2p.md §14). Usage: listen on|off",
		      cmd_p2p_listen, 2, 0),
	SHELL_CMD_ARG(unjoin, NULL,
		      "Clear P2P pairing state (reboots); factory_reset clears it too.",
		      cmd_radio_unjoin, 1, 0),
	SHELL_CMD_ARG(ack_drop, NULL,
		      "Debug: force the next N confirmed-uplink ACKs to appear dropped. "
		      "Usage: ack_drop <count>",
		      cmd_radio_ack_drop, 2, 0),
#endif /* defined(CONFIG_RADIO_P2P) */
	SHELL_SUBCMD_SET_END);

#endif /* defined(CONFIG_LORAWAN) || defined(CONFIG_RADIO_P2P) */

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_sensors,
	SHELL_CMD_ARG(sample, NULL, "Print all sensor values.", cmd_print_sample, 1, 0),
	SHELL_CMD_ARG(reset, NULL, "Reset sensor counters.", cmd_reset_sample, 1, 0),
	SHELL_CMD_ARG(serial, NULL, "Print sensor serial numbers.", cmd_print_serial_numbers, 1, 0),
	SHELL_CMD_ARG(check, NULL, "Monitor sensor for changes. Usage: check <sensor> [timeout]",
		      cmd_check_sensor, 2, 1),
	SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_led,
	SHELL_CMD_ARG(
		cycle, NULL,
		"Cycle LED (R/Y/G/off). Usage: cycle [count] (default=1, 0=stop, 1-99=cycles)",
		cmd_cycle_led, 1, 1),
	SHELL_CMD_ARG(switch, NULL, "Switch LED channel (format red|yellow|green on|off).",
		      cmd_switch_led, 3, 0),
	SHELL_SUBCMD_SET_END);

#ifdef CONFIG_APP_CMD_DEBUG_SHELL
static int cmd_cmd_inject(const struct shell *sh, enum app_cmd_transport transport, const char *hex)
{
	size_t hex_len = strlen(hex);

	if (hex_len == 0 || (hex_len % 2) != 0) {
		shell_error(sh, "Hex length must be non-zero and even");
		return -EINVAL;
	}

	static uint8_t in[64];
	if (hex_len / 2 > sizeof(in)) {
		shell_error(sh, "Hex too long: %zu B (max %zu)", hex_len / 2, sizeof(in));
		return -EMSGSIZE;
	}

	size_t in_len = hex2bin(hex, hex_len, in, sizeof(in));
	if (in_len == 0) {
		shell_error(sh, "Failed to parse hex");
		return -EINVAL;
	}

	/* #494 HIL: sized like the NFC mailbox reply (256 B frame minus the channel
	 * byte), so NFC-sized answers (get_config pages, get_info) can be injected
	 * too; 64 B failed them with "response too large". */
	static uint8_t out[255];
	size_t out_len = 0;
	enum app_cmd_action action = APP_CMD_ACTION_NONE;
	int ret = app_cmd_handle(transport, in, in_len, out, sizeof(out), &out_len, &action);
	if (ret) {
		shell_error(sh, "app_cmd_handle failed: %d", ret);
		return ret;
	}

	LOG_HEXDUMP_INF(out, out_len, "Response:");

	/* Mirror the response to the shell terminal as one hex line. The log channel
	 * can drop the INF hexdump under debug-level noise, so this is the reliable
	 * way to capture the Response for an over-the-wire round-trip check. */
	static char resp_hex[2 * sizeof(out) + 1]; /* static: 511 B off the shell stack */
	bin2hex(out, out_len, resp_hex, sizeof(resp_hex));
	shell_print(sh, "RESP %s", resp_hex);

	/* Don't reboot the bench from a shell inject — just report what an LRW
	 * downlink would trigger. Use `settings save` / `settings reset` to apply. */
	if (action != APP_CMD_ACTION_NONE) {
		shell_print(sh, "deferred action %d (not executed from shell inject)", (int)action);
	}

#if defined(CONFIG_LORAWAN)
	if (transport == APP_CMD_TRANSPORT_LRW && out_len > 0) {
		ret = app_radio_queue_response(85, out, out_len);
		if (ret) {
			shell_warn(sh, "queue_response failed: %d", ret);
		}
	}
#endif

	return 0;
}

static int cmd_cmd_lrw(const struct shell *sh, size_t argc, char **argv)
{
	return cmd_cmd_inject(sh, APP_CMD_TRANSPORT_LRW, argv[1]);
}

static int cmd_cmd_nfc(const struct shell *sh, size_t argc, char **argv)
{
	return cmd_cmd_inject(sh, APP_CMD_TRANSPORT_NFC, argv[1]);
}

/* #316: inject a plaintext Command over the vendor transport — the bench
 * equivalent of NFC mailbox channel 0x02 after the vendor_token decrypt. Reaches
 * vendor_reset and the writable:[vendor] fields; the deferred action is only
 * reported, not executed (#485 D4). */
static int cmd_cmd_vnd(const struct shell *sh, size_t argc, char **argv)
{
	return cmd_cmd_inject(sh, APP_CMD_TRANSPORT_VENDOR, argv[1]);
}

/* #415: inject a raw (unencrypted) Command over the plain_text transport — the
 * bench equivalent of the NFC mailbox channel 0x03. Only allow-listed commands
 * answer (get_claim_info); anything else returns NOT_READY "transport not
 * allowed". */
static int cmd_cmd_plain(const struct shell *sh, size_t argc, char **argv)
{
	return cmd_cmd_inject(sh, APP_CMD_TRANSPORT_PLAIN_TEXT, argv[1]);
}

/* Bench driver for the NFC paged history read (#260): drives the same
 * client-side loop the Manager-App runs — build a req_history_page Command,
 * feed it through app_cmd_handle(NFC), decode the HistoryFrame, advance the
 * cursor by next_ord, repeat until has_more=false. Exercises reassembly order,
 * empty-window termination and the response fitting the NFC buffer, all without
 * a phone. Usage: history [<from_unix> [<to_unix>]] (default whole buffer). */
static int cmd_cmd_history(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t from = (argc > 1) ? (uint32_t)strtoul(argv[1], NULL, 0) : 0;
	uint32_t to = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 0) : UINT32_MAX;

	uint32_t cursor = 0;
	uint32_t total_bytes = 0;
	uint32_t prev_cursor = UINT32_MAX;
	int page = 0;
	const int max_pages = 512; /* safety bound against a wedge/infinite loop */

	shell_print(sh, "NFC history read [from=%u to=%u], stored=%zu records", from, to,
		    app_history_count());

	/* Static, not on-stack: a Command + Response are ~1.2 KB together and the
	 * shell_rtt thread stack is small (app_cmd_handle also holds its own pair
	 * internally). The shell is serial, so reusing them across iterations is safe;
	 * memset re-zeroes each pass (== Command_init_zero / Response_init_zero). */
	static Command cmd;
	static Response resp;

	for (; page < max_pages; page++) {
		memset(&cmd, 0, sizeof(cmd));
		cmd.seq = (uint32_t)page;
		cmd.which_body = Command_req_history_page_tag;
		Command_ReqHistoryPage *rq = &cmd.body.req_history_page;
		if (from != 0) {
			rq->has_from_unix = true;
			rq->from_unix = from;
		}
		if (to != UINT32_MAX) {
			rq->has_to_unix = true;
			rq->to_unix = to;
		}
		rq->has_start_ord = true;
		rq->start_ord = cursor;

		static uint8_t in[32];
		pb_ostream_t os = pb_ostream_from_buffer(in, sizeof(in));
		if (!pb_encode(&os, Command_fields, &cmd)) {
			shell_error(sh, "encode Command: %s", PB_GET_ERROR(&os));
			return -EINVAL;
		}

		/* Holds one encoded HistoryFrame; on the air an NFC page is capped to
		 * one 256 B mailbox frame (DUMP_PAGE_BUDGET_NFC), this is shell slack. */
		static uint8_t out[512];
		size_t out_len = 0;
		enum app_cmd_action action = APP_CMD_ACTION_NONE;
		int ret = app_cmd_handle(APP_CMD_TRANSPORT_NFC, in, os.bytes_written, out,
					 sizeof(out), &out_len, &action);
		if (ret) {
			shell_error(sh, "app_cmd_handle: %d", ret);
			return ret;
		}

		/* Strip the 1-byte APP_PROTO_VERSION prefix, then decode the Response. */
		if (out_len < 1) {
			shell_error(sh, "empty response");
			return -EIO;
		}
		memset(&resp, 0, sizeof(resp));
		pb_istream_t is = pb_istream_from_buffer(out + 1, out_len - 1);
		if (!pb_decode(&is, Response_fields, &resp)) {
			shell_error(sh, "decode Response: %s", PB_GET_ERROR(&is));
			return -EIO;
		}

		if (resp.which_body == Response_error_tag) {
			shell_error(sh, "page %d: Error code %d", page, (int)resp.body.error.code);
			return -EIO;
		}
		if (resp.which_body != Response_history_frame_tag) {
			shell_error(sh, "page %d: unexpected body tag %d", page,
				    (int)resp.which_body);
			return -EIO;
		}

		const Response_HistoryFrame *hf = &resp.body.history_frame;
		shell_print(sh,
			    "  page %d: %u B samples, t0=%u present=0x%x interval=%u synced=%d "
			    "next_ord=%u has_more=%d (resp %zu B)",
			    page, (unsigned)hf->samples.size, hf->t0_unix, hf->present,
			    hf->interval_s, hf->time_synced, hf->next_ord, hf->has_more, out_len);
		total_bytes += hf->samples.size;

		if (!hf->has_more) {
			shell_print(sh, "done: %d page(s), %u sample byte(s)", page + 1,
				    total_bytes);
			return 0;
		}
		/* Guard against a non-advancing cursor that would loop forever. */
		if (hf->next_ord == prev_cursor || hf->next_ord == cursor) {
			shell_error(sh, "cursor did not advance (%u); aborting", hf->next_ord);
			return -EIO;
		}
		prev_cursor = cursor;
		cursor = hf->next_ord;
	}

	shell_warn(sh, "stopped at page cap (%d) — has_more never cleared", max_pages);
	return -EAGAIN;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_cmd,
	SHELL_CMD_ARG(lrw, NULL, "Inject over LoRaWAN transport. Usage: lrw <hex>", cmd_cmd_lrw, 2,
		      0),
	SHELL_CMD_ARG(nfc, NULL, "Inject over NFC transport. Usage: nfc <hex>", cmd_cmd_nfc, 2, 0),
	SHELL_CMD_ARG(vnd, NULL,
		      "Inject over the vendor transport (#316, NFC channel 0x02 "
		      "after decrypt). Usage: vnd <hex>",
		      cmd_cmd_vnd, 2, 0),
	SHELL_CMD_ARG(plain, NULL,
		      "Inject a raw Command over the unauthenticated plain_text transport "
		      "(#415). Usage: plain <hex>",
		      cmd_cmd_plain, 2, 0),
	SHELL_CMD_ARG(history, NULL,
		      "Drive the NFC paged history read (#260). Usage: history [<from> [<to>]]",
		      cmd_cmd_history, 1, 2),
	SHELL_SUBCMD_SET_END);

/* On-target self-test for app_ccm over the STM32WL HW AES peripheral (#261). Runs
 * the published nfc_crypto golden vectors through the real hardware and checks the
 * output is byte-identical to the RFC 3610 / mbedTLS reference — this is the bench
 * check the HW register byte-order (KEYR big-endian, DINR/DOUTR little-endian +
 * DATATYPE byte-swap) is correct on silicon, which native_sim cannot exercise. The
 * key here is the PUBLISHED TEST key (00..0f), never a device secret. */
static int cmd_ccm_selftest(const struct shell *sh, size_t argc, char **argv)
{
	static const uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
					0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
	static const uint8_t hdr[8] = {0, 0, 0, 0, 0, 0, 0, 1}; /* serial 0, counter 1 */
	const struct {
		const char *name;
		uint8_t dir;
		uint8_t pt[8];
		size_t pt_len;
		const char *want_ct_tag; /* golden ciphertext||tag16, hex */
	} vec[] = {
		{"request",
		 0x00,
		 {0x01, 0x08, 0x01, 0x22, 0x0a},
		 5,
		 "9e91d455b31b7eb34212a122abc064170eed1ed238"},
		{"response",
		 0x01,
		 {0x01, 0x08, 0x01, 0x12, 0x00},
		 5,
		 "d67a6dd3cce76a8bae20443086737ea584e195dfa0"},
	};
	int fails = 0;

	for (size_t i = 0; i < ARRAY_SIZE(vec); i++) {
		uint8_t nonce[9], ct[16], tag[16], got[64], rt[16];
		char got_hex[2 * 64 + 1];

		memcpy(nonce, hdr, 8);
		nonce[8] = vec[i].dir;

		int ret = app_ccm_encrypt_and_tag(key, nonce, 9, hdr, 8, vec[i].pt, vec[i].pt_len,
						  ct, tag, 16);
		if (ret) {
			shell_error(sh, "%s: encrypt failed %d", vec[i].name, ret);
			fails++;
			continue;
		}

		memcpy(got, ct, vec[i].pt_len);
		memcpy(&got[vec[i].pt_len], tag, 16);
		bin2hex(got, vec[i].pt_len + 16, got_hex, sizeof(got_hex));

		bool enc_ok = strcmp(got_hex, vec[i].want_ct_tag) == 0;

		/* Round-trip: HW AES must also decrypt+authenticate its own output. */
		ret = app_ccm_auth_decrypt(key, nonce, 9, hdr, 8, ct, vec[i].pt_len, tag, 16, rt);
		bool dec_ok = ret == 0 && memcmp(rt, vec[i].pt, vec[i].pt_len) == 0;

		shell_print(sh, "%-8s encrypt %s  roundtrip %s  got %s", vec[i].name,
			    enc_ok ? "PASS" : "FAIL", dec_ok ? "PASS" : "FAIL", got_hex);
		if (!enc_ok || !dec_ok) {
			fails++;
		}
	}

	shell_print(sh, "ccm selftest: %s (%d failure(s))", fails == 0 ? "PASS" : "FAIL", fails);
	return fails == 0 ? 0 : -EIO;
}

/* Debug control surface for the HW variant with a CMI-9605IC-0380T buzzer wired
 * directly across the former PIR pins (app_buzzer.c, #338). Only meaningful with
 * cap-gpio-mode buzzer — otherwise app_buzzer_init() was never called (PIR or
 * the inputs own the pins, or nothing does) and driving the GPIOs here would
 * race whatever else configured them. */
#if defined(CONFIG_APP_BUZZER)
static int cmd_buzzer_off(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (!app_sensor_gpio_buzzer()) {
		shell_error(sh, "cap-gpio-mode is not buzzer");
		return -ENODEV;
	}

	/* Same as the remote kind-0 stop: silences immediately (even mid-beep/
	 * -melody), drops a queued request, and cancels a pending repeat cycle. */
	int ret = app_buzzer_play(APP_BUZZER_KIND_STOP);
	if (ret) {
		shell_error(sh, "app_buzzer_play(stop) failed: %d", ret);
		return ret;
	}

	return 0;
}

static int cmd_buzzer_beep(const struct shell *sh, size_t argc, char **argv)
{
	if (!app_sensor_gpio_buzzer()) {
		shell_error(sh, "cap-gpio-mode is not buzzer");
		return -ENODEV;
	}

	unsigned long ms = strtoul(argv[1], NULL, 0);
	if (ms == 0 || ms > 5000) {
		shell_error(sh, "duration must be 1-5000 ms");
		return -EINVAL;
	}

	int ret = app_buzzer_on((uint32_t)ms);
	if (ret) {
		shell_error(sh, "app_buzzer_on failed: %d", ret);
		return ret;
	}

	return 0;
}

static int cmd_buzzer_play(const struct shell *sh, size_t argc, char **argv)
{
	if (!app_sensor_gpio_buzzer()) {
		shell_error(sh, "cap-gpio-mode is not buzzer");
		return -ENODEV;
	}

	uint32_t kind;

	if (strcmp(argv[1], "info") == 0) {
		kind = APP_BUZZER_KIND_INFO;
	} else if (strcmp(argv[1], "warning") == 0) {
		kind = APP_BUZZER_KIND_WARNING;
	} else if (strcmp(argv[1], "alarm") == 0) {
		kind = APP_BUZZER_KIND_ALARM;
	} else {
		shell_error(sh, "unknown melody: %s (expected info|warning|alarm)", argv[1]);
		return -EINVAL;
	}

	unsigned long repeat_s = 0;
	if (argc >= 3) {
		repeat_s = strtoul(argv[2], NULL, 0);
		if (repeat_s > 999) {
			shell_error(sh, "repeat_s must be 0-999");
			return -EINVAL;
		}
	}

	int ret = app_buzzer_play_repeating(kind, (uint16_t)repeat_s);
	if (ret) {
		shell_error(sh, "app_buzzer_play_repeating(%s) failed: %d", argv[1], ret);
		return ret;
	}

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_buzzer,
	SHELL_CMD_ARG(off, NULL, "Stop the buzzer immediately (even mid-beep/-melody).",
		      cmd_buzzer_off, 1, 0),
	SHELL_CMD_ARG(beep, NULL, "Pulse the buzzer. Usage: beep <ms> (1-5000)", cmd_buzzer_beep, 2,
		      0),
	SHELL_CMD_ARG(play, NULL,
		      "Play a fixed melody. Usage: play <info|warning|alarm> [repeat_s 0-999]",
		      cmd_buzzer_play, 2, 1),
	SHELL_SUBCMD_SET_END);
#endif /* defined(CONFIG_APP_BUZZER) */
#endif /* CONFIG_APP_CMD_DEBUG_SHELL */

/* Decode a hwinfo reset-cause bitmask (from app_cmd_info.reset_cause, read at
 * boot via hwinfo_get_reset_cause) into a human-readable shell line. On the
 * STM32WLE5 the driver only ever sets the flags below; several can be set at
 * once (a cold power-up typically asserts power-on + pin + brownout together). */
static void print_reset_cause(const struct shell *sh, uint32_t cause)
{
	static const struct {
		uint32_t flag;
		const char *name;
	} names[] = {
		{RESET_PIN, "pin"},
		{RESET_SOFTWARE, "software"},
		{RESET_BROWNOUT, "brownout"},
		{RESET_POR, "power-on"},
		{RESET_WATCHDOG, "watchdog"},
		{RESET_SECURITY, "security"},
		{RESET_LOW_POWER_WAKE, "low-power-wake"},
	};

	char buf[96];
	size_t len = 0;

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		if (cause & names[i].flag) {
			int n = snprintf(buf + len, sizeof(buf) - len, "%s%s", len ? ", " : "",
					 names[i].name);
			if (n < 0 || (size_t)n >= sizeof(buf) - len) {
				break; /* truncated */
			}
			len += n;
		}
	}

	shell_print(sh, "Reset cause:   0x%08x (%s)", cause,
		    len ? buf : (cause ? "other" : "unknown"));
}

static void print_device_status(const struct shell *sh, uint32_t status)
{
	static const struct {
		uint32_t flag;
		const char *name;
	} names[] = {
		/* Alarms */
		{APP_DEVICE_STATUS_ALARM_ANY, "alarm-any"},
		{APP_DEVICE_STATUS_ALARM_THRESHOLD, "alarm-threshold"},
		{APP_DEVICE_STATUS_ALARM_STATE, "alarm-state"},
		{APP_DEVICE_STATUS_ALARM_RATE, "alarm-rate"},
		{APP_DEVICE_STATUS_ALARM_NO_DATA, "alarm-no-data"},
		{APP_DEVICE_STATUS_ALARM_LOW_BATT, "alarm-low-battery"},
		{APP_DEVICE_STATUS_ALARM_SENSOR_MISMATCH, "alarm-sensor-mismatch"},
		{APP_DEVICE_STATUS_ALARM_RESTART, "alarm-restart"},
		/* Radio */
		{APP_DEVICE_STATUS_RADIO_OFF, "radio-off"},
		{APP_DEVICE_STATUS_LRW_DISABLED, "lrw-disabled"},
		{APP_DEVICE_STATUS_RADIO_LINK_DOWN, "radio-link-down"},
		/* Hardware / health */
		{APP_DEVICE_STATUS_NFC_DOWN, "nfc-down"},
		{APP_DEVICE_STATUS_MAILBOX_DOWN, "mailbox-down"},
		{APP_DEVICE_STATUS_I2C_WEDGED, "i2c-wedged"},
		{APP_DEVICE_STATUS_HISTORY_DOWN, "history-down"},
		/* System */
		{APP_DEVICE_STATUS_TIME_UNSYNCED, "time-unsynced"},
		{APP_DEVICE_STATUS_CLAIM_ACTIVE, "claim-active"},
	};

	char buf[256];
	size_t len = 0;

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		if (status & names[i].flag) {
			int n = snprintf(buf + len, sizeof(buf) - len, "%s%s", len ? ", " : "",
					 names[i].name);
			if (n < 0 || (size_t)n >= sizeof(buf) - len) {
				break; /* truncated */
			}
			len += n;
		}
	}

	shell_print(sh, "Device status: 0x%08x (%s)", status, len ? buf : "ok");
}

/* Prints the same device info a GetInfo command returns over LoRaWAN, via the
 * shared app_cmd_get_info() (single source of truth). */
static int cmd_device_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	static const char *const build_type_name[] = {"main", "dev", "custom"};
	static const char *const radio_state_name[] = {"idle",    "joining",   "healthy",
						       "warning", "reconnect", "disabled"};

	struct app_cmd_info info;
	app_cmd_get_info(&info);

	const char *bt = info.build_type < ARRAY_SIZE(build_type_name)
				 ? build_type_name[info.build_type]
				 : "unknown";
	const char *ls = info.radio_state < ARRAY_SIZE(radio_state_name)
				 ? radio_state_name[info.radio_state]
				 : "unknown";

	shell_print(sh, "FW version:    %u.%u.%u", info.fw_major, info.fw_minor, info.fw_patch);
	shell_print(sh, "Build type:    %s (%s)", bt, info.debug ? "debug" : "release");
	shell_print(sh, "Serial number: %u", info.serial_number);
	shell_print(sh, "Uptime:        %u s", info.uptime_s);
	shell_print(sh, "Radio state:   %s", ls);

	struct app_radio_status rs;

	app_radio_get_status(&rs);
	if (rs.has_dl) {
		shell_print(sh, "Radio signal:  last downlink %d dBm / SNR %d dB, %u s ago",
			    rs.dl_rssi, rs.dl_snr, rs.dl_age_s);
	} else {
		shell_print(sh, "Radio signal:  no downlink since boot");
	}
	if (rs.has_datarate) {
		shell_print(sh, "Radio params:  SF%u DR%u, TX %d dBm", rs.sf, rs.datarate,
			    rs.has_tx_power ? rs.tx_power_dbm : 0);
	} else {
		shell_print(sh, "Radio params:  SF%u, TX %d dBm", rs.sf,
			    rs.has_tx_power ? rs.tx_power_dbm : 0);
	}
	shell_print(sh,
		    "Radio link:    fail streak %u, join attempts %u, duty hold %u s, backoff %u s",
		    rs.fail_streak, rs.join_attempts, rs.duty_blocked_s, rs.backoff_s);
	shell_print(sh, "Radio counts:  tx %u rx %u retry %u fail %u tx_err %u join %u",
		    rs.cnt[APP_RADIO_CNT_TX], rs.cnt[APP_RADIO_CNT_RX], rs.cnt[APP_RADIO_CNT_RETRY],
		    rs.cnt[APP_RADIO_CNT_FAIL], rs.cnt[APP_RADIO_CNT_TX_ERR],
		    rs.cnt[APP_RADIO_CNT_JOIN]);
	if (info.battery_mv) {
		shell_print(sh, "Battery:       %u mV", info.battery_mv);
	} else {
		shell_print(sh, "Battery:       unavailable");
	}

	print_reset_cause(sh, info.reset_cause);
	if (info.has_fault) {
		shell_print(sh, "Last fault:    reason %u, pc 0x%08x, lr 0x%08x", info.fault_reason,
			    info.fault_pc, info.fault_lr);
	}
	print_device_status(sh, info.device_status);
	/* #313 D7: FTM mailbox authorisation is a per-unit hardware property — a
	 * unit that cannot enable it has no interactive NFC channel and must not
	 * leave the production tester. */
	shell_print(sh, "NFC mailbox:   %s",
		    app_nfc_mailbox_available() ? "available" : "UNAVAILABLE (MB_MODE cfg failed)");

	if (info.has_unix_time) {
		time_t t = (time_t)info.unix_time;
		struct tm tm;
		gmtime_r(&t, &tm);
		shell_print(sh, "Wall clock:    %04d-%02d-%02d %02d:%02d:%02d UTC",
			    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
			    tm.tm_sec);
	} else {
		shell_print(sh, "Wall clock:    RTC not synced");
	}

	/* Device identity keys (local shell only). secret-key is confidential, so
	 * only its first and last two bytes are shown here -- `config secret-key`
	 * prints the full value on request. Bench logs of this command get pasted
	 * into run records and tickets; the summary must not carry the key. The
	 * claim-token (#170) is shown as "(unset)" until commissioned. */
	char hexbuf[2 * 16 + 1];

	bin2hex(info.dev_eui, sizeof(info.dev_eui), hexbuf, sizeof(hexbuf));
	shell_print(sh, "DevEUI:        %s", hexbuf);

	bin2hex(g_app_config.secret_key, sizeof(g_app_config.secret_key), hexbuf, sizeof(hexbuf));
	shell_print(sh, "Secret key:    %.4s...%s (masked; `config secret-key` shows all)", hexbuf,
		    &hexbuf[strlen(hexbuf) - 4]);

	bool claim_set = false;
	for (size_t i = 0; i < sizeof(g_app_config.claim_token); i++) {
		if (g_app_config.claim_token[i] != 0) {
			claim_set = true;
			break;
		}
	}
	if (claim_set) {
		bin2hex(g_app_config.claim_token, sizeof(g_app_config.claim_token), hexbuf,
			sizeof(hexbuf));
		shell_print(sh, "Claim token:   %s", hexbuf);
	} else {
		shell_print(sh, "Claim token:   (unset)");
	}

	return 0;
}

/* App-level cold reboot from the shell. The same reboot is available remotely
 * via the `reboot` command over LoRaWAN/NFC (app_cmd.c, APP_CMD_ACTION_REBOOT). */
static int cmd_device_reboot(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "Rebooting...");
	app_history_flush();
	/* N-2: pulse counters + LoRaWAN NVM */
	app_data_flush();
	k_sleep(K_MSEC(200)); /* let the shell flush */
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_device,
	SHELL_CMD_ARG(info, NULL,
		      "Print device info (FW version, build type, serial, uptime, clock).",
		      cmd_device_info, 1, 0),
	SHELL_CMD_ARG(reboot, NULL, "Cold-reboot the device.", cmd_device_reboot, 1, 0),
	SHELL_SUBCMD_SET_END);

/* #415: (re)open the claim window -> ACTIVE, so get_claim_info discloses the token
 * again (while claim_token is set). Non-destructive alternative to app_settings_vendor_reset() for
 * bench re-testing the claim flow. */
static int cmd_claim_active(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	app_nfc_claim_active("ats claim active");

	bool claim_set = false;
	for (size_t i = 0; i < sizeof(g_app_config.claim_token); i++) {
		if (g_app_config.claim_token[i] != 0) {
			claim_set = true;
			break;
		}
	}
	shell_print(sh, "claim window -> active");
	if (!claim_set) {
		shell_print(sh, "warning: claim_token is unset - get_claim_info answers "
				"NOT_READY until one is provisioned (`config claim-token <hex>`)");
	}
	return 0;
}

/* #415: close the claim window -> DONE without a phone (claim_done command). */
static int cmd_claim_done(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	app_nfc_claim_done("ats claim done");
	shell_print(sh, "claim window -> done");
	return 0;
}

/* #247/#415: show the claim window state (debug/HW-test visibility). Moved here
 * from `nfc clm` (#351) so claim-lifecycle commands live in one place. */
static int cmd_claim_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	uint8_t state = app_nfc_claim_state_get();
	const char *name = (state == APP_NFC_CLAIM_ACTIVE) ? "active"
			   : (state == APP_NFC_CLAIM_DONE) ? "done"
							   : "?";

	bool claim_set = false;
	for (size_t i = 0; i < sizeof(g_app_config.claim_token); i++) {
		if (g_app_config.claim_token[i] != 0) {
			claim_set = true;
			break;
		}
	}
	shell_print(sh, "claim window: %s (%u)", name, state);
	shell_print(sh, "claim token:  %s", claim_set ? "set" : "unset");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_claim,
	SHELL_CMD_ARG(active, NULL,
		      "Re-arm the claim record (clm UNSET; auto-pending next NFC poll).",
		      cmd_claim_active, 1, 0),
	SHELL_CMD_ARG(done, NULL, "Force the claim window closed (clm CONSUMED).", cmd_claim_done,
		      1, 0),
	SHELL_CMD_ARG(status, NULL, "Show claim-record (#247) lifecycle state.", cmd_claim_status,
		      1, 0),
	SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_ats, SHELL_CMD(device, &sub_device, "Device info & control.", NULL),
	SHELL_CMD(claim, &sub_claim, "Claim-lifecycle test commands (#247/#351).", NULL),
	SHELL_CMD(led, &sub_led, "LED commands.", NULL),
	SHELL_CMD(sensors, &sub_sensors, "Sensor commands.", NULL),
#if defined(CONFIG_LORAWAN) || defined(CONFIG_RADIO_P2P)
	SHELL_CMD(radio, &sub_radio, "Radio (LoRaWAN/P2P) commands.", NULL),
#endif /* defined(CONFIG_LORAWAN) || defined(CONFIG_RADIO_P2P) */
#ifdef CONFIG_APP_CMD_DEBUG_SHELL
	SHELL_CMD(cmd, &sub_cmd, "Inject Command (protobuf hex).", NULL),
	SHELL_CMD(ccm, NULL, "app_ccm HW AES self-test (golden vectors).", cmd_ccm_selftest),
#if defined(CONFIG_APP_BUZZER)
	SHELL_CMD(buzzer, &sub_buzzer, "Buzzer HW variant commands (#338).", NULL),
#endif /* defined(CONFIG_APP_BUZZER) */
#endif
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(ats, &sub_ats, "Automated test system commands.", NULL);

static int app_ats_init(void)
{
	k_work_init_delayable(&g_led_cycle_work, led_cycle_work_handler);
#if defined(CONFIG_LORAWAN)
	k_work_init(&m_compose_work, compose_work_handler);
#endif /* defined(CONFIG_LORAWAN) */
	return 0;
}

SYS_INIT(app_ats_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
