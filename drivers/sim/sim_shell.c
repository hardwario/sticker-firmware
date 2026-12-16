/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* STICKER simulator: the `sim` shell command sets what the emulated
 * peripherals report. Values are physical (°C, %, lux, V); pins are driven at
 * their physical level, so an active-low hall sensor sees a magnet at 0. */

#include "sim.h"

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

#include <stdlib.h>
#include <string.h>

#include "cmdline.h"
#include "soc.h"

/* Board dividers, as in app_battery.c / app_analog.c. */
#define BATT_DIV_NUM  100 /* R2 / (R1 + R2), 560k / 100k */
#define BATT_DIV_DEN  660
#define INPUT_DIV_DEN 34 /* 33k series, 1k shunt */
#define ADC_CH_BATT   2
#define ADC_CH_A      3
#define ADC_CH_B      7

struct sim_pin {
	const char *name;
	struct gpio_dt_spec spec;
};

static const struct sim_pin m_pins[] = {
	{"hall_l", GPIO_DT_SPEC_GET(DT_NODELABEL(hall_l), gpios)},
	{"hall_r", GPIO_DT_SPEC_GET(DT_NODELABEL(hall_r), gpios)},
	{"gp_a", GPIO_DT_SPEC_GET(DT_NODELABEL(gp_a), gpios)},
	{"gp_b", GPIO_DT_SPEC_GET(DT_NODELABEL(gp_b), gpios)},
};

/* Level each pin is driven to from outside (gpio_emul has no input getter).
 * Idle: hall sensors without a magnet and the GP inputs high. The NFC GPO
 * belongs to the ST25DV emulator (emul_st25dv.c).
 * The external source wins over the MCU pull: gpio_emul sets the input from
 * the pull flags on every configure, so a callback re-applies this level
 * (app_hall.c switches the pull between samples). */
static int m_pin_level[ARRAY_SIZE(m_pins)] = {1, 1, 1, 1};
static struct gpio_callback m_pin_cb[ARRAY_SIZE(m_pins)];

static const struct sim_pin *find_pin(const char *name)
{
	/* The buzzer is driven on gp_b (pir-si) in cap-gpio-mode buzzer. */
	if (strcmp(name, "buzzer") == 0) {
		name = "gp_b";
	}

	for (size_t i = 0; i < ARRAY_SIZE(m_pins); i++) {
		if (strcmp(m_pins[i].name, name) == 0) {
			return &m_pins[i];
		}
	}

	return NULL;
}

static int pin_set(const struct sim_pin *pin, int level)
{
	gpio_flags_t flags = 0;

	m_pin_level[pin - m_pins] = level;

	/* A pin the application has not configured as an input (its feature
	 * is off) has nothing to drive yet; gpio_emul would log an error. */
	(void)gpio_emul_flags_get(pin->spec.port, pin->spec.pin, &flags);
	if (!(flags & GPIO_INPUT)) {
		return 0;
	}

	return gpio_emul_input_set(pin->spec.port, pin->spec.pin, level);
}

static void pin_cb_handler(const struct device *port, struct gpio_callback *cb,
			   gpio_port_pins_t pins)
{
	const struct sim_pin *pin = &m_pins[cb - m_pin_cb];
	gpio_flags_t flags = 0;

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	(void)gpio_emul_flags_get(pin->spec.port, pin->spec.pin, &flags);
	if (flags & GPIO_INPUT) {
		/* No-op when the level already matches, so no recursion. */
		(void)gpio_emul_input_set(pin->spec.port, pin->spec.pin, m_pin_level[pin - m_pins]);
	}
}

/* Output edges per pin (the buzzer drives GP_B/GP_A as outputs): sampled
 * every 1 ms, enough for its 2-4 kHz-free on/off melody steps. */
static uint32_t m_out_edges[ARRAY_SIZE(m_pins)];
static int m_out_last[ARRAY_SIZE(m_pins)];

static void out_poll(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	for (size_t i = 0; i < ARRAY_SIZE(m_pins); i++) {
		gpio_flags_t flags = 0;

		(void)gpio_emul_flags_get(m_pins[i].spec.port, m_pins[i].spec.pin, &flags);
		if (!(flags & GPIO_OUTPUT)) {
			continue;
		}

		int v = gpio_emul_output_get(m_pins[i].spec.port, m_pins[i].spec.pin);

		if (v >= 0 && v != m_out_last[i]) {
			m_out_edges[i]++;
			m_out_last[i] = v;
		}
	}
}

static K_TIMER_DEFINE(m_out_timer, out_poll, NULL);

static int pin_get(const struct sim_pin *pin)
{
	return m_pin_level[pin - m_pins];
}

/* Pulse train on one pin, run from its own work item so the shell returns:
 * `count` pulses of `width` ms away from the idle level, `width` ms apart,
 * each edge preceded by `bounce` extra toggles 1 ms apart (contact bounce). */
static struct {
	struct k_work_delayable work;
	const struct sim_pin *pin;
	int idle;
	uint32_t count;
	uint32_t width_ms;
	uint32_t bounce;
	uint32_t step;
	uint32_t bounce_left;
} m_pulse;

static void pulse_work(struct k_work *work)
{
	ARG_UNUSED(work);

	if (m_pulse.count == 0) {
		(void)pin_set(m_pulse.pin, m_pulse.idle);
		return;
	}

	/* step even = go active, odd = go idle */
	int target = (m_pulse.step & 1) ? m_pulse.idle : !m_pulse.idle;

	if (m_pulse.bounce_left > 0) {
		/* Bounce: toggle around the target, 1 ms per toggle. */
		(void)pin_set(m_pulse.pin, (m_pulse.bounce_left & 1) ? target : !target);
		m_pulse.bounce_left--;
		k_work_schedule(&m_pulse.work, K_MSEC(1));
		return;
	}

	(void)pin_set(m_pulse.pin, target);
	m_pulse.step++;
	m_pulse.bounce_left = m_pulse.bounce * 2;
	if (!(m_pulse.step & 1)) {
		m_pulse.count--;
	}
	k_work_schedule(&m_pulse.work, K_MSEC(m_pulse.width_ms));
}

#if defined(CONFIG_W1_DS2484)
/* Indexed by enum sim_w1_fault / enum sim_probe_fault. */
static const char *const w1_fault_name[] = {"none", "nodata", "crc", "85c", "range"};
static const char *const probe_fault_name[] = {"ok", "nack", "bad"};
#endif

static int parse_float(const struct shell *sh, const char *s, float *out)
{
	char *end;

	*out = strtof(s, &end);
	if (end == s || *end != '\0') {
		shell_error(sh, "not a number: %s", s);
		return -EINVAL;
	}

	return 0;
}

static int cmd_sht(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 2 && (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "on") == 0)) {
		sim_sht4x_set_present(strcmp(argv[1], "on") == 0);
		return 0;
	}
	if (argc != 3) {
		shell_error(sh, "usage: sim sht <temperature °C> <humidity %%> | on | off");
		return -EINVAL;
	}

	float t, rh;

	if (parse_float(sh, argv[1], &t) || parse_float(sh, argv[2], &rh)) {
		return -EINVAL;
	}
	sim_sht4x_set(t, rh);
	sim_sht4x_set_present(true);

	return 0;
}

static int cmd_light(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "on") == 0) {
		sim_opt3001_set_present(strcmp(argv[1], "on") == 0);
		return 0;
	}

	float lux;

	if (parse_float(sh, argv[1], &lux)) {
		return -EINVAL;
	}
	sim_opt3001_set(lux);
	sim_opt3001_set_present(true);

	return 0;
}

static int cmd_battery(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	float v;

	if (parse_float(sh, argv[1], &v)) {
		return -EINVAL;
	}
	sim_adc_set_mv(ADC_CH_BATT, (int32_t)(v * 1000.0f * BATT_DIV_NUM / BATT_DIV_DEN));

	return 0;
}

static int cmd_analog(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	float v;
	uint8_t ch;

	if (strcmp(argv[1], "a") == 0) {
		ch = ADC_CH_A;
	} else if (strcmp(argv[1], "b") == 0) {
		ch = ADC_CH_B;
	} else {
		shell_error(sh, "input must be a or b");
		return -EINVAL;
	}
	if (parse_float(sh, argv[2], &v)) {
		return -EINVAL;
	}
	sim_adc_set_mv(ch, (int32_t)(v * 1000.0f / INPUT_DIV_DEN));

	return 0;
}

static int cmd_pin(const struct shell *sh, size_t argc, char **argv)
{
	const struct sim_pin *pin = find_pin(argv[1]);

	if (pin == NULL) {
		shell_error(sh, "unknown pin %s", argv[1]);
		return -EINVAL;
	}
	if (argc == 2) {
		shell_print(sh, "%s = %d out_edges=%u", pin->name, pin_get(pin),
			    m_out_edges[pin - m_pins]);
		return 0;
	}

	return pin_set(pin, atoi(argv[2]) ? 1 : 0);
}

static int cmd_pulse(const struct shell *sh, size_t argc, char **argv)
{
	const struct sim_pin *pin = find_pin(argv[1]);

	if (pin == NULL) {
		shell_error(sh, "unknown pin %s", argv[1]);
		return -EINVAL;
	}
	if (k_work_delayable_is_pending(&m_pulse.work)) {
		shell_error(sh, "a pulse train is running");
		return -EBUSY;
	}

	m_pulse.pin = pin;
	m_pulse.idle = pin_get(pin);
	m_pulse.count = strtoul(argv[2], NULL, 0);
	m_pulse.width_ms = argc > 3 ? MAX(strtoul(argv[3], NULL, 0), 1u) : 50;
	m_pulse.bounce = argc > 4 ? strtoul(argv[4], NULL, 0) : 0;
	m_pulse.step = 0;
	m_pulse.bounce_left = m_pulse.bounce * 2;
	k_work_schedule(&m_pulse.work, K_NO_WAIT);

	return 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	float t, rh, lux;
	bool sht, opt;

	sim_sht4x_get(&t, &rh, &sht);
	sim_opt3001_get(&lux, &opt);

	shell_print(sh, "sht      %s %.2f °C %.2f %%", sht ? "on" : "off", (double)t, (double)rh);
	shell_print(sh, "light    %s %.2f lux", opt ? "on" : "off", (double)lux);
	shell_print(sh, "battery  %.3f V",
		    (double)(sim_adc_get_mv(ADC_CH_BATT) * BATT_DIV_DEN / BATT_DIV_NUM / 1000.0f));
	shell_print(sh, "analog a %.3f V, b %.3f V",
		    (double)(sim_adc_get_mv(ADC_CH_A) * INPUT_DIV_DEN / 1000.0f),
		    (double)(sim_adc_get_mv(ADC_CH_B) * INPUT_DIV_DEN / 1000.0f));
	for (size_t i = 0; i < ARRAY_SIZE(m_pins); i++) {
		shell_print(sh, "pin %-8s %d", m_pins[i].name, pin_get(&m_pins[i]));
	}
#if defined(CONFIG_MPL3115A2)
	float p, bt;
	bool baro;

	sim_mpl3115a2_get(&p, &bt, &baro);
	shell_print(sh, "baro     %s %.2f hPa %.2f °C", baro ? "on" : "off", (double)p, (double)bt);
#endif
#if defined(CONFIG_LIS2DH)
	float a[3];
	bool acc;
	uint32_t ev[2];

	sim_lis2dh_get(a, &acc, ev);
	shell_print(sh, "accel    %s %.2f %.2f %.2f m/s^2, int1 events %u, int2 events %u",
		    acc ? "on" : "off", (double)a[0], (double)a[1], (double)a[2], ev[0], ev[1]);
#endif
#if defined(CONFIG_W1_DS2484)
	bool bus;
	uint32_t resets;

	sim_w1_bus(&bus, &resets);
	shell_print(sh, "w1 bus   %s, %u resets", bus ? "on" : "off", resets);
	for (int i = 0; i < SIM_W1_SENSORS; i++) {
		float wt;
		bool on;
		uint8_t rom[8];

		bool probe;
		enum sim_w1_fault fault;

		sim_w1_get(i, &wt, &on, rom);
		sim_w1_get_kind(i, &probe, &fault);
		if (!probe) {
			shell_print(sh,
				    "w1 %d     %s dallas %.2f °C fault %s rom "
				    "%02x%02x%02x%02x%02x%02x%02x%02x",
				    i, on ? "on" : "off", (double)wt, w1_fault_name[fault], rom[7],
				    rom[6], rom[5], rom[4], rom[3], rom[2], rom[1], rom[0]);
			continue;
		}

		struct sim_probe_state ps;

		sim_probe_get(i, &ps);
		shell_print(sh,
			    "w1 %d     %s probe fault %s rom %02x%02x%02x%02x%02x%02x%02x%02x", i,
			    on ? "on" : "off", w1_fault_name[fault], rom[7], rom[6], rom[5], rom[4],
			    rom[3], rom[2], rom[1], rom[0]);
		shell_print(sh, "  sht    %s %.2f °C %.1f %%RH %s", ps.sht43 ? "sht43" : "sht33",
			    (double)ps.temperature, (double)ps.humidity,
			    probe_fault_name[ps.fault[SIM_PROBE_SHT]]);
		shell_print(sh, "  tmp    %.2f °C %s", (double)ps.temperature_aux,
			    probe_fault_name[ps.fault[SIM_PROBE_TMP]]);
		shell_print(sh, "  light  %.1f lux %s%s", (double)ps.lux,
			    probe_fault_name[ps.fault[SIM_PROBE_LIGHT]],
			    ps.sht43 ? " (absent: 0x44 is the SHT43)" : "");
		shell_print(sh, "  mag    %.3f mT %s", (double)ps.mt,
			    probe_fault_name[ps.fault[SIM_PROBE_MAG]]);
		shell_print(sh, "  accel  %.2f %.2f %.2f m/s^2 %s, tilt events %u",
			    (double)ps.accel[0], (double)ps.accel[1], (double)ps.accel[2],
			    probe_fault_name[ps.fault[SIM_PROBE_ACCEL]], ps.tilt_events);
	}
#endif

	return 0;
}

#if defined(CONFIG_MPL3115A2)
static int cmd_baro(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 2 && (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "on") == 0)) {
		sim_mpl3115a2_set_present(strcmp(argv[1], "on") == 0);
		return 0;
	}

	float p, t, old_p;
	bool present;

	sim_mpl3115a2_get(&old_p, &t, &present);
	if (parse_float(sh, argv[1], &p) || (argc > 2 && parse_float(sh, argv[2], &t))) {
		return -EINVAL;
	}
	sim_mpl3115a2_set(p, t);
	sim_mpl3115a2_set_present(true);

	return 0;
}
#endif

#if defined(CONFIG_LIS2DH)
static int cmd_accel(const struct shell *sh, size_t argc, char **argv)
{
	float a[3];

	if (argc == 2 && (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "on") == 0)) {
		sim_lis2dh_set_present(strcmp(argv[1], "on") == 0);
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "flat") == 0) {
		sim_lis2dh_set(0.0f, 0.0f, 9.81f);
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "freefall") == 0) {
		sim_lis2dh_set(0.0f, 0.0f, 0.0f);
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "shake") == 0) {
		/* A jolt along X, then back at rest: one any-motion event. */
		float rest[3];
		bool present;
		uint32_t events[2];

		sim_lis2dh_get(rest, &present, events);
		sim_lis2dh_set(rest[0] + 15.0f, rest[1], rest[2]);
		sim_lis2dh_set(rest[0], rest[1], rest[2]);
		return 0;
	}
	if (argc != 4) {
		shell_error(sh, "usage: sim accel <x> <y> <z> (m/s^2) | flat | shake | freefall | "
				"on | off");
		return -EINVAL;
	}
	for (int i = 0; i < 3; i++) {
		if (parse_float(sh, argv[1 + i], &a[i])) {
			return -EINVAL;
		}
	}
	sim_lis2dh_set(a[0], a[1], a[2]);

	return 0;
}
#endif

#if defined(CONFIG_W1_DS2484)
static int w1_index(const struct shell *sh, const char *arg)
{
	char *end;
	long idx = strtol(arg, &end, 10);

	if (*end || idx < 0 || idx >= SIM_W1_SENSORS) {
		shell_error(sh, "device index 0..%d", SIM_W1_SENSORS - 1);
		return -1;
	}
	return (int)idx;
}

static int cmd_w1(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 4 && strcmp(argv[2], "fault") == 0) {
		int idx = w1_index(sh, argv[1]);

		if (idx < 0) {
			return -EINVAL;
		}
		for (size_t f = 0; f < ARRAY_SIZE(w1_fault_name); f++) {
			if (strcmp(argv[3], w1_fault_name[f]) == 0) {
				sim_w1_set_fault(idx, (enum sim_w1_fault)f);
				return 0;
			}
		}
		shell_error(sh, "fault none|nodata|crc|85c|range");
		return -EINVAL;
	}
	if (argc == 3 && (strcmp(argv[2], "probe") == 0 || strcmp(argv[2], "dallas") == 0)) {
		int idx = w1_index(sh, argv[1]);

		if (idx < 0) {
			return -EINVAL;
		}
		sim_w1_set_probe(idx, strcmp(argv[2], "probe") == 0);
		return 0;
	}
	if (argc == 2 && (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "on") == 0)) {
		sim_w1_set_present(-1, strcmp(argv[1], "on") == 0);
		return 0;
	}
	if (argc != 3) {
		shell_error(sh,
			    "usage: sim w1 <i> <°C> | <i> on|off | <i> dallas|probe | "
			    "<i> fault none|nodata|crc|85c|range | on|off");
		return -EINVAL;
	}

	int idx = atoi(argv[1]);
	float t;

	if (idx < 0 || idx >= SIM_W1_SENSORS) {
		shell_error(sh, "sensor index 0..%d", SIM_W1_SENSORS - 1);
		return -EINVAL;
	}
	if (strcmp(argv[2], "off") == 0 || strcmp(argv[2], "on") == 0) {
		sim_w1_set_present(idx, strcmp(argv[2], "on") == 0);
		return 0;
	}
	if (parse_float(sh, argv[2], &t)) {
		return -EINVAL;
	}
	sim_w1_set(idx, t);
	sim_w1_set_present(idx, true);

	return 0;
}

static int cmd_probe(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const part_name[SIM_PROBE_PARTS] = {"sht", "tmp", "light", "mag",
							       "accel"};
	static const int part_values[SIM_PROBE_PARTS] = {2, 1, 1, 1, 3};
	int idx = w1_index(sh, argv[1]);
	int part = -1;

	if (idx < 0) {
		return -EINVAL;
	}
	for (int i = 0; i < SIM_PROBE_PARTS; i++) {
		if (strcmp(argv[2], part_name[i]) == 0) {
			part = i;
		}
	}
	if (part < 0 || argc < 4) {
		shell_error(sh, "usage: sim probe <i> sht|tmp|light|mag|accel <value...> | "
				"<part> ok|nack|bad | <i> sht sht33|sht43");
		return -EINVAL;
	}
	if (argc == 4) {
		for (size_t f = 0; f < ARRAY_SIZE(probe_fault_name); f++) {
			if (strcmp(argv[3], probe_fault_name[f]) == 0) {
				sim_probe_set_fault(idx, part, (enum sim_probe_fault)f);
				return 0;
			}
		}
		if (strcmp(argv[3], "crc") == 0) {
			sim_probe_set_fault(idx, part, SIM_PROBE_BAD);
			return 0;
		}
		if (part == SIM_PROBE_SHT &&
		    (strcmp(argv[3], "sht33") == 0 || strcmp(argv[3], "sht43") == 0)) {
			sim_probe_set_sht43(idx, strcmp(argv[3], "sht43") == 0);
			return 0;
		}
	}
	if ((int)argc != 3 + part_values[part]) {
		shell_error(sh, "%s takes %d value(s)", part_name[part], part_values[part]);
		return -EINVAL;
	}

	float v[3];

	for (int i = 0; i < part_values[part]; i++) {
		if (parse_float(sh, argv[3 + i], &v[i])) {
			return -EINVAL;
		}
	}
	sim_probe_set(idx, part, v);

	return 0;
}
#endif

#if defined(CONFIG_LORA_SX126X)
static int cmd_radio(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const modes[] = {"sleep", "?",  "stby_rc", "stby_xosc",
					    "fs",    "rx", "tx",      "?"};
	uint32_t freq, tx, rx;
	uint8_t mode;
	bool peer;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	sim_sx126x_status(&freq, &mode, &tx, &rx, &peer);
	shell_print(sh, "radio %s, %u Hz, tx %u, rx %u, air peer %s", modes[mode & 7], freq, tx, rx,
		    peer ? "up" : "silent");

	return 0;
}
#endif

#if defined(CONFIG_STICKER_SIM_ST25DV)
static int cmd_nfc(const struct shell *sh, size_t argc, char **argv)
{
	bool field, vcc;
	uint8_t ctrl, gpo;
	uint32_t rf_puts, host_puts;

	if (argc > 1) {
		if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
			sim_st25dv_field(strcmp(argv[1], "on") == 0);
		} else {
			shell_error(sh, "nfc [on|off]");
			return -EINVAL;
		}
	}

	sim_st25dv_status(&field, &vcc, &ctrl, &gpo, &rf_puts, &host_puts);
	shell_print(sh,
		    "nfc field %s, vcc %s, MB_CTRL 0x%02x, GPO_CTRL 0x%02x, rf msgs %u, "
		    "host msgs %u",
		    field ? "on" : "off", vcc ? "on" : "off", ctrl, gpo, rf_puts, host_puts);

	return 0;
}
#endif

/* --pin_low=<name>[,<name>...]: pins held low from power-on (a pulse in
 * progress at boot, or an idle-low wiring), as the external source would. */
static char *m_pin_low_opt;

static void sim_shell_native_options(void)
{
	static struct args_struct_t options[] = {
		{.option = "pin_low",
		 .name = "names",
		 .type = 's',
		 .dest = (void *)&m_pin_low_opt,
		 .descript = "Comma-separated pins (hall_l, hall_r, gp_a, gp_b) held low "
			     "from power-on"},
		ARG_TABLE_ENDMARKER,
	};

	native_add_command_line_opts(options);
}

NATIVE_TASK(sim_shell_native_options, PRE_BOOT_1, 1);

static int sim_shell_init(void)
{
	k_work_init_delayable(&m_pulse.work, pulse_work);
	k_timer_start(&m_out_timer, K_MSEC(1), K_MSEC(1));

	for (size_t i = 0; m_pin_low_opt != NULL && i < ARRAY_SIZE(m_pins); i++) {
		const char *at = strstr(m_pin_low_opt, m_pins[i].name);
		size_t n = strlen(m_pins[i].name);

		if (at != NULL && (at[n] == '\0' || at[n] == ',')) {
			m_pin_level[i] = 0;
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(m_pins); i++) {
		gpio_init_callback(&m_pin_cb[i], pin_cb_handler, BIT(m_pins[i].spec.pin));
		(void)gpio_add_callback(m_pins[i].spec.port, &m_pin_cb[i]);
	}

	return 0;
}

SYS_INIT(sim_shell_init, POST_KERNEL, 99);

/* Raw settings write / delete, to stage NVS content an older firmware left
 * behind (upgrade tests). The value is stored as is: no size check, no reload
 * into the running config; reboot to see how the loader takes it. */
static int cmd_nvs(const struct shell *sh, size_t argc, char **argv)
{
	if (strcmp(argv[1], "delete") == 0 && argc == 3) {
		return settings_delete(argv[2]);
	}
	if (strcmp(argv[1], "write") != 0 || argc != 4) {
		shell_error(sh, "usage: nvs write <key> <hex> | nvs delete <key>");
		return -EINVAL;
	}

	uint8_t buf[64];
	size_t len = hex2bin(argv[3], strlen(argv[3]), buf, sizeof(buf));

	if (len == 0) {
		shell_error(sh, "bad hex (max %u B)", (unsigned int)sizeof(buf));
		return -EINVAL;
	}

	int ret = settings_save_one(argv[2], buf, len);

	shell_print(sh, "%s: %u B, %d", argv[2], (unsigned int)len, ret);
	return ret;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_sim, SHELL_CMD_ARG(status, NULL, "Show simulated readings.", cmd_status, 1, 0),
	SHELL_CMD_ARG(sht, NULL, "SHT4x: sht <°C> <%RH> | on | off", cmd_sht, 2, 1),
	SHELL_CMD_ARG(light, NULL, "OPT3001: light <lux> | on | off", cmd_light, 2, 0),
	SHELL_CMD_ARG(battery, NULL, "Battery voltage: battery <V>", cmd_battery, 2, 0),
	SHELL_CMD_ARG(analog, NULL, "GP input voltage: analog a|b <V>", cmd_analog, 3, 0),
	SHELL_CMD_ARG(pin, NULL, "Physical pin level: pin hall_l|hall_r|gp_a|gp_b [0|1]", cmd_pin,
		      2, 1),
	SHELL_CMD_ARG(pulse, NULL,
		      "Pulse train: pulse <pin> <count> [width ms, default 50] [bounce toggles]",
		      cmd_pulse, 3, 2),
#if defined(CONFIG_MPL3115A2)
	SHELL_CMD_ARG(baro, NULL, "MPL3115A2: baro <hPa> [°C] | on | off", cmd_baro, 2, 1),
#endif
#if defined(CONFIG_LIS2DH)
	SHELL_CMD_ARG(accel, NULL,
		      "LIS2DH12: accel <x> <y> <z> (m/s^2) | flat | shake | freefall | on | off",
		      cmd_accel, 2, 2),
#endif
#if defined(CONFIG_W1_DS2484)
	SHELL_CMD_ARG(w1, NULL,
		      "1-Wire device: w1 <0..3> <°C>|on|off|dallas|probe | w1 <0..3> fault "
		      "none|nodata|crc|85c|range | w1 on|off (bridge)",
		      cmd_w1, 2, 2),
	SHELL_CMD_ARG(probe, NULL,
		      "Machine probe parts: probe <0..3> sht <°C> <%RH> | tmp <°C> | light <lux> | "
		      "mag <mT> | accel <x> <y> <z> | <part> ok|nack|bad | sht sht33|sht43",
		      cmd_probe, 4, 2),
#endif
#if defined(CONFIG_LORA_SX126X)
	SHELL_CMD_ARG(radio, NULL, "SX1262 emulator state.", cmd_radio, 1, 0),
	SHELL_CMD_ARG(nvs, NULL, "Raw settings: nvs write <key> <hex> | nvs delete <key>", cmd_nvs,
		      3, 1),
#endif
#if defined(CONFIG_STICKER_SIM_ST25DV)
	SHELL_CMD_ARG(nfc, NULL, "ST25DV emulator: nfc [on|off] (RF field)", cmd_nfc, 1, 1),
#endif
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(sim, &sub_sim, "STICKER simulator peripherals.", NULL);
