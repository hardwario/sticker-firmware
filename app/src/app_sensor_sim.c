/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_config.h"
#include "app_sensor_sim.h"
#include "app_sensor.h"
#include "app_sensor_types.h"
#include "app_w1_slots.h"

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define TARGET_COUNT (1 + APP_W1_SLOT_COUNT)
#define CH_MAX       MAX(APP_SENSOR_CH_MOTHERBOARD_COUNT, APP_SENSOR_W1_CH_MAX)

BUILD_ASSERT(CH_MAX <= 32, "override masks are uint32");

/* Per target: channels with a value override, channels forced absent, the
 * override values, the 1-Wire slot type and the whole-slot absent flag. The
 * shell takes g_app_sensor_data_lock around every change, app_sensor_sample()
 * holds it around app_sensor_sim_apply(). */
struct sim_target {
	uint32_t value_mask;
	uint32_t absent_mask;
	float value[CH_MAX];
	uint8_t type;
	bool slot_absent;
};

static struct sim_target m_sim[TARGET_COUNT];

static uint8_t ch_count(uint8_t target)
{
	return target == APP_SENSOR_SIM_TARGET_MB ? APP_SENSOR_CH_MOTHERBOARD_COUNT
						  : APP_SENSOR_W1_CH_MAX;
}

static bool valid_target_ch(uint8_t target, uint8_t ch)
{
	return target < TARGET_COUNT && ch < ch_count(target);
}

int app_sensor_sim_set(uint8_t target, uint8_t ch, float value, uint8_t type)
{
	if (!valid_target_ch(target, ch)) {
		return -EINVAL;
	}
	struct sim_target *t = &m_sim[target];

	if (target != APP_SENSOR_SIM_TARGET_MB && type != APP_SENSOR_TYPE_NONE &&
	    type != t->type) {
		/* Values of another type do not belong to this slot. */
		t->value_mask = 0;
		t->absent_mask = 0;
		t->type = type;
	}
	t->value[ch] = value;
	t->value_mask |= BIT(ch);
	t->absent_mask &= ~BIT(ch);
	t->slot_absent = false;
	return 0;
}

int app_sensor_sim_absent_ch(uint8_t target, uint8_t ch)
{
	if (!valid_target_ch(target, ch)) {
		return -EINVAL;
	}
	m_sim[target].absent_mask |= BIT(ch);
	m_sim[target].value_mask &= ~BIT(ch);
	return 0;
}

int app_sensor_sim_absent_slot(uint8_t target)
{
	if (target == APP_SENSOR_SIM_TARGET_MB || target >= TARGET_COUNT) {
		return -EINVAL;
	}
	m_sim[target].slot_absent = true;
	return 0;
}

int app_sensor_sim_clear(uint8_t target, uint8_t ch)
{
	if (!valid_target_ch(target, ch)) {
		return -EINVAL;
	}
	m_sim[target].value_mask &= ~BIT(ch);
	m_sim[target].absent_mask &= ~BIT(ch);
	return 0;
}

void app_sensor_sim_clear_all(void)
{
	memset(m_sim, 0, sizeof(m_sim));
}

enum app_sensor_sim_mode app_sensor_sim_get(uint8_t target, uint8_t ch, float *value)
{
	if (!valid_target_ch(target, ch)) {
		return APP_SENSOR_SIM_OFF;
	}
	if (m_sim[target].absent_mask & BIT(ch)) {
		return APP_SENSOR_SIM_ABSENT;
	}
	if (m_sim[target].value_mask & BIT(ch)) {
		if (value) {
			*value = m_sim[target].value[ch];
		}
		return APP_SENSOR_SIM_VALUE;
	}
	return APP_SENSOR_SIM_OFF;
}

bool app_sensor_sim_slot_absent(uint8_t target)
{
	return target < TARGET_COUNT && m_sim[target].slot_absent;
}

uint8_t app_sensor_sim_slot_type(uint8_t target)
{
	return target < TARGET_COUNT ? m_sim[target].type : APP_SENSOR_TYPE_NONE;
}

/* Write one override into a channel vector of type `type`. A counter channel
 * takes the integer value; a float goes through the registry range check, so an
 * out-of-range value reads absent exactly like a real implausible reading. */
static void put(uint8_t type, union app_sensor_value *v, uint32_t *valid, uint8_t ch, float value)
{
	const struct app_sensor_channel *c = app_sensor_channel_get(type, ch);

	if (c != NULL && (c->flags & APP_SENSOR_F_COUNTER)) {
		v[ch].u = value > 0.0f ? (uint32_t)value : 0;
		*valid |= BIT(ch);
		return;
	}
	app_sensor_put_f(type, v, valid, ch, value);
}

static void absent(union app_sensor_value *v, uint32_t *valid, uint32_t mask)
{
	for (uint8_t ch = 0; ch < 32 && mask; ch++, mask >>= 1) {
		if (mask & 1) {
			v[ch].f = NAN;
			*valid &= ~BIT(ch);
		}
	}
}

void app_sensor_sim_apply(struct app_sensor_mb *mb, struct app_sensor_w1 *w1)
{
	struct sim_target *t = &m_sim[APP_SENSOR_SIM_TARGET_MB];

	for (uint8_t ch = 0; ch < APP_SENSOR_CH_MOTHERBOARD_COUNT; ch++) {
		if (t->value_mask & BIT(ch)) {
			put(APP_SENSOR_TYPE_MOTHERBOARD, mb->v, &mb->valid, ch, t->value[ch]);
		}
	}
	absent(mb->v, &mb->valid, t->absent_mask);

	for (uint8_t s = 0; s < APP_W1_SLOT_COUNT; s++) {
		struct app_sensor_w1 *w = &w1[s];

		t = &m_sim[1 + s];
		if (t->slot_absent) {
			app_sensor_w1_clear(w, w->type);
			w->present = false;
			continue;
		}
		if (t->value_mask == 0 && t->absent_mask == 0) {
			continue;
		}
		uint8_t type = t->type;

		if (type == APP_SENSOR_TYPE_NONE) {
			type = w->type != APP_SENSOR_TYPE_NONE ? w->type : APP_SENSOR_TYPE_DALLAS;
		}
		if (w->type != type || !w->present) {
			/* An unbound / absent / other-type slot shows the simulated
			 * sensor only: drop whatever the bus read. */
			app_sensor_w1_clear(w, type);
		}
		w->present = true;
		for (uint8_t ch = 0; ch < APP_SENSOR_W1_CH_MAX; ch++) {
			if (t->value_mask & BIT(ch)) {
				put(type, w->v, &w->valid, ch, t->value[ch]);
			}
		}
		absent(w->v, &w->valid, t->absent_mask);
	}
}

bool app_sensor_sim_ramp_next(float cur, float to, float step, float *next)
{
	if (cur == to || step == 0.0f) {
		return false;
	}
	float s = fabsf(step);
	float n = to > cur ? MIN(cur + s, to) : MAX(cur - s, to);

	*next = n;
	return true;
}

/* ---- shell ------------------------------------------------------------------ */

#if defined(CONFIG_SHELL) && defined(CONFIG_APP_SENSOR_SIM)

#include "app_log.h"

#include <zephyr/shell/shell.h>
#include <stdlib.h>

/* "mb" -> 0, "s1".."s4" -> 1..4. */
static int parse_target(const struct shell *sh, const char *arg, uint8_t *target)
{
	if (strcmp(arg, "mb") == 0) {
		*target = APP_SENSOR_SIM_TARGET_MB;
		return 0;
	}
	if (arg[0] == 's' && arg[1] >= '1' && arg[1] <= '0' + APP_W1_SLOT_COUNT && !arg[2]) {
		*target = (uint8_t)(arg[1] - '0');
		return 0;
	}
	shell_error(sh, "unknown target: %s (mb, s1..s%d)", arg, APP_W1_SLOT_COUNT);
	return -EINVAL;
}

/* Type whose channel names `target` uses now. */
static uint8_t target_type(uint8_t target, uint8_t override)
{
	if (target == APP_SENSOR_SIM_TARGET_MB) {
		return APP_SENSOR_TYPE_MOTHERBOARD;
	}
	if (override != APP_SENSOR_TYPE_NONE) {
		return override;
	}
	if (m_sim[target].type != APP_SENSOR_TYPE_NONE) {
		return m_sim[target].type;
	}
	uint8_t type = g_app_sensor_data.w1[target - 1].type;

	return type != APP_SENSOR_TYPE_NONE ? type : APP_SENSOR_TYPE_DALLAS;
}

/* Channel by registry name or number. */
static int parse_ch(const struct shell *sh, uint8_t type, const char *arg, uint8_t *ch)
{
	const struct app_sensor_type *t = app_sensor_type_get(type);

	for (uint8_t i = 0; t != NULL && i < t->channel_count; i++) {
		if (strcmp(t->channels[i].name, arg) == 0) {
			*ch = i;
			return 0;
		}
	}
	char *end;
	unsigned long n = strtoul(arg, &end, 10);

	if (*arg && !*end && t != NULL && n < t->channel_count) {
		*ch = (uint8_t)n;
		return 0;
	}
	shell_error(sh, "unknown channel: %s (see `sensor types %s`)", arg, t ? t->name : "?");
	return -EINVAL;
}

static int parse_type(const struct shell *sh, const char *arg, uint8_t *type)
{
	const struct app_sensor_type *t = app_sensor_type_by_name(arg);

	if (t == NULL || t->id == APP_SENSOR_TYPE_MOTHERBOARD) {
		shell_error(sh, "unknown 1-Wire type: %s", arg);
		return -EINVAL;
	}
	*type = t->id;
	return 0;
}

static int parse_float(const struct shell *sh, const char *arg, float *out)
{
	char *end;

	*out = strtof(arg, &end);
	if (end == arg || *end) {
		shell_error(sh, "not a number: %s", arg);
		return -EINVAL;
	}
	return 0;
}

/* Parse "<target> <channel> [type]" from argv[1..]. */
static int parse_tc(const struct shell *sh, char **argv, const char *type_arg, uint8_t *target,
		    uint8_t *ch, uint8_t *type)
{
	*type = APP_SENSOR_TYPE_NONE;
	if (parse_target(sh, argv[1], target)) {
		return -EINVAL;
	}
	if (type_arg != NULL && *target != APP_SENSOR_SIM_TARGET_MB &&
	    parse_type(sh, type_arg, type)) {
		return -EINVAL;
	}
	return parse_ch(sh, target_type(*target, *type), argv[2], ch);
}

/* One running ramp at a time (RAM): value steps every period_s until it hits
 * `to`, each step re-sampled so the evaluator sees it at the next 3 s poll. */
static struct {
	uint8_t target;
	uint8_t ch;
	uint8_t type;
	float cur;
	float to;
	float step;
	uint32_t period_s;
} m_ramp;

static void ramp_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(m_ramp_work, ramp_work_handler);

static void sim_store(uint8_t target, uint8_t ch, float value, uint8_t type)
{
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	(void)app_sensor_sim_set(target, ch, value, type);
	k_mutex_unlock(&g_app_sensor_data_lock);
	app_sensor_sample_async();
}

static void ramp_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	float next;

	if (!app_sensor_sim_ramp_next(m_ramp.cur, m_ramp.to, m_ramp.step, &next)) {
		printk("sensor sim: ramp done at %s%d.%02d\n", APP_FP2(m_ramp.cur));
		return;
	}
	m_ramp.cur = next;
	sim_store(m_ramp.target, m_ramp.ch, next, m_ramp.type);
	printk("sensor sim: ramp %s%d.%02d\n", APP_FP2(next));
	k_work_schedule(&m_ramp_work, K_SECONDS(m_ramp.period_s));
}

static void ramp_stop(void)
{
	struct k_work_sync sync;

	(void)k_work_cancel_delayable_sync(&m_ramp_work, &sync);
}

/* A slot without a configured type is not sampled into telemetry and no rule
 * can be armed on it, so an override there is silently inert: say so. */
static void sim_warn_unbound(const struct shell *sh, uint8_t target)
{
	if (target == APP_SENSOR_SIM_TARGET_MB) {
		return;
	}
	const struct app_config *c = app_config();
	const uint8_t types[] = {c->sensor1_type, c->sensor2_type, c->sensor3_type,
				 c->sensor4_type};

	if (types[target - 1] == APP_SENSOR_TYPE_NONE) {
		shell_warn(sh,
			   "slot s%u has no sensor%u-type: alarms ignore it; `config sensor%u-type 2` "
			   "(dallas) or 3 (machine-probe)",
			   target, target, target);
	}
}

/* sensor sim set <target> <channel> <value> [type] */
static int cmd_sim_set(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t target, ch, type;
	float value;

	if (parse_tc(sh, argv, argc > 4 ? argv[4] : NULL, &target, &ch, &type) ||
	    parse_float(sh, argv[3], &value)) {
		return -EINVAL;
	}
	sim_store(target, ch, value, type);
	shell_print(sh, "set %s ch %u = %s%d.%02d", argv[1], ch, APP_FP2(value));
	sim_warn_unbound(sh, target);
	return 0;
}

/* sensor sim absent <target> [channel] */
static int cmd_sim_absent(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t target, ch, type;
	int ret;

	if (argc > 2) {
		if (parse_tc(sh, argv, NULL, &target, &ch, &type)) {
			return -EINVAL;
		}
	} else if (parse_target(sh, argv[1], &target)) {
		return -EINVAL;
	}
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	ret = argc > 2 ? app_sensor_sim_absent_ch(target, ch) : app_sensor_sim_absent_slot(target);
	k_mutex_unlock(&g_app_sensor_data_lock);
	if (ret) {
		shell_error(sh, "absent needs a channel for mb");
		return ret;
	}
	app_sensor_sample_async();
	shell_print(sh, "absent %s%s%s", argv[1], argc > 2 ? " " : "", argc > 2 ? argv[2] : "");
	return 0;
}

static void edges_release(void)
{
	app_hall_sim_set(true, -1);
	app_hall_sim_set(false, -1);
	app_input_sim_set(true, -1);
	app_input_sim_set(false, -1);
}

/* sensor sim clear [<target> <channel> | all] */
static int cmd_sim_clear(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t target, ch, type;

	if (argc > 2) {
		if (parse_tc(sh, argv, NULL, &target, &ch, &type)) {
			return -EINVAL;
		}
		if (m_ramp.target == target && m_ramp.ch == ch) {
			ramp_stop();
		}
		k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
		(void)app_sensor_sim_clear(target, ch);
		k_mutex_unlock(&g_app_sensor_data_lock);
	} else if (argc == 2 && strcmp(argv[1], "all") != 0) {
		/* A whole target: its absent flag and every channel. */
		if (parse_target(sh, argv[1], &target)) {
			return -EINVAL;
		}
		k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
		memset(&m_sim[target], 0, sizeof(m_sim[target]));
		k_mutex_unlock(&g_app_sensor_data_lock);
	} else {
		ramp_stop();
		k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
		app_sensor_sim_clear_all();
		k_mutex_unlock(&g_app_sensor_data_lock);
		edges_release();
	}
	app_sensor_sample_async();
	shell_print(sh, "cleared");
	return 0;
}

static int cmd_sim_list(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	int n = 0;

	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	for (uint8_t target = 0; target < TARGET_COUNT; target++) {
		uint8_t type = target_type(target, APP_SENSOR_TYPE_NONE);
		char name[3] = {'s', (char)('0' + target), 0};
		const char *tn = target == APP_SENSOR_SIM_TARGET_MB ? "mb" : name;

		if (app_sensor_sim_slot_absent(target)) {
			shell_print(sh, "%s: absent", tn);
			n++;
		}
		for (uint8_t ch = 0; ch < ch_count(target); ch++) {
			float v;
			enum app_sensor_sim_mode m = app_sensor_sim_get(target, ch, &v);
			const struct app_sensor_channel *c = app_sensor_channel_get(type, ch);
			const char *cn = c ? c->name : "?";

			if (m == APP_SENSOR_SIM_VALUE) {
				shell_print(sh, "%s %s = %s%d.%02d", tn, cn, APP_FP2(v));
				n++;
			} else if (m == APP_SENSOR_SIM_ABSENT) {
				shell_print(sh, "%s %s absent", tn, cn);
				n++;
			}
		}
	}
	k_mutex_unlock(&g_app_sensor_data_lock);
	if (k_work_delayable_is_pending(&m_ramp_work)) {
		shell_print(sh, "ramp: ch %u -> %s%d.%02d step %s%d.%02d every %u s", m_ramp.ch,
			    APP_FP2(m_ramp.to), APP_FP2(m_ramp.step), m_ramp.period_s);
	}
	if (n == 0) {
		shell_print(sh, "no overrides");
	}
	return 0;
}

/* sensor sim ramp <target> <channel> <from> <to> <step> <period_s> [type] */
static int cmd_sim_ramp(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t target, ch, type;
	float from, to, step;
	char *end;

	if (parse_tc(sh, argv, argc > 7 ? argv[7] : NULL, &target, &ch, &type) ||
	    parse_float(sh, argv[3], &from) || parse_float(sh, argv[4], &to) ||
	    parse_float(sh, argv[5], &step)) {
		return -EINVAL;
	}
	unsigned long period = strtoul(argv[6], &end, 10);

	if (*end || period == 0 || step == 0.0f) {
		shell_error(sh, "step and period_s must be non-zero");
		return -EINVAL;
	}
	ramp_stop();
	m_ramp.target = target;
	m_ramp.ch = ch;
	m_ramp.type = type;
	m_ramp.cur = from;
	m_ramp.to = to;
	m_ramp.step = step;
	m_ramp.period_s = (uint32_t)period;
	sim_store(target, ch, from, type);
	k_work_schedule(&m_ramp_work, K_SECONDS(period));
	shell_print(sh, "ramp started at %s%d.%02d", APP_FP2(from));
	return 0;
}

/* sensor sim edge <hall-left|hall-right|input-a|input-b|pir|accel> <0|1|off> */
static int cmd_sim_edge(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	const char *src = argv[1];
	int level;

	if (strcmp(argv[2], "off") == 0) {
		level = -1;
	} else if (strcmp(argv[2], "0") == 0 || strcmp(argv[2], "1") == 0) {
		level = argv[2][0] - '0';
	} else {
		shell_error(sh, "level must be 0, 1 or off");
		return -EINVAL;
	}

	if (strcmp(src, "hall-left") == 0 || strcmp(src, "hall-right") == 0) {
		app_hall_sim_set(src[5] == 'l', level);
	} else if (strcmp(src, "input-a") == 0 || strcmp(src, "input-b") == 0) {
		app_input_sim_set(src[6] == 'a', level);
	} else if (strcmp(src, "pir") == 0 || strcmp(src, "accel") == 0) {
		if (level != 1) {
			shell_error(sh, "%s is momentary: only 1", src);
			return -EINVAL;
		}
		app_sensor_sim_motion(src[0] == 'p' ? APP_SENSOR_CH_MOTHERBOARD_PIR_MOTION
						    : APP_SENSOR_CH_MOTHERBOARD_ACCEL_MOTION);
	} else {
		shell_error(sh, "unknown source: %s", src);
		return -EINVAL;
	}
	shell_print(sh, "edge %s %s", src, argv[2]);
	return 0;
}

/* Hooked into `sensor` (app_alarm.c) as `sensor sim`. */
static const struct shell_static_entry m_sensor_sim_entries[] = {
	SHELL_CMD_ARG(set, NULL, "<mb|s1..s4> <channel> <value> [type]", cmd_sim_set, 4, 1),
	SHELL_CMD_ARG(clear, NULL, "[<target> [<channel>] | all]", cmd_sim_clear, 1, 2),
	SHELL_CMD_ARG(list, NULL, "List overrides.", cmd_sim_list, 1, 0),
	SHELL_CMD_ARG(absent, NULL, "<s1..s4> | <target> <channel>", cmd_sim_absent, 2, 1),
	SHELL_CMD_ARG(ramp, NULL, "<target> <channel> <from> <to> <step> <period_s> [type]",
		      cmd_sim_ramp, 7, 1),
	SHELL_CMD_ARG(edge, NULL,
		      "<hall-left|hall-right|input-a|input-b|pir|accel> <0|1|off>",
		      cmd_sim_edge, 3, 0),
	SHELL_SUBCMD_SET_END};

const union shell_cmd_entry app_sensor_sim_shell_cmds = {.entry = m_sensor_sim_entries};

#endif /* defined(CONFIG_SHELL) && defined(CONFIG_APP_SENSOR_SIM) */
