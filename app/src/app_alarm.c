/*
 * Copyright (c) 2025-2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_alarm.h"
#include "app_counters.h"
#include "app_alarm_rules.h"
#include "app_buzzer.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_eventlog.h"
#include "app_hall.h"
#include "app_input.h"
#include "app_log.h"
#include "app_sensor.h"
#include "app_w1_slots.h"

/* Zephyr includes */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(app_alarm, LOG_LEVEL_DBG);

/* No-data watchdog: a motherboard liveness channel (app_sensor_types.yaml) of an
 * enabled sensor, a 1-Wire part or a whole 1-Wire device that reads NaN
 * continuously for this long is reported as stopped (a no_data AlarmEvent).
 * Drivers already retry transient I2C/1-Wire errors, and app_sensor keeps the
 * previous onboard value over one failed sweep (APP_SENSOR_MISS_HOLD, #485 S2),
 * so a NaN here is a confirmed read failure. A NaN lasts at least one sample
 * interval (>= 5 s), so this window does not filter a missed sample by itself;
 * it only spaces the alarm from the failing sweep. */
#define APP_ALARM_NO_DATA_S  5
#define APP_ALARM_NO_DATA_MS (APP_ALARM_NO_DATA_S * MSEC_PER_SEC)

/* Low-battery watchdog (#210): raise battery_low (slot 0, channel
 * battery-voltage) when the supply drops below the configurable `battery_level`
 * threshold (config in mV, default 2400 — Li cells discharge non-linearly so the
 * warning level is left to the integrator) and clear it once it recovers past
 * the hysteresis band. Bench-measured min operating voltage is ~1.3 V (the node
 * wedges silently below that and only a power-cycle recovers it), so the
 * default 2.4 V warns the backend with margin to spare. */
#define APP_ALARM_BATTERY_HYST_V 0.3f /* fixed: recover above threshold + 0.3 V (anti-chatter) */

/* #601 boot snapshot: built-in latches live in RAM, so a condition open before
 * a reboot is found again after it. An activation within the time every
 * watchdog needs to see a condition after boot (two sample sweeps for the
 * missed-sweep hold + the no-data window + margin) is flagged AlarmEvent.boot. */
#define APP_ALARM_BOOT_MARGIN_MS 5000

/* Wire enum values (AlarmEvent.Edge). The type (what fired) is enum
 * app_alarm_type, generated from app_alarm_types.yaml. */
#define ALARM_EDGE_ACT   0
#define ALARM_EDGE_DEACT 1

/* ---- per-rule runtime state, keyed 1:1 on the rule index ----------------
 * m_rt[idx] is the runtime latch for rule idx. The rule is snapshotted
 * (last_rule) so a rule that is cleared or edited resets its latch and the
 * deactivate edge still names the old target (see rt_sync). Two rules on one
 * channel latch independently. */

struct rstate {
	bool used;
	bool active;  /* alarm latched */
	uint8_t type; /* threshold: which bound latched (APP_ALARM_TYPE_LOW/HIGH) for deactivate */
	uint8_t prev_state; /* STATE: last digital level seen */
	bool have_prev_state;
	uint32_t prev_count; /* COUNT: baseline counter at window start */
	bool have_prev_count;
	int64_t count_window_start; /* COUNT: start of the current window (dwell or interval_report,
				       #195/#498) */
	int64_t oneshot_expiry;     /* STATE edge / momentary one-shot: auto-clear time (0 =
				       none) */
	int64_t confirm_deadline;   /* STATE dwell-before-activation / stillness deadline (#348,
				       #498, 0 = none) */
	struct app_alarm_rule last_rule; /* full rule snapshot as of the last rt_sync() reset, so an
					  * edit that only changes e.g. lo/hi/dwell/enabled/
					  * from_state/to_state is still detected and resets the
					  * latch below; also the target of its deactivate edge. */
};

static struct rstate m_rt[APP_ALARM_RULE_COUNT];
static app_alarm_event_cb m_event_cb;
static void *m_event_cb_user_data;

/* #397: per-alarm active bitmask as of the last app_alarm_poll() + monotonic
 * activation sequence (bumped once per poll that latched a NEW alarm). Both
 * written by app_alarm_poll() under m_lock and exposed read-only via
 * app_alarm_active_mask()/app_alarm_activation_seq(). */
static uint32_t m_active_mask;
static uint32_t m_activation_seq;
/* S-1 (#552): rules that fired an activation edge since the last poll. A one-shot
 * edge (or a PIR/accel hold shorter than the poll) is already cleared again when
 * the poll builds active_mask, so the poll ORs these in once to drive the
 * buzzer / red LED and the activation sequence. Written under m_lock. */
static uint32_t m_edge_bits;

K_MUTEX_DEFINE(m_lock);

static void alarm_collect(uint8_t idx, const struct app_alarm_rule *rule, bool active, uint8_t type,
			  bool has_value, int32_t value);

/* Type of the deactivate edge of a latched rule: a threshold latch carries the
 * bound it latched (LOW/HIGH); STATE and RATE latches never set rt->type and
 * fire as TRIGGER (#485 S6), so their deactivate edge must say TRIGGER too. */
static uint8_t rt_edge_type(const struct rstate *rt)
{
	return rt->type != APP_ALARM_TYPE_NONE ? rt->type : APP_ALARM_TYPE_TRIGGER;
}

/* Return rule `idx`, syncing its runtime latch: an empty rule (or one that
 * changed at all since the latch was last reset — any field, e.g. a live edit
 * of lo/hi/dwell/enabled/from_state/to_state on the SAME channel) is reset.
 * Without this, an already-active/pending latch would carry over under the
 * edited rule's new parameters. Returns false for an empty rule.
 *
 * Resetting an ACTIVE latch must also emit the alarm-batch deactivate edge here:
 * this reset runs before the eval_* dispatch, so eval_threshold()/eval_state()'s
 * own !rule->enabled deactivate branches can never see the pre-reset latch for
 * the disable/clear/edit transition — without this, a backend pairing
 * activate/deactivate edges is left with a dangling activate. Runs under m_lock
 * (recursive), so the nested alarm_collect() re-lock is fine. */
static bool rt_sync(uint8_t idx, struct app_alarm_rule *out, bool *should_send)
{
	struct rstate *rt = &m_rt[idx];

	if (!app_alarm_rules_get(idx, out)) {
		if (rt->used) {
			if (rt->active) {
				alarm_collect(idx, &rt->last_rule, false, rt_edge_type(rt), false,
					      0);
				*should_send = true;
			}
			*rt = (struct rstate){0};
		}
		return false;
	}
	if (!rt->used || memcmp(&rt->last_rule, out, sizeof(*out)) != 0) {
		if (rt->active) {
			alarm_collect(idx, &rt->last_rule, false, rt_edge_type(rt), false, 0);
			*should_send = true;
		}
		*rt = (struct rstate){.used = true, .last_rule = *out};
	}
	return true;
}

/* rt_sync() + the inert check (#430): a stale rule, or a motherboard rule
 * whose capability is off, is evaluated as disabled, so a latched alarm emits
 * its deactivate edge and nothing new fires. */
static bool rt_sync_armed(uint8_t idx, struct app_alarm_rule *out, bool *should_send)
{
	if (!rt_sync(idx, out, should_send)) {
		return false;
	}
	if (!app_alarm_rule_armed(out)) {
		out->enabled = 0;
	}
	return true;
}

/* Per-rule dwell/hold duration in ms (#348): `dwell` is a plain duration in
 * seconds for every kind that uses a timer (STATE edge confirm+hold, STATE
 * level dwell-before-activate, momentary-source hold/re-arm, RATE hold/re-arm).
 * THRESHOLD uses `dwell` as a value deadband instead (eval_threshold()). Negative/NaN clamps to 0
 * (immediate — never widens a window from garbage data). */
static inline int64_t rule_hold_ms(const struct app_alarm_rule *rule)
{
	float s = rule->dwell;
	if (!(s >= 0.0f)) {
		s = 0.0f;
	}
	/* Clamp to ~49 days and convert via uint32: a float -> int64 cast pulls
	 * the soft-double helpers into the image (~1.4 kB). */
	if (s > 4.0e6f) {
		s = 4.0e6f;
	}
	return (int64_t)(uint32_t)(s * 1000.0f);
}

#if defined(CONFIG_APP_BUZZER)
/* #397: melody replay interval per alarm_buzzer_mode while any alarm stays
 * active. 0 = play once per new activation. RESERVED_6/7 fall back to NORMAL
 * until a future firmware assigns them their own behavior. */
static uint16_t alarm_buzzer_repeat_s(enum app_config_alarm_buzzer_mode mode)
{
	switch (mode) {
	case APP_CONFIG_ALARM_BUZZER_MODE_ONCE:
		return 0;
	case APP_CONFIG_ALARM_BUZZER_MODE_SLOW:
		return 120;
	case APP_CONFIG_ALARM_BUZZER_MODE_FAST:
		return 10;
	case APP_CONFIG_ALARM_BUZZER_MODE_CONTINUOUS:
		return 1;
	case APP_CONFIG_ALARM_BUZZER_MODE_NORMAL:
	default:
		return 30;
	}
}

/* #397: drive the local buzzer as an audible alarm indicator off the central
 * activation-edge detection in app_alarm_poll() (new_bits / all_cleared come
 * from the per-alarm active bitmask — covering every alarm type, unlike
 * app_alarm_event()'s per-source callback, which only sees raw GPIO edges).
 * Every non-off mode replays the melody whenever a NEW bit appears — even
 * while other alarms are already active — which also restarts the mode's
 * repeat cycle; the modes differ only in the replay interval
 * (alarm_buzzer_repeat_s above). Once the last bit clears, stop immediately.
 * new_bits is non-zero only in the one poll where an alarm actually latched,
 * so enabling the buzzer mid-alarm never fires a spurious start. */
static void alarm_buzzer_sync(uint32_t new_bits, bool latched, bool all_cleared)
{
	if (!app_sensor_gpio_buzzer()) {
		return;
	}

	if (all_cleared &&
	    (new_bits == 0 || g_app_config.alarm_buzzer_mode == APP_CONFIG_ALARM_BUZZER_MODE_OFF)) {
		/* Sent regardless of mode: covers a mode switched to off (or a
		 * repeat cycle from a previous mode) while the alarm was active. */
		app_buzzer_play_repeating(APP_BUZZER_KIND_STOP, 0);
		return;
	}

	if (new_bits == 0 || g_app_config.alarm_buzzer_mode == APP_CONFIG_ALARM_BUZZER_MODE_OFF) {
		return;
	}

	/* No special arbitration against a concurrent remote buzzer_play: the
	 * melody engine's single-slot queue already wakes a getter (idle or
	 * mid repeat-wait) immediately on any new request ("newest replaces
	 * not-yet-started"), so this naturally preempts an unrelated melody. A
	 * later deactivation's STOP can also silence an unrelated queued remote
	 * melody — symmetric trade-off, not worth extra source-tracking. */
	/* S-1 (#552): an edge that is no longer latched (one-shot / short hold)
	 * plays once — nothing would ever clear a repeat cycle for it. */
	app_buzzer_play_repeating(APP_BUZZER_KIND_ALARM,
				  latched ? alarm_buzzer_repeat_s(g_app_config.alarm_buzzer_mode)
					  : 0);
}
#else
/* #395: buzzer not built into this FW — alarm indication over the buzzer is a
 * no-op (the alarm engine itself, uplinks and the active mask are unaffected). */
static void alarm_buzzer_sync(uint32_t new_bits, bool latched, bool all_cleared)
{
	ARG_UNUSED(new_bits);
	ARG_UNUSED(latched);
	ARG_UNUSED(all_cleared);
}
#endif /* defined(CONFIG_APP_BUZZER) */

/* #597 alarm log: every edge (rule, watchdog) is an event of the alarm log,
 * which numbers, stores and sends it (fPort 3, alarm_send_count /
 * alarm_send_interval). `at` = uptime of the edge in ms (0 = now). */
static void alarm_queue_at(struct app_cmd_alarm_event ev, int64_t at)
{
	int64_t now = k_uptime_get();

	if (at <= 0 || at > now) {
		at = now;
	}
	app_eventlog_add(&ev, at);
}

void app_alarm_flush_held(void)
{
	app_eventlog_kick();
}

bool app_alarm_flush_pending(void)
{
	return app_eventlog_flush_pending();
}

static void alarm_queue(struct app_cmd_alarm_event ev)
{
	alarm_queue_at(ev, 0);
}

/* Wire value of a reading on channel `c`: the physical value × its wire scale
 * (app_sensor_types.yaml, #430). */
static int32_t alarm_scale(const struct app_sensor_channel *c, float v)
{
	return (int32_t)lroundf(v * (c != NULL ? c->wire_scale : 1.0f));
}

static int32_t rule_scale(const struct app_alarm_rule *rule, float v)
{
	return alarm_scale(app_alarm_rule_channel(rule), v);
}

/* Rule edge stamped at uptime `at` (ms, 0 = now). */
static void alarm_collect_at(uint8_t idx, const struct app_alarm_rule *rule, bool active,
			     uint8_t type, bool has_value, int32_t value, int64_t at)
{
	if (active && idx < APP_ALARM_RULE_COUNT) {
		m_edge_bits |= BIT(idx);
	}

	struct app_cmd_alarm_event ev = {
		.rule = idx,
		.slot = rule->slot,
		.channel = rule->channel,
		.edge = active ? ALARM_EDGE_ACT : ALARM_EDGE_DEACT,
		.type = type,
		.sensor_type = rule->sensor_type,
		.has_value = has_value,
		.value = value,
		.rel_s = 0,
	};
	alarm_queue_at(ev, at);
}

static void alarm_collect(uint8_t idx, const struct app_alarm_rule *rule, bool active, uint8_t type,
			  bool has_value, int32_t value)
{
	alarm_collect_at(idx, rule, active, type, has_value, value, 0);
}

/* ---- built-in (system) alarms, #601 -------------------------------------
 * One latch per (type, slot, channel), kept in a table shared by every
 * built-in type. The flags (LED / buzzer / status bit) come from the registry
 * (app_alarm_types.yaml). Written under m_lock. */

static const struct app_alarm_type_desc m_type_desc[APP_ALARM_TYPE_COUNT] =
	APP_ALARM_TYPE_DESC_INIT;

/* Packed (7 B): the table holds APP_ALARM_WATCHDOG_MAX entries and the release
 * image sits at the RAM headroom floor. */
struct sys_latch {
	uint8_t type: 4; /* APP_ALARM_TYPE_NONE = free */
	uint8_t slot: 4;
	uint8_t channel;
	uint8_t sensor_type;
	int32_t value; /* activation value (APP_SYSALARM_NO_VALUE = none) */
} __packed;

BUILD_ASSERT(APP_ALARM_TYPE_COUNT <= 16 && APP_ALARM_SLOT_MAX < 16,
	     "sys_latch type/slot bit-fields too narrow");

static struct sys_latch m_sys[APP_ALARM_WATCHDOG_MAX];
/* One-shot types: uptime (s) until which the status bit stays set. */
static uint32_t m_sys_hold_until[APP_ALARM_TYPE_COUNT];
/* active_mask bits of built-in alarms that activated since the last poll (see
 * ALARM_MASK_SYS_*): a latch that is new while another of its bit is already
 * set still replays the buzzer, and a short one still blinks the LED. */
static uint32_t m_sys_new;

/* #397 active-mask bits above the rules: any latched built-in alarm with LED +
 * buzzer, and any with LED only. */
#define ALARM_MASK_SYS_BUZZER BIT(APP_ALARM_RULE_COUNT)
#define ALARM_MASK_SYS_LED    BIT(APP_ALARM_RULE_COUNT + 1)

static uint32_t sys_mask_bit(uint8_t type)
{
	uint8_t f = m_type_desc[type].flags;

	if (!(f & APP_ALARM_F_LED)) {
		return 0;
	}
	return (f & APP_ALARM_F_BUZZER) ? ALARM_MASK_SYS_BUZZER : ALARM_MASK_SYS_LED;
}

static void sys_queue(uint8_t type, uint8_t slot, uint8_t channel, uint8_t sensor_type, bool active,
		      int32_t value, bool boot)
{
	struct app_cmd_alarm_event ev = {
		.rule = m_type_desc[type].rule,
		.slot = slot,
		.channel = channel,
		.edge = active ? ALARM_EDGE_ACT : ALARM_EDGE_DEACT,
		.type = type,
		.sensor_type = sensor_type,
		.has_value = value != APP_SYSALARM_NO_VALUE,
		.value = value != APP_SYSALARM_NO_VALUE ? value : 0,
		.boot = boot,
	};
	alarm_queue(ev);
}

static bool sys_in_boot_window(void)
{
	return k_uptime_get() < (int64_t)g_app_config.interval_sample * 2 * MSEC_PER_SEC +
					APP_ALARM_NO_DATA_MS + APP_ALARM_BOOT_MARGIN_MS;
}

static struct sys_latch *sys_find(uint8_t type, uint8_t slot, uint8_t channel)
{
	for (size_t i = 0; i < ARRAY_SIZE(m_sys); i++) {
		if (m_sys[i].type == type && m_sys[i].slot == slot && m_sys[i].channel == channel) {
			return &m_sys[i];
		}
	}
	return NULL;
}

/* app_sysalarm_set() with an explicit sensor type (the one the slot was armed
 * for). Returns true when an edge was emitted. */
static bool sysalarm_set(uint8_t type, uint8_t slot, uint8_t channel, uint8_t sensor_type,
			 bool active, int32_t value)
{
	bool edge = false;

	if (type == APP_ALARM_TYPE_NONE || type >= APP_ALARM_TYPE_COUNT ||
	    !(m_type_desc[type].flags & APP_ALARM_F_LATCHED)) {
		return false;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	struct sys_latch *l = sys_find(type, slot, channel);

	if (active && l == NULL) {
		l = sys_find(APP_ALARM_TYPE_NONE, 0, 0);
		if (l == NULL) {
			/* APP_ALARM_WATCHDOG_MAX sizes the table for every latch. */
			LOG_ERR("Built-in alarm table full (type %u)", type);
		} else {
			*l = (struct sys_latch){.type = type,
						.slot = slot,
						.channel = channel,
						.sensor_type = sensor_type,
						.value = value};
			m_sys_new |= sys_mask_bit(type);
			sys_queue(type, slot, channel, sensor_type, true, value,
				  sys_in_boot_window());
			edge = true;
		}
	} else if (!active && l != NULL) {
		sys_queue(type, slot, channel, l->sensor_type, false,
			  value != APP_SYSALARM_NO_VALUE ? value : l->value, false);
		*l = (struct sys_latch){0};
		edge = true;
	}
	k_mutex_unlock(&m_lock);
	return edge;
}

/* Type whose channels a slot holds by configuration (slot 0: the motherboard). */
static uint8_t sys_slot_type(uint8_t slot)
{
	if (slot == APP_ALARM_SLOT_MB) {
		return APP_SENSOR_TYPE_MOTHERBOARD;
	}
#if defined(CONFIG_W1)
	if (slot <= APP_W1_SLOT_COUNT) {
		uint8_t t = app_w1_slot_get_expected_type(slot - 1);

		return t != APP_SENSOR_TYPE_NONE ? t : g_app_sensor_data.w1[slot - 1].type;
	}
#endif /* defined(CONFIG_W1) */
	return APP_SENSOR_TYPE_NONE;
}

void app_sysalarm_set(uint8_t type, uint8_t slot, uint8_t channel, bool active, int32_t value)
{
	(void)sysalarm_set(type, slot, channel, sys_slot_type(slot), active, value);
}

void app_sysalarm_event(uint8_t type, int32_t value)
{
	if (type == APP_ALARM_TYPE_NONE || type >= APP_ALARM_TYPE_COUNT ||
	    (m_type_desc[type].flags & APP_ALARM_F_LATCHED)) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	m_sys_new |= sys_mask_bit(type);
	m_sys_hold_until[type] = k_uptime_seconds() + m_type_desc[type].status_hold_s;
	sys_queue(type, APP_ALARM_SLOT_MB, 0, APP_SENSOR_TYPE_MOTHERBOARD, true, value, false);
	k_mutex_unlock(&m_lock);
}

/* ---- value access (slot, channel) --------------------------------------- */

/* Float reading of channel `ch` in `slot`, NaN when absent or when a 1-Wire
 * slot currently holds another type than `sensor_type`. Caller holds
 * g_app_sensor_data_lock. */
static float read_value(uint8_t slot, uint8_t ch, uint8_t sensor_type)
{
	const struct app_sensor_data *d = &g_app_sensor_data;

	if (slot == APP_ALARM_SLOT_MB) {
		return ch < APP_SENSOR_CH_MOTHERBOARD_COUNT ? d->mb.v[ch].f : NAN;
	}
	if (slot > APP_ALARM_SLOT_MAX || ch >= APP_SENSOR_W1_CH_MAX ||
	    d->w1[slot - 1].type != sensor_type) {
		return NAN;
	}
	return d->w1[slot - 1].v[ch].f;
}

/* Current counter of a RATE rule (a motherboard counter channel). Caller holds
 * the data lock. Hall and input totalizers are read live from their drivers,
 * like read_poll_state() does for their levels: the g_app_sensor_data copy is
 * refreshed only by app_sensor_sample(), so a window shorter than
 * interval_sample saw a whole tick's pulses at once and then none, and raised
 * an activate/deactivate pair per tick under a steady rate (#503). The PIR and
 * accelerometer counters are written by their event handlers and are live. */
static bool read_counter(const struct app_alarm_rule *rule, const struct app_sensor_channel *c,
			 uint32_t *out)
{
	if (rule->slot != APP_ALARM_SLOT_MB || !(c->flags & APP_SENSOR_F_COUNTER)) {
		return false;
	}
	switch (rule->channel) {
	case APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_COUNT:
	case APP_SENSOR_CH_MOTHERBOARD_HALL_RIGHT_COUNT: {
		struct app_hall_data hd;

		if (app_hall_get_data(&hd)) {
			return false;
		}
		*out = rule->channel == APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_COUNT ? hd.left_count
										  : hd.right_count;
		return true;
	}
	case APP_SENSOR_CH_MOTHERBOARD_INPUT_A_COUNT:
	case APP_SENSOR_CH_MOTHERBOARD_INPUT_B_COUNT: {
		struct app_input_data id;

		if (app_input_get_data(&id)) {
			return false;
		}
		*out = rule->channel == APP_SENSOR_CH_MOTHERBOARD_INPUT_A_COUNT ? id.input_a_count
										: id.input_b_count;
		return true;
	}
	default:
		break;
	}
	*out = g_app_sensor_data.mb.v[rule->channel].u;
	return true;
}

/* Current digital level for a STATE rule, re-sampled every app_alarm_poll (#348).
 * hall/input additionally arrive event-driven via app_alarm_event() for immediate
 * reaction (fall-through cancel, momentary fire), but a confirm/dwell armed by
 * eval_state() only gets *resolved* once its deadline elapses — which, without
 * this poll-time re-evaluation, would never happen while the level simply holds
 * steady with no further edge to re-invoke eval_state(). Feeding the unchanged
 * current level back in here every ~3s is what lets that "now >= deadline" check
 * actually run. Momentary channels (PIR / accelerometer motion) fire immediately,
 * no confirm phase, so they have no deadline to resolve this way — their only
 * timer is oneshot_expiry, already swept centrally in app_alarm_poll().
 *
 * Hall/input read their OWN live data (app_hall_get_data()/app_input_get_data()),
 * not g_app_sensor_data: that cache is only refreshed by app_sensor_sample(),
 * which runs on the interval_sample timer (started only if interval_sample != 0,
 * app_sensor.c) or a manual sample/`alarm poll` — with interval_sample == 0 (a
 * valid, common config) the hall/input state channels would stay frozen at
 * their boot-time value between app_alarm_poll() calls, silently defeating this
 * exact re-evaluation. app_hall.c/app_input.c run their own independent 100 ms
 * GPIO timer regardless of interval_sample, so their getters are always fresh.
 * Any other state channel (1-Wire tilt) reads the sensor cache. */
static bool read_poll_state(const struct app_alarm_rule *rule, const struct app_sensor_channel *c,
			    bool *out)
{
	if (c->flags & APP_SENSOR_F_MOMENTARY) {
		return false;
	}
	if (rule->slot == APP_ALARM_SLOT_MB) {
		switch (rule->channel) {
		case APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_STATE:
		case APP_SENSOR_CH_MOTHERBOARD_HALL_RIGHT_STATE: {
			struct app_hall_data hd;
			if (app_hall_get_data(&hd)) {
				return false;
			}
			*out = (rule->channel == APP_SENSOR_CH_MOTHERBOARD_HALL_LEFT_STATE)
				       ? hd.left_is_active
				       : hd.right_is_active;
			return true;
		}
		case APP_SENSOR_CH_MOTHERBOARD_INPUT_A_STATE:
		case APP_SENSOR_CH_MOTHERBOARD_INPUT_B_STATE: {
			struct app_input_data id;
			if (app_input_get_data(&id)) {
				return false;
			}
			*out = (rule->channel == APP_SENSOR_CH_MOTHERBOARD_INPUT_A_STATE)
				       ? id.input_a_is_active
				       : id.input_b_is_active;
			return true;
		}
		default:
			break;
		}
	}

	float v = read_value(rule->slot, rule->channel, rule->sensor_type);

	if (isnan(v)) {
		return false;
	}
	*out = v == 1.0f;
	return true;
}

/* ---- rule evaluation ---------------------------------------------------- */

/* Threshold rule: lo/hi are the activation limits and `dwell` is a deadband
 * (hysteresis) in the channel's own units, as in ISA-18.2 alarm deadband. The
 * rule activates immediately once the value leaves [lo, hi] and clears only
 * after it returns past the deadband: HIGH clears below hi - dwell, LOW clears
 * above lo + dwell. 0 = clear as soon as the value is back inside [lo, hi].
 *
 * Analog channels are only refreshed at interval_sample (or interval_report),
 * so a time-based dwell either confirmed nothing (dwell < interval_sample: one
 * sample decided) or only delayed the alarm; a value deadband works per sample
 * and stops the alarm flapping around a limit. Returns latched state. */
static bool eval_threshold(uint8_t idx, const struct app_alarm_rule *rule, struct rstate *rt,
			   float value, bool *should_send)
{
	if (!rule->enabled || isnan(value)) {
		if (rt->active) {
			rt->active = false;
			*should_send = true;
			alarm_collect(idx, rule, false, rt->type, false, 0);
		}
		return false;
	}

	float lo = rule->lo, hi = rule->hi;
	float db = rule->dwell >= 0.0f ? rule->dwell : 0.0f; /* NaN/negative: no deadband */

	uint8_t want_type = APP_ALARM_TYPE_NONE;
	if (value < lo) {
		want_type = APP_ALARM_TYPE_LOW;
	} else if (value > hi) {
		want_type = APP_ALARM_TYPE_HIGH;
	}

	if (rt->active) {
		if (want_type == rt->type) {
			return true;
		}
		bool cleared =
			(rt->type == APP_ALARM_TYPE_HIGH) ? value < hi - db : value > lo + db;
		if (!cleared && want_type == APP_ALARM_TYPE_NONE) {
			return true; /* inside the deadband: hold */
		}
		/* Past the deadband, or straight across to the opposite limit:
		 * clear the latched side first (the opposite side, if any,
		 * activates below in the same poll). */
		rt->active = false;
		*should_send = true;
		alarm_collect(idx, rule, false, rt->type, true, rule_scale(rule, value));
	}

	if (want_type == APP_ALARM_TYPE_NONE) {
		return false;
	}

	rt->active = true;
	rt->type = want_type;
	*should_send = true;
	alarm_collect(idx, rule, true, want_type, true, rule_scale(rule, value));
	return true;
}

/* Momentary/pulse channels (APP_SENSOR_F_MOMENTARY) only ever assert
 * (app_alarm_event(ch, true)) and never deassert, so a STATE rule's prev->cur
 * edge can be observed at most once. Handle them as a per-pulse one-shot in
 * eval_state(). */
static inline bool rule_is_momentary(const struct app_alarm_rule *rule)
{
	const struct app_sensor_channel *c = app_alarm_rule_channel(rule);

	return c != NULL && (c->flags & APP_SENSOR_F_MOMENTARY);
}

/* Momentary level rule 0 -> 0 (#498): alarm while no event came for `dwell`. */
static inline bool rule_is_stillness(const struct app_alarm_rule *rule)
{
	return rule->from_state == 0 && rule->to_state == 0;
}

/* STATE rule: from/to over a digital level (#348). from != to is an edge: the
 * raw from->to transition arms a confirm dwell (`dwell` seconds, continuously
 * at to_state) before it fires, then the SAME duration holds the alarm active
 * (auto-clear, no deactivate event) before it can re-arm — one field driving
 * both the pre-fire debounce and the post-fire hold. from == to is a level:
 * active while cur == to, gated by the same confirm dwell before activating;
 * deactivation is immediate once cur != to (see eval_threshold: no reason to
 * delay clearing). `dwell` == 0 keeps the pre-#348 immediate behavior throughout. */
static void eval_state(uint8_t idx, const struct app_alarm_rule *rule, struct rstate *rt, bool cur,
		       bool *should_send)
{
	bool is_edge = (rule->from_state != rule->to_state);
	uint8_t cur_lvl = cur ? 1 : 0;
	int64_t hold_ms = rule_hold_ms(rule);

	if (!rule->enabled) {
		if (rt->active) {
			rt->active = false;
			rt->oneshot_expiry = 0;
			*should_send = true;
			alarm_collect(idx, rule, false, APP_ALARM_TYPE_TRIGGER, true, 0);
		}
		rt->confirm_deadline = 0;
		rt->have_prev_state = true;
		rt->prev_state = cur_lvl;
		return;
	}

	if (rule_is_momentary(rule) && rule_is_stillness(rule)) {
		/* 0 -> 0 (#498): stillness state. Every event restarts the `dwell`
		 * quiet deadline (confirm_deadline) and ends an active stillness alarm
		 * ("moving again", sent). The activation ("stopped") is raised by the
		 * sweep in app_alarm_poll() once the deadline passes with no event. */
		if (cur) {
			rt->confirm_deadline = k_uptime_get() + hold_ms;
			if (rt->active) {
				rt->active = false;
				*should_send = true;
				alarm_collect(idx, rule, false, APP_ALARM_TYPE_TRIGGER, true, 1);
			}
		}
		rt->have_prev_state = true;
		rt->prev_state = cur_lvl;
		return;
	}

	if (rule_is_momentary(rule)) {
		/* Pulse channel (PIR / accelerometer): each asserted event is a
		 * discrete, already-debounced trigger (nothing to dwell-confirm).
		 *  - edge rule (from != to): fire immediately, then hold for `dwell`
		 *    seconds, suppressing further fires; the hold ends silently.
		 *  - level rule 1 -> 1 (#498): motion state. The first event
		 *    fires ("motion started"), every further event restarts the
		 *    `dwell` quiet window, and the deactivation ("motion ended") is
		 *    sent once `dwell` passes with no event — here or in the central
		 *    sweep of app_alarm_poll(). */
		/* Expire a lapsed window here too, in the event path, not only in the
		 * 3 s app_alarm_poll: otherwise a hold shorter than the poll cadence is
		 * silently clamped to it (#267). */
		if (rt->active && rt->oneshot_expiry != 0 && k_uptime_get() >= rt->oneshot_expiry) {
			rt->active = false;
			int64_t last = rt->oneshot_expiry - hold_ms;

			rt->oneshot_expiry = 0;
			if (!is_edge) {
				/* "Motion ended" at the last event, not when the quiet
				 * window ran out. */
				*should_send = true;
				alarm_collect_at(idx, rule, false, APP_ALARM_TYPE_TRIGGER, true, 0,
						 last);
			}
		}
		if (cur && !rt->active) {
			rt->active = true;
			rt->oneshot_expiry = k_uptime_get() + hold_ms;
			*should_send = true;
			alarm_collect(idx, rule, true, APP_ALARM_TYPE_TRIGGER, true, cur_lvl);
		} else if (cur && !is_edge) {
			rt->oneshot_expiry = k_uptime_get() + hold_ms;
		}
		rt->have_prev_state = true;
		rt->prev_state = cur_lvl;
		return;
	}

	if (is_edge) {
		bool raw_transition = rt->have_prev_state && rt->prev_state == rule->from_state &&
				      cur_lvl == rule->to_state;

		if (raw_transition && rt->confirm_deadline == 0) {
			if (hold_ms <= 0) {
				rt->active = true;
				rt->oneshot_expiry = k_uptime_get();
				*should_send = true;
				alarm_collect(idx, rule, true, APP_ALARM_TYPE_TRIGGER, true,
					      cur_lvl);
			} else {
				rt->confirm_deadline = k_uptime_get() + hold_ms;
			}
		} else if (rt->confirm_deadline != 0 && cur_lvl != rule->to_state) {
			/* Reverted before the dwell elapsed: not a real transition. */
			rt->confirm_deadline = 0;
		} else if (rt->confirm_deadline != 0 && k_uptime_get() >= rt->confirm_deadline) {
			rt->confirm_deadline = 0;
			rt->active = true;
			rt->oneshot_expiry = k_uptime_get() + hold_ms;
			*should_send = true;
			alarm_collect(idx, rule, true, APP_ALARM_TYPE_TRIGGER, true, cur_lvl);
		}
	} else {
		/* Level: active while cur == to, gated by the same confirm dwell. */
		bool want = (cur_lvl == rule->to_state);

		if (!want) {
			rt->confirm_deadline = 0;
			if (rt->active) {
				rt->active = false;
				*should_send = true;
				alarm_collect(idx, rule, false, APP_ALARM_TYPE_TRIGGER, true,
					      cur_lvl);
			}
		} else if (!rt->active) {
			if (hold_ms <= 0) {
				rt->active = true;
				*should_send = true;
				alarm_collect(idx, rule, true, APP_ALARM_TYPE_TRIGGER, true,
					      cur_lvl);
			} else if (rt->confirm_deadline == 0) {
				rt->confirm_deadline = k_uptime_get() + hold_ms;
			} else if (k_uptime_get() >= rt->confirm_deadline) {
				rt->confirm_deadline = 0;
				rt->active = true;
				*should_send = true;
				alarm_collect(idx, rule, true, APP_ALARM_TYPE_TRIGGER, true,
					      cur_lvl);
			}
		}
	}

	rt->have_prev_state = true;
	rt->prev_state = cur_lvl;
}

/* COUNT rate rule (#498): alarm when the counter rose by >= hi within one
 * window of `dwell` seconds (0 = interval_report, the pre-#498 window). Called on
 * the 3 s poll; the counter keeps counting in between (ISR / poll work), so the
 * window is a tumbling one from its start baseline.
 *  - inactive: fires as soon as the delta since the window start reaches hi
 *    (no wait for the window end), then a new window starts;
 *  - active: stays active (one alarm for a sustained over-limit rate) while
 *    each closed window reaches hi, and deactivates (sent) on the first closed
 *    window that falls short. */
static void eval_count(uint8_t idx, const struct app_alarm_rule *rule, struct rstate *rt,
		       uint32_t cur, bool *should_send)
{
	int64_t now = k_uptime_get();

	if (!rt->have_prev_count || !rule->enabled) {
		if (rt->active) {
			rt->active = false;
			*should_send = true;
			alarm_collect(idx, rule, false, APP_ALARM_TYPE_TRIGGER, true, (int32_t)cur);
		}
		rt->have_prev_count = true;
		rt->prev_count = cur;
		rt->count_window_start = now;
		return;
	}

	/* M-8: a counter reset (counters-reset command / totalizer wipe) drops `cur`
	 * below prev_count. The uint32 subtraction below would then wrap to ~4.29e9
	 * and fire a bogus rate alarm on a routine admin action. A decreasing counter
	 * is never a legitimate rate — re-baseline the window and skip this pass. */
	if (cur < rt->prev_count) {
		rt->prev_count = cur;
		rt->count_window_start = now;
		return;
	}

	int64_t window_ms =
		rule->dwell > 0 ? rule_hold_ms(rule) : (int64_t)g_app_config.interval_report * 1000;
	bool closed = (now - rt->count_window_start) >= window_ms;
	uint32_t delta = cur - rt->prev_count;
	/* Compare as float, not (uint32_t)hi: hi is validated to [0, UINT32_MAX]
	 * (#485 S7) and a fractional hi is no longer truncated (2.5 needs 3). */
	bool over = rule->hi > 0 && (float)delta >= rule->hi;

	if (!rt->active) {
		if (over) {
			rt->active = true;
			*should_send = true;
			alarm_collect(idx, rule, true, APP_ALARM_TYPE_TRIGGER, true, (int32_t)cur);
		} else if (!closed) {
			return; /* keep accumulating in this window */
		}
	} else {
		if (!closed) {
			return;
		}
		if (!over) {
			rt->active = false;
			*should_send = true;
			alarm_collect(idx, rule, false, APP_ALARM_TYPE_TRIGGER, true, (int32_t)cur);
		}
	}
	rt->prev_count = cur;
	rt->count_window_start = now;
}

/* ---- no-data watchdog (config-driven, independent of the rules) --------- */

/* Motherboard: every `liveness` channel (app_sensor_types.yaml, #430) of an
 * enabled sensor is watched for "stopped reporting" — SHT4x temperature /
 * humidity, pressure, illuminance (OPT3001), accelerometer orientation
 * (LIS2DH12, #601), the GP_A / GP_B analog voltage (#396) and the battery
 * monitor (L-41). Digital channels are not liveness channels — a disconnected
 * line still reads a level, it never goes NaN. Latch k is the k-th liveness
 * channel.
 *
 * 1-Wire slot: latch 0 watches the whole device — no channel at all means it
 * stopped answering (unplugged, cable cut) and raises ONE no_data alarm on
 * channel APP_SENSOR_CH_DEVICE instead of one per channel. Latch 1 + p watches
 * part (chip) p of the slot's type while the device still answers: it alarms
 * when any of its health channels (all but `health: false`) stops reporting,
 * on the part's first channel with value = bitmask of the missing channels
 * (#601). A part is only watched once it has reported since the slot was
 * armed, so a chip that is not fitted on this probe (e.g. TMP112) never
 * alarms. The device alarm suppresses the part alarms. */
#define NODATA_SLOTS (APP_ALARM_SLOT_MAX + 1)

/* 4 B per latch (APP_ALARM_NODATA_MAX of them). nan_since is uptime in seconds
 * modulo 2^16: only the age since the first NaN is used, and consecutive
 * samples are at most 86400 s apart, so a wrap can only delay a fire by one
 * sample in a ~5 s window out of 65536 s. */
struct nodata_latch {
	uint16_t nan_since; /* k_uptime_seconds() of the first NaN, truncated */
	uint8_t channel;    /* channel it reports, for the deactivate edge */
	uint8_t nan: 1;     /* NaN since nan_since */
	uint8_t active: 1;  /* no_data alarm latched (mirror of its sys latch) */
	uint8_t seen: 1;    /* 1-Wire part: reported since the slot was armed */
};

/* Flat: the motherboard latches first, then APP_ALARM_NODATA_W1_MAX per slot. */
static struct nodata_latch m_nodata[APP_ALARM_NODATA_MAX];
static uint8_t m_nodata_type[NODATA_SLOTS]; /* type the latches of a slot were armed for */

static struct nodata_latch *nodata_latches(uint8_t slot, int *n)
{
	if (slot == APP_ALARM_SLOT_MB) {
		*n = APP_ALARM_NODATA_MB_MAX;
		return &m_nodata[0];
	}
	*n = APP_ALARM_NODATA_W1_MAX;
	return &m_nodata[APP_ALARM_NODATA_MB_MAX + (slot - 1) * APP_ALARM_NODATA_W1_MAX];
}

static bool m_battery_low_active; /* low-battery watchdog latched (#210) */

/* Sensor-mismatch watchdog (#430), one state per 1-Wire slot. */
#define MISMATCH_COUNT APP_W1_SLOT_COUNT
static bool m_mismatch_active[MISMATCH_COUNT];

/* Is 1-Wire slot `s` in mismatch under the current config? */
static bool mismatch_now(int s)
{
#if defined(CONFIG_W1)
	return g_app_config.cap_w1_sensors &&
	       app_w1_slot_get_state(s) == APP_W1_SLOT_STATE_MISMATCH;
#else
	ARG_UNUSED(s);
	return false;
#endif /* defined(CONFIG_W1) */
}

/* Type whose channels are watched in `slot` now, or NONE. */
static uint8_t nodata_slot_type(uint8_t slot)
{
	if (slot == APP_ALARM_SLOT_MB) {
		return APP_SENSOR_TYPE_MOTHERBOARD;
	}
#if defined(CONFIG_W1)
	int s = slot - 1;

	/* H-5: gate on the *configured* (persisted) ROM, not the runtime type. A
	 * probe taught to this slot but absent from the bus has runtime type EMPTY;
	 * keying on that silently dropped it from monitoring. Keying on the
	 * configured ROM keeps it monitored so its absence raises a no_data alarm.
	 * A mismatched slot reports sensor_mismatch instead (#430): one alarm, not
	 * two. */
	if (!g_app_config.cap_w1_sensors || !app_w1_slot_is_configured(s) || m_mismatch_active[s]) {
		return APP_SENSOR_TYPE_NONE;
	}
	return sys_slot_type(slot);
#else
	return APP_SENSOR_TYPE_NONE;
#endif /* defined(CONFIG_W1) */
}

/* Is liveness channel `c` of an enabled sensor expected to report now? A
 * sensor whose driver is not in this build (debug: no LIS2DH, #601) never
 * reports, so it is not watched. */
static bool nodata_channel_enabled(uint8_t ch, const struct app_sensor_channel *c)
{
	if (ch == APP_SENSOR_CH_MOTHERBOARD_ACCEL_ORIENTATION && !IS_ENABLED(CONFIG_LIS2DH)) {
		return false;
	}
	if (ch == APP_SENSOR_CH_MOTHERBOARD_ILLUMINANCE && !IS_ENABLED(CONFIG_OPT3001)) {
		return false;
	}
	return app_sensor_channel_cap_on(c);
}

/* Drop latch `l` of `slot`, emitting the deactivate edge of a latched alarm
 * (M-7) — otherwise the backend keeps a no_data alarm open forever on a sensor
 * the operator deliberately turned off, needing a manual clear. */
static void nodata_reset(uint8_t slot, struct nodata_latch *l, bool *should_send)
{
	if (l->active) {
		*should_send |= sysalarm_set(APP_ALARM_TYPE_NO_DATA, slot, l->channel, 0, false,
					     APP_SYSALARM_NO_VALUE);
	}
	l->nan = false;
	l->active = false;
	l->seen = false;
}

/* Advance latch `l` of `slot` by one sample; `ok` = its input reported. Fires
 * once the input has been missing for APP_ALARM_NO_DATA_MS; `value` = the
 * activation's value (part: missing channel mask) or APP_SYSALARM_NO_VALUE. */
static void nodata_step(uint8_t slot, uint8_t type, struct nodata_latch *l, bool ok, uint32_t now,
			int32_t value, bool *should_send)
{
	if (ok) {
		l->nan = false;
		if (l->active) {
			l->active = false;
			*should_send |= sysalarm_set(APP_ALARM_TYPE_NO_DATA, slot, l->channel, type,
						     false, APP_SYSALARM_NO_VALUE); /* recovered */
		}
		return;
	}

	/* Missing: arm / age the timer; fire once it has been missing long enough. */
	if (!l->nan) {
		l->nan = true;
		l->nan_since = (uint16_t)now;
	}
	if (!l->active && (uint16_t)(now - l->nan_since) >= APP_ALARM_NO_DATA_S) {
		l->active = true;
		*should_send |=
			sysalarm_set(APP_ALARM_TYPE_NO_DATA, slot, l->channel, type, true, value);
	}
}

/* Sensor-mismatch watchdog (#430): an ACTIVATE edge when a slot goes into
 * mismatch (rebind at boot or after a scan / teach), a DEACTIVATE edge when it
 * leaves it (the right type is back, the slot is re-taught or cleared, or
 * cap_w1_sensors is turned off). sensor_type = the expected type, value = the
 * detected type, no channel. Runs before nodata_poll(), which skips a
 * mismatched slot. Caller holds g_app_sensor_data_lock. */
static void mismatch_poll(bool *should_send)
{
	for (int s = 0; s < MISMATCH_COUNT; s++) {
		bool mm = mismatch_now(s);

		if (mm == m_mismatch_active[s]) {
			continue;
		}
		m_mismatch_active[s] = mm;
#if defined(CONFIG_W1)
		uint8_t expected = mm ? app_w1_slot_get_expected_type(s) : 0;
		int32_t detected = mm ? app_w1_slot_get_detected_type(s) : APP_SYSALARM_NO_VALUE;
#else
		uint8_t expected = 0;
		int32_t detected = APP_SYSALARM_NO_VALUE;
#endif /* defined(CONFIG_W1) */
		*should_send |= sysalarm_set(APP_ALARM_TYPE_SENSOR_MISMATCH, s + 1, 0, expected, mm,
					     detected);
	}
}

/* Motherboard: latch k = the k-th liveness channel. */
static void nodata_poll_mb(const struct app_sensor_type *t, struct nodata_latch *latch, int n,
			   uint32_t now, bool *should_send)
{
	int k = 0;

	for (uint8_t ch = 0; ch < t->channel_count; ch++) {
		const struct app_sensor_channel *c = &t->channels[ch];

		if (!(c->flags & APP_SENSOR_F_LIVENESS) || (c->flags & APP_SENSOR_F_RETIRED)) {
			continue;
		}
		if (k >= n) {
			break; /* tests/alarm_eval guards the registry against this */
		}

		struct nodata_latch *l = &latch[k++];

		l->channel = ch;
		if (!nodata_channel_enabled(ch, c)) {
			nodata_reset(APP_ALARM_SLOT_MB, l, should_send);
			continue;
		}
		nodata_step(APP_ALARM_SLOT_MB, t->id, l,
			    !isnan(read_value(APP_ALARM_SLOT_MB, ch, t->id)), now,
			    APP_SYSALARM_NO_VALUE, should_send);
	}
}

/* 1-Wire slot: latch 0 = the whole device, latch 1 + p = part p. */
static void nodata_poll_w1(uint8_t slot, const struct app_sensor_type *t,
			   struct nodata_latch *latch, int n, uint32_t now, bool *should_send)
{
	uint32_t reported = 0; /* bit ch = channel ch has a value */

	for (uint8_t ch = 0; ch < t->channel_count; ch++) {
		if (!isnan(read_value(slot, ch, t->id))) {
			reported |= BIT(ch);
		}
	}

	latch[0].channel = APP_SENSOR_CH_DEVICE;
	nodata_step(slot, t->id, &latch[0], reported != 0, now, APP_SYSALARM_NO_VALUE, should_send);

	for (uint8_t p = 0; p < t->part_count && 1 + p < n; p++) {
		struct nodata_latch *l = &latch[1 + p];
		uint32_t mask = 0;

		for (uint8_t ch = 0; ch < t->channel_count; ch++) {
			const struct app_sensor_channel *c = &t->channels[ch];

			if (c->part != p || (c->flags & APP_SENSOR_F_RETIRED)) {
				continue;
			}
			if (mask == 0) {
				l->channel = ch; /* the part's first channel */
			}
			/* A6 (#601): an informative channel (`health: false`, the
			 * LIS2DH12 tilt latch) neither fits nor fails the chip. */
			if (!(c->flags & APP_SENSOR_F_NO_HEALTH)) {
				mask |= BIT(ch);
			}
		}
		if (reported == 0) {
			/* The device alarm covers every part: hold the part latch as is
			 * (no second alarm, no false recovery) until it answers again. */
			l->nan = false;
			continue;
		}
		/* Fitted = any health channel of the part reported once; healthy =
		 * all of them report (a chip that answers for some channels only is
		 * broken). */
		if (reported & mask) {
			l->seen = true;
		}
		if (l->seen) {
			nodata_step(slot, t->id, l, (reported & mask) == mask, now,
				    (int32_t)(mask & ~reported), should_send);
		}
	}
}

/* Evaluate the no-data watchdog over every liveness channel. Caller holds
 * g_app_sensor_data_lock (read_value reads g_app_sensor_data). */
static void nodata_poll(bool *should_send)
{
	uint32_t now = (uint32_t)k_uptime_seconds();

	for (uint8_t slot = 0; slot < NODATA_SLOTS; slot++) {
		uint8_t type = nodata_slot_type(slot);
		int n;
		struct nodata_latch *latch = nodata_latches(slot, &n);

		/* A changed (or dropped) slot type re-arms every latch of the slot;
		 * latched alarms first emit their deactivate edge under the old type
		 * (kept in the sys latch). */
		if (type != m_nodata_type[slot]) {
			for (int k = 0; k < n; k++) {
				nodata_reset(slot, &latch[k], should_send);
			}
			m_nodata_type[slot] = type;
		}

		const struct app_sensor_type *t = app_sensor_type_get(type);

		if (t == NULL) {
			continue;
		}
		if (slot == APP_ALARM_SLOT_MB) {
			nodata_poll_mb(t, latch, n, now, should_send);
		} else {
			nodata_poll_w1(slot, t, latch, n, now, should_send);
		}
	}
}

/* Low-battery watchdog (#210): independent of the rules and the no-data
 * watchdog. Evaluates the motherboard battery-voltage channel (ch 20, a
 * watchdog-only channel, #430) from g_app_sensor_data (caller holds
 * g_app_sensor_data_lock) against the configurable `battery_level` threshold
 * (mV) and fires/clears battery_low with hysteresis; value = the voltage at the
 * channel's wire scale (mV). */
static void battery_poll(bool *should_send)
{
	float v = read_value(APP_ALARM_SLOT_MB, APP_SENSOR_CH_MOTHERBOARD_BATTERY_VOLTAGE,
			     APP_SENSOR_TYPE_MOTHERBOARD);
	float threshold = g_app_config.battery_level / 1000.0f; /* mV -> V */

	/* Skip until a plausible measurement exists (0/NaN before the first
	 * app_battery_measure, which would otherwise read as a false low). */
	if (!(v > 0.5f)) {
		return;
	}

	bool low =
		m_battery_low_active ? !(v > threshold + APP_ALARM_BATTERY_HYST_V) : v < threshold;

	if (low != m_battery_low_active) {
		m_battery_low_active = low;
		if (low) {
			/* #586: the cell may die before the next rate-limited save. */
			(void)app_counters_flush();
		}
		*should_send |= sysalarm_set(
			APP_ALARM_TYPE_BATTERY_LOW, APP_ALARM_SLOT_MB,
			APP_SENSOR_CH_MOTHERBOARD_BATTERY_VOLTAGE, APP_SENSOR_TYPE_MOTHERBOARD, low,
			alarm_scale(
				app_sensor_channel_get(APP_SENSOR_TYPE_MOTHERBOARD,
						       APP_SENSOR_CH_MOTHERBOARD_BATTERY_VOLTAGE),
				v));
	}
}

BUILD_ASSERT(APP_ALARM_RULE_COUNT + 2 <= 32, "alarm active mask no longer fits in uint32_t");

/* Evaluate one armed-or-inert rule against its channel. Caller holds
 * g_app_sensor_data_lock and m_lock. */
static void eval_rule(uint8_t idx, const struct app_alarm_rule *rule, bool *should_send)
{
	const struct app_sensor_channel *c = app_alarm_rule_channel(rule);
	struct rstate *rt = &m_rt[idx];

	if (c == NULL) {
		return;
	}
	switch (c->kind) {
	case APP_SENSOR_KIND_THRESHOLD:
		eval_threshold(idx, rule, rt,
			       read_value(rule->slot, rule->channel, rule->sensor_type),
			       should_send);
		break;
	case APP_SENSOR_KIND_STATE: {
		/* Non-momentary state channels are re-sampled here every poll (#348,
		 * see read_poll_state()) so an armed confirm/dwell deadline gets
		 * resolved even without a fresh edge; momentary ones are event-only.
		 * An inert rule whose level can no longer be read (a stale 1-Wire
		 * rule) still runs eval_state() with the last level so a latched
		 * level alarm deactivates; a momentary one-shot just expires. */
		bool st = rt->prev_state != 0;
		bool drop = !rule->enabled && rt->active && !(c->flags & APP_SENSOR_F_MOMENTARY);

		if (read_poll_state(rule, c, &st) || drop) {
			eval_state(idx, rule, rt, st, should_send);
		}
		break;
	}
	case APP_SENSOR_KIND_RATE: {
		uint32_t cnt;
		if (read_counter(rule, c, &cnt)) {
			eval_count(idx, rule, rt, cnt, should_send);
		}
		break;
	}
	default:
		break;
	}
}

bool app_alarm_poll(void)
{
	bool should_send = false;
	uint32_t active_mask = 0;
	int64_t now = k_uptime_get();

	/* m_rt[] is shared with app_alarm_event() (system WQ / PIR thread); hold
	 * m_lock across the whole evaluation + latch sweep so a concurrent event
	 * can't tear an m_rt entry (#185). Lock order is always
	 * g_app_sensor_data_lock -> m_lock; m_lock is recursive, so the nested
	 * alarm_collect() re-lock inside eval_* is fine. */
	k_mutex_lock(&g_app_sensor_data_lock, K_FOREVER);
	k_mutex_lock(&m_lock, K_FOREVER);

	for (uint8_t idx = 0; idx < APP_ALARM_RULE_COUNT; idx++) {
		struct app_alarm_rule rule;

		if (rt_sync_armed(idx, &rule, &should_send)) {
			eval_rule(idx, &rule, &should_send);
		}
	}

	/* No-data watchdog over every liveness channel (independent of the rules
	 * above). Same lock — it reads g_app_sensor_data too, so it must run before
	 * the sensor-data lock is dropped (#205). The mismatch watchdog runs first:
	 * a mismatched slot suppresses its no-data alarm. */
	mismatch_poll(&should_send);
	nodata_poll(&should_send);

	/* Low-battery watchdog (#210). Reads the battery-voltage channel, so it must
	 * also run before the sensor-data lock is dropped. */
	battery_poll(&should_send);

	/* A latched built-in alarm with an LED also counts as "active", so the main
	 * loop lights the red LED (blinks every BLINK_INTERVAL_SECONDS) until it
	 * clears (#211). Collected into the mask (#397); a NEW one is told apart
	 * from one already sounding by m_sys_new. */
	for (size_t i = 0; i < ARRAY_SIZE(m_sys); i++) {
		if (m_sys[i].type != APP_ALARM_TYPE_NONE) {
			active_mask |= sys_mask_bit(m_sys[i].type);
		}
	}

	/* Sensor data no longer needed; keep m_lock for the latch sweep (#185). */
	k_mutex_unlock(&g_app_sensor_data_lock);

	/* Expire one-shot latches and collect "any active". */
	for (int i = 0; i < APP_ALARM_RULE_COUNT; i++) {
		if (!m_rt[i].used) {
			continue;
		}
		/* Stillness (0 -> 0 momentary, #498): arm the quiet deadline on first
		 * sight, raise "stopped" once it passes with no event. Only while the
		 * rule is armed: last_rule keeps the stored `enabled`, so a rule whose
		 * capability is off (no PIR / accelerometer, so no event ever comes)
		 * would otherwise latch "stopped" once per boot and never clear (#503). */
		if (app_alarm_rule_armed(&m_rt[i].last_rule) &&
		    rule_is_momentary(&m_rt[i].last_rule) &&
		    rule_is_stillness(&m_rt[i].last_rule) && !m_rt[i].active) {
			if (m_rt[i].confirm_deadline == 0) {
				m_rt[i].confirm_deadline = now + rule_hold_ms(&m_rt[i].last_rule);
			} else if (now >= m_rt[i].confirm_deadline) {
				m_rt[i].confirm_deadline = 0;
				m_rt[i].active = true;
				should_send = true;
				alarm_collect(i, &m_rt[i].last_rule, true, APP_ALARM_TYPE_TRIGGER,
					      true, 0);
			}
		}
		if (m_rt[i].oneshot_expiry != 0 && now >= m_rt[i].oneshot_expiry) {
			const struct app_alarm_rule *lr = &m_rt[i].last_rule;

			/* A momentary level rule's quiet window elapsed: "motion ended"
			 * is reported (#498); every other hold ends silently. */
			if (m_rt[i].active && rule_is_momentary(lr) && lr->from_state == 1 &&
			    lr->to_state == 1) {
				should_send = true;
				alarm_collect_at(i, lr, false, APP_ALARM_TYPE_TRIGGER, true, 0,
						 m_rt[i].oneshot_expiry - rule_hold_ms(lr));
			}
			m_rt[i].active = false;
			m_rt[i].oneshot_expiry = 0;
		}
		if (m_rt[i].active) {
			active_mask |= BIT(i);
		}
	}

	/* #397: central activation-edge detection over the finished mask, under
	 * the same m_lock the readers (app_alarm_active_mask/activation_seq)
	 * take — a new bit bumps the sequence exactly once per poll. */
	uint32_t edges = m_edge_bits;
	uint32_t sys_new = m_sys_new;

	m_edge_bits = 0;
	m_sys_new = 0;
	edges |= sys_new;
	uint32_t new_bits = ((active_mask | edges) & ~m_active_mask) | sys_new;
	bool latched = (new_bits & active_mask) != 0;
	bool all_cleared = active_mask == 0 && m_active_mask != 0;

	m_active_mask = active_mask;
	if (new_bits != 0) {
		m_activation_seq++;
	}
	k_mutex_unlock(&m_lock);

	ARG_UNUSED(should_send); /* the alarm log sends the edges (#597) */

	/* LED-only built-in alarms stay silent. */
	alarm_buzzer_sync(new_bits & ~ALARM_MASK_SYS_LED, latched, all_cleared);

	/* An edge fired since the last poll counts once, so the red LED blinks. */
	return (active_mask | edges) != 0;
}

uint32_t app_alarm_active_mask(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	uint32_t mask = m_active_mask;
	k_mutex_unlock(&m_lock);
	return mask;
}

uint32_t app_alarm_activation_seq(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	uint32_t seq = m_activation_seq;
	k_mutex_unlock(&m_lock);
	return seq;
}

void app_alarm_event(uint8_t channel, bool active)
{
	/* Discrete edge → every STATE rule on this motherboard channel (several
	 * rules may target it, e.g. an edge rule and a level rule). */
	app_alarm_event_cb cb;
	void *user_data;
	bool should_send = false;

	/* Evaluate under m_lock so m_rt[] is not torn against app_alarm_poll() or
	 * another event on a different thread (#185). m_lock is recursive: the
	 * nested alarm_collect() re-lock is fine. cb is read under the same lock;
	 * should_send / cb are acted on after release so the radio enqueue and
	 * callback never run under m_lock. */
	k_mutex_lock(&m_lock, K_FOREVER);
	cb = m_event_cb;
	user_data = m_event_cb_user_data;

	for (uint8_t idx = 0; idx < APP_ALARM_RULE_COUNT; idx++) {
		struct app_alarm_rule rule;

		if (!rt_sync_armed(idx, &rule, &should_send)) {
			continue;
		}

		const struct app_sensor_channel *c = app_alarm_rule_channel(&rule);

		if (rule.slot != APP_ALARM_SLOT_MB || rule.channel != channel || c == NULL ||
		    c->kind != APP_SENSOR_KIND_STATE) {
			continue;
		}
		eval_state(idx, &rule, &m_rt[idx], active, &should_send);
	}
	k_mutex_unlock(&m_lock);

	ARG_UNUSED(should_send); /* the alarm log sends the edges (#597) */

	if (cb) {
		cb(channel, active, user_data);
	}
}

void app_alarm_activity(uint8_t channel)
{
	app_alarm_event_cb cb;
	void *user_data;

	k_mutex_lock(&m_lock, K_FOREVER);
	cb = m_event_cb;
	user_data = m_event_cb_user_data;
	k_mutex_unlock(&m_lock);

	if (cb) {
		cb(channel, true, user_data);
	}
}

int app_alarm_set_event_callback(app_alarm_event_cb cb, void *user_data)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	m_event_cb = cb;
	m_event_cb_user_data = user_data;
	k_mutex_unlock(&m_lock);
	return 0;
}

/* Kind of the rule latched in m_rt[i] (APP_SENSOR_KIND_NONE if unknown). */
static uint8_t rt_kind(int i)
{
	const struct app_sensor_channel *c = app_alarm_rule_channel(&m_rt[i].last_rule);

	return c != NULL ? c->kind : APP_SENSOR_KIND_NONE;
}

uint32_t app_alarm_status_flags(void)
{
	uint32_t flags = 0;

	/* Read-only here: no evaluation, no one-shot expiry, no send. */
	k_mutex_lock(&m_lock, K_FOREVER);
	/* Built-in alarms (#601): each latched type sets its registry status bit;
	 * a one-shot type sets it for its status_hold_s after the event. */
	for (size_t i = 0; i < ARRAY_SIZE(m_sys); i++) {
		uint8_t sb = m_type_desc[m_sys[i].type].status_bit;

		if (m_sys[i].type == APP_ALARM_TYPE_NONE) {
			continue;
		}
		flags |= APP_DEVICE_STATUS_ALARM_ANY;
		if (sb < 32) {
			flags |= BIT(sb);
		}
	}
	for (uint8_t t = 0; t < APP_ALARM_TYPE_COUNT; t++) {
		uint8_t sb = m_type_desc[t].status_bit;

		if (m_sys_hold_until[t] != 0 && k_uptime_seconds() < m_sys_hold_until[t] &&
		    sb < 32) {
			flags |= BIT(sb);
		}
	}
	k_mutex_unlock(&m_lock);

	k_mutex_lock(&m_lock, K_FOREVER);
	for (int i = 0; i < APP_ALARM_RULE_COUNT; i++) {
		if (!m_rt[i].used || !m_rt[i].active) {
			continue;
		}
		flags |= APP_DEVICE_STATUS_ALARM_ANY;
		switch (rt_kind(i)) {
		case APP_SENSOR_KIND_THRESHOLD:
			flags |= APP_DEVICE_STATUS_ALARM_THRESHOLD;
			break;
		case APP_SENSOR_KIND_STATE:
			flags |= APP_DEVICE_STATUS_ALARM_STATE;
			break;
		case APP_SENSOR_KIND_RATE:
			flags |= APP_DEVICE_STATUS_ALARM_RATE;
			break;
		default:
			break;
		}
	}
	k_mutex_unlock(&m_lock);

	return flags;
}

size_t app_alarm_active_snapshot(struct app_alarm_active *out, size_t max)
{
	if (!out || max == 0) {
		return 0;
	}

	size_t n = 0;

	k_mutex_lock(&m_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(m_sys) && n < max; i++) {
		const struct sys_latch *l = &m_sys[i];

		if (l->type == APP_ALARM_TYPE_NONE) {
			continue;
		}
		out[n++] = (struct app_alarm_active){
			.rule = m_type_desc[l->type].rule,
			.slot = l->slot,
			.channel = l->channel,
			.sensor_type = l->sensor_type,
			.type = l->type,
		};
	}
	k_mutex_unlock(&m_lock);

	/* Rules. type: threshold rules latch LOW/HIGH in rt->type; state/count
	 * rules report TRIGGER (rt_edge_type()). */
	k_mutex_lock(&m_lock, K_FOREVER);
	for (int i = 0; i < APP_ALARM_RULE_COUNT && n < max; i++) {
		if (!m_rt[i].used || !m_rt[i].active) {
			continue;
		}

		const struct app_alarm_rule *r = &m_rt[i].last_rule;

		out[n++] = (struct app_alarm_active){
			.rule = (uint8_t)i,
			.slot = r->slot,
			.channel = r->channel,
			.sensor_type = r->sensor_type,
			.type = rt_edge_type(&m_rt[i]),
		};
	}
	k_mutex_unlock(&m_lock);

	return n;
}

/* ---- shell -------------------------------------------------------------- */

#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#include <stdlib.h>

static const char *const m_kind_names[] = {
	[APP_SENSOR_KIND_THRESHOLD] = "threshold",
	[APP_SENSOR_KIND_STATE] = "state",
	[APP_SENSOR_KIND_RATE] = "rate",
	[APP_SENSOR_KIND_NONE] = "none",
};

/* Per-rule latch state, for the shell list. */
static bool rule_active(uint8_t idx)
{
	bool a;
	k_mutex_lock(&m_lock, K_FOREVER);
	a = idx < APP_ALARM_RULE_COUNT && m_rt[idx].used && m_rt[idx].active;
	k_mutex_unlock(&m_lock);
	return a;
}

/* Print one occupied rule (caller has checked it is occupied). */
static void print_rule(const struct shell *sh, uint8_t idx, const struct app_alarm_rule *r)
{
	const struct app_sensor_channel *c = app_alarm_rule_channel(r);
	const struct app_sensor_type *t = app_sensor_type_get(r->sensor_type);
	const char *slot = app_alarm_slot_name(r->slot);
	const char *ch = c != NULL ? c->name : "?";
	/* A rule written for another type than the slot has now is inert (#430). */
	const char *stale = app_alarm_rule_stale(r) ? "  STALE" : "";
	bool active = rule_active(idx);

	if (c == NULL) {
		return;
	}
	switch (c->kind) {
	case APP_SENSOR_KIND_THRESHOLD:
		shell_print(sh,
			    "  [%u] %s %s (%s)  lo=%s%d.%02d hi=%s%d.%02d dwell=%s%d.%02d  en=%d "
			    "active=%d%s",
			    idx, slot, ch, t->name, APP_FP2(r->lo), APP_FP2(r->hi),
			    APP_FP2(r->dwell), r->enabled, active, stale);
		break;
	case APP_SENSOR_KIND_STATE:
		shell_print(sh, "  [%u] %s %s (%s)  %u->%u (%s) dwell=%s%d.%02d  en=%d active=%d%s",
			    idx, slot, ch, t->name, r->from_state, r->to_state,
			    r->from_state == r->to_state ? "level" : "edge", APP_FP2(r->dwell),
			    r->enabled, active, stale);
		break;
	case APP_SENSOR_KIND_RATE:
		shell_print(sh,
			    "  [%u] %s %s (%s)  rate>=%d/interval dwell=%s%d.%02d  en=%d "
			    "active=%d%s",
			    idx, slot, ch, t->name, (int)r->hi, APP_FP2(r->dwell), r->enabled,
			    active, stale);
		break;
	default:
		break;
	}
}

static int cmd_alarm_list(const struct shell *sh, size_t argc, char **argv)
{
	/* Optional <rule>: list just that one rule. */
	if (argc >= 2) {
		char *end;
		unsigned long idx = strtoul(argv[1], &end, 10);
		if (*end != '\0' || idx >= APP_ALARM_RULE_COUNT) {
			shell_error(sh, "invalid <rule> (0..%d)", APP_ALARM_RULE_COUNT - 1);
			return -EINVAL;
		}
		struct app_alarm_rule r;
		if (!app_alarm_rules_get((uint8_t)idx, &r)) {
			shell_print(sh, "rule %lu empty", idx);
			return 0;
		}
		print_rule(sh, (uint8_t)idx, &r);
		return 0;
	}

	shell_print(sh, "%u rule(s):", app_alarm_rules_count());
	for (uint8_t idx = 0; idx < APP_ALARM_RULE_COUNT; idx++) {
		struct app_alarm_rule r;
		if (app_alarm_rules_get(idx, &r)) {
			print_rule(sh, idx, &r);
		}
	}
	return 0;
}

/* Staged type of `slot` (shell writes go to the staging config, so a type set
 * with `config sensorN-type` before `settings save` counts). */
static uint8_t staged_slot_type(uint8_t slot)
{
	const struct app_config *c = app_config();
	const uint8_t types[] = {APP_SENSOR_TYPE_MOTHERBOARD, c->sensor1_type, c->sensor2_type,
				 c->sensor3_type, c->sensor4_type};

	return slot < ARRAY_SIZE(types) ? types[slot] : APP_SENSOR_TYPE_NONE;
}

/* Parse `<slot> <channel> <key> <value> …` starting at argv[base] into `r`
 * (enabled). Keys: lo, hi, dwell (threshold), from, to, dwell (state), hi,
 * dwell (rate). The sensor type is the slot's current (staged) type. Shared by
 * `alarm set` (base=2, after the rule index) and `alarm new` (base=1). Prints a
 * usage/validity error and returns -EINVAL on bad input. */
static int parse_rule_spec(const struct shell *sh, size_t argc, char **argv, size_t base,
			   struct app_alarm_rule *r)
{
	char *end;
	int slot = app_alarm_slot_by_name(argv[base]);

	if (slot < 0) {
		unsigned long v = strtoul(argv[base], &end, 10);

		slot = (*end == '\0' && v <= APP_ALARM_SLOT_MAX) ? (int)v : -1;
	}
	if (slot < 0) {
		shell_error(sh, "invalid <slot> (mb, s1..s4)");
		return -EINVAL;
	}

	uint8_t type = staged_slot_type((uint8_t)slot);

	if (type == APP_SENSOR_TYPE_NONE) {
		shell_error(sh, "slot %s has no type: `config sensor%d-type <id>` first (%s)",
			    argv[base], slot, "2 = dallas, 3 = machine-probe; see `sensor types`");
		return -EINVAL;
	}

	int ch = app_sensor_channel_by_name(type, argv[base + 1]);

	if (ch < 0) {
		unsigned long v = strtoul(argv[base + 1], &end, 10);

		ch = (*end == '\0' && v <= UINT8_MAX) ? (int)v : -1;
	}
	if (ch < 0 || !app_alarm_rule_valid((uint8_t)slot, (uint8_t)ch, type)) {
		shell_error(sh, "invalid <channel> for %s (see 'sensor types %s')",
			    app_sensor_type_get(type)->name, app_sensor_type_get(type)->name);
		return -EINVAL;
	}

	*r = (struct app_alarm_rule){
		.slot = (uint8_t)slot, .channel = (uint8_t)ch, .sensor_type = type, .enabled = 1};

	const struct app_sensor_channel *c = app_alarm_rule_channel(r);
	bool have_lo = false, have_hi = false, have_from = false, have_to = false;

	for (size_t a = base + 2; a < argc; a += 2) {
		const char *key = argv[a];

		if (a + 1 >= argc) {
			shell_error(sh, "missing value for '%s'", key);
			return -EINVAL;
		}

		float v = strtof(argv[a + 1], &end);

		if (*end != '\0') {
			shell_error(sh, "invalid value for '%s': %s", key, argv[a + 1]);
			return -EINVAL;
		}
		if (strcmp(key, "lo") == 0 && c->kind == APP_SENSOR_KIND_THRESHOLD) {
			r->lo = v;
			have_lo = true;
		} else if (strcmp(key, "hi") == 0 && c->kind != APP_SENSOR_KIND_STATE) {
			r->hi = v;
			have_hi = true;
		} else if (strcmp(key, "from") == 0 && c->kind == APP_SENSOR_KIND_STATE) {
			r->from_state = v != 0.0f ? 1 : 0;
			have_from = true;
		} else if (strcmp(key, "to") == 0 && c->kind == APP_SENSOR_KIND_STATE) {
			r->to_state = v != 0.0f ? 1 : 0;
			have_to = true;
		} else if (strcmp(key, "dwell") == 0) {
			r->dwell = v;
		} else {
			shell_error(sh, "'%s' does not apply to a %s channel", key,
				    m_kind_names[c->kind]);
			return -EINVAL;
		}
	}

	switch (c->kind) {
	case APP_SENSOR_KIND_THRESHOLD:
		if (!have_lo || !have_hi) {
			shell_error(
				sh,
				"threshold args: lo <lo> hi <hi> [dwell <d>]  (dwell = deadband "
				"in channel units: clears below hi-d / above lo+d, 0 = none)");
			return -EINVAL;
		}
		break;
	case APP_SENSOR_KIND_STATE:
		if (!have_from || !have_to) {
			shell_error(sh, "state args: from <0|1> to <0|1> [dwell <s>]  "
					"(from!=to=edge, from==to=level; dwell = confirm+hold "
					"seconds, 0 = immediate)");
			return -EINVAL;
		}
		break;
	default:
		if (!have_hi) {
			shell_error(sh, "rate args: hi <N-per-interval> [dwell <s>]");
			return -EINVAL;
		}
		break;
	}
	return 0;
}

/* Store `r` at `idx`, persist, and report. Shared by set / new. */
static int store_rule(const struct shell *sh, uint8_t idx, const struct app_alarm_rule *r)
{
	int ret = app_alarm_rules_set(idx, r);
	if (ret) {
		shell_error(sh,
			    "set failed: %d (band hi > lo, threshold dwell 0..hi-lo, other dwell "
			    "0..3600, PIR/accel motion edge only)",
			    ret);
		return ret;
	}
	ret = app_alarm_rules_save();
	shell_print(sh, "rule %u set%s", idx, ret ? " (NOT persisted!)" : "");
	return 0;
}

static int cmd_alarm_set(const struct shell *sh, size_t argc, char **argv)
{
	char *end;
	unsigned long idx = strtoul(argv[1], &end, 10);
	if (*end != '\0' || idx >= APP_ALARM_RULE_COUNT) {
		shell_error(sh, "invalid <rule> (0..%d)", APP_ALARM_RULE_COUNT - 1);
		return -EINVAL;
	}

	struct app_alarm_rule r;
	int ret = parse_rule_spec(sh, argc, argv, 2, &r);
	if (ret) {
		return ret;
	}
	return store_rule(sh, (uint8_t)idx, &r);
}

static int cmd_alarm_new(const struct shell *sh, size_t argc, char **argv)
{
	struct app_alarm_rule r;
	int ret = parse_rule_spec(sh, argc, argv, 1, &r);
	if (ret) {
		return ret;
	}
	int idx = app_alarm_rules_first_free();
	if (idx < 0) {
		shell_error(sh, "no free rule (all %d in use)", APP_ALARM_RULE_COUNT);
		return -ENOSPC;
	}
	return store_rule(sh, (uint8_t)idx, &r);
}

/* Force a sample + one evaluation pass now and report whether any alarm is
 * active. The main loop only calls app_alarm_poll() in the HEALTHY state, so on
 * a bench device (not joined) this is how a test exercises the rules. */
static int cmd_alarm_poll(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	app_sensor_sample();
	bool any = app_alarm_poll();
	shell_print(sh, "polled; any active: %s", any ? "yes" : "no");
	return 0;
}

/* Bench: inject an alarm edge for rule <idx> straight into the collect path
 * (event log + fPort 3), bypassing the sensors and the rule evaluation. */
static int cmd_alarm_sim(const struct shell *sh, size_t argc, char **argv)
{
	long idx;
	bool on;
	uint8_t type = 3; /* AlarmEvent TYPE_TRIGGER */
	struct app_alarm_rule r = {0};

	/* Built-in alarm edges (#601): bat on|off [V], nodata on|off [slot ch [mask]],
	 * mismatch on|off [w1 exp det], restart [value] */
	bool sys_on = argc > 2 && strcmp(argv[2], "on") == 0;

	if (strcmp(argv[1], "bat") == 0) {
		float v = argc > 3 ? strtof(argv[3], NULL) : 2.1f;

		sysalarm_set(APP_ALARM_TYPE_BATTERY_LOW, APP_ALARM_SLOT_MB,
			     APP_SENSOR_CH_MOTHERBOARD_BATTERY_VOLTAGE, APP_SENSOR_TYPE_MOTHERBOARD,
			     sys_on, (int32_t)lroundf(v * 1000.0f));
		shell_print(sh, "battery %s", sys_on ? "activate" : "deactivate");
		return 0;
	}
	if (strcmp(argv[1], "nodata") == 0) {
		uint8_t slot = argc > 3 ? atoi(argv[3]) : 1;

		sysalarm_set(APP_ALARM_TYPE_NO_DATA, slot, argc > 4 ? atoi(argv[4]) : 0,
			     sys_slot_type(slot), sys_on,
			     argc > 5 ? atoi(argv[5]) : APP_SYSALARM_NO_VALUE);
		shell_print(sh, "no-data %s", sys_on ? "activate" : "deactivate");
		return 0;
	}
	if (strcmp(argv[1], "mismatch") == 0) {
		uint8_t w1 = argc > 3 ? atoi(argv[3]) : 0;

		sysalarm_set(APP_ALARM_TYPE_SENSOR_MISMATCH, w1 + 1, 0,
			     argc > 4 ? atoi(argv[4]) : 1, sys_on, argc > 5 ? atoi(argv[5]) : 2);
		shell_print(sh, "mismatch %s", sys_on ? "activate" : "deactivate");
		return 0;
	}
	if (strcmp(argv[1], "restart") == 0) {
		app_sysalarm_event(APP_ALARM_TYPE_RESTART,
				   argc > 2 ? atoi(argv[2]) : APP_ALARM_RESTART_IWDG | (1 << 4));
		shell_print(sh, "restart event");
		return 0;
	}
	idx = strtol(argv[1], NULL, 10);
	if (idx < 0 || idx >= APP_ALARM_RULE_COUNT || argc < 3) {
		shell_error(sh, "rule 0..%d on|off | bat | nodata | mismatch | restart",
			    APP_ALARM_RULE_COUNT - 1);
		return -EINVAL;
	}
	if (strcmp(argv[2], "on") == 0) {
		on = true;
	} else if (strcmp(argv[2], "off") == 0) {
		on = false;
	} else {
		shell_error(sh, "state: on | off");
		return -EINVAL;
	}
	if (argc > 3) {
		if (strcmp(argv[3], "low") == 0) {
			type = 1;
		} else if (strcmp(argv[3], "high") == 0) {
			type = 2;
		} else if (strcmp(argv[3], "trigger") == 0) {
			type = 3;
		} else {
			shell_error(sh, "type: low | high | trigger");
			return -EINVAL;
		}
	}
	bool has_value = argc > 4;
	int32_t value = has_value ? (int32_t)strtol(argv[4], NULL, 10) : 0;

	if (!app_alarm_rules_get((uint8_t)idx, &r)) {
		shell_warn(sh, "rule %ld not defined: slot 0 channel 0", idx);
	}
	alarm_collect((uint8_t)idx, &r, on, type, has_value, value);
	shell_print(sh, "rule %ld %s type %u%s", idx, on ? "activate" : "deactivate", type,
		    has_value ? " (value)" : "");
	return 0;
}

static int cmd_alarm_clear(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 1 || strcmp(argv[1], "all") == 0) {
		app_alarm_rules_clear_all();
		(void)app_alarm_rules_save();
		shell_print(sh, "all rules cleared");
		return 0;
	}
	char *end;
	unsigned long idx = strtoul(argv[1], &end, 10);
	if (*end != '\0' || idx >= APP_ALARM_RULE_COUNT) {
		shell_error(sh, "usage: alarm clear <rule>|all");
		return -EINVAL;
	}
	int ret = app_alarm_rules_clear((uint8_t)idx);
	if (ret) {
		shell_error(sh, "clear failed: %d%s", ret, ret == -ENOENT ? " (rule empty)" : "");
		return ret;
	}
	(void)app_alarm_rules_save();
	shell_print(sh, "rule %lu cleared", idx);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_alarm,
	SHELL_CMD_ARG(list, NULL, "List alarm rules, or one rule. Usage: list [<rule>]",
		      cmd_alarm_list, 1, 1),
	SHELL_CMD_ARG(set, NULL,
		      "Set rule <rule>. Usage: set <rule> <slot> <channel> <key> <value>...\n"
		      "  slot: mb | s1..s4; channel: name or number (see 'sensor types')\n"
		      "  threshold: lo <lo> hi <hi> [dwell <deadband>]\n"
		      "  state: from <0|1> to <0|1> [dwell <s>]   rate: hi <N> [dwell <s>]\n"
		      "  e.g. set 0 mb temperature lo 2 hi 8 dwell 0.5",
		      cmd_alarm_set, 6, 4),
	SHELL_CMD_ARG(new, NULL,
		      "Set a rule in the first free index. Usage: new <slot> <channel> <key> "
		      "<value>...\n"
		      "  keys as in 'alarm set'. dwell: threshold = deadband in channel units\n"
		      "  (activate outside [lo,hi], clear below hi-dwell / above lo+dwell); state "
		      "edge = confirm dwell before firing AND hold\n"
		      "  before re-arm; state level = dwell before activating (deactivate is\n"
		      "  immediate); pir/accel motion (momentary) = hold before re-arm, no\n"
		      "  confirm; rate = hold before re-arm. 0 = immediate/no hold throughout.",
		      cmd_alarm_new, 5, 4),
	SHELL_CMD_ARG(sim, NULL,
		      "Inject an alarm edge (event log + fPort 3). Usage: sim <rule> on|off "
		      "[low|high|trigger] [value]\n"
		      "  built-in: sim bat on|off [V] | nodata on|off [slot ch [mask]] | "
		      "mismatch on|off [w1 exp det] | restart [value]",
		      cmd_alarm_sim, 2, 4),
	SHELL_CMD_ARG(clear, NULL, "Clear a rule (or all). Usage: clear <rule>|all",
		      cmd_alarm_clear, 1, 1),
	SHELL_CMD_ARG(poll, NULL, "Sample + evaluate rules now (bench test).", cmd_alarm_poll, 1,
		      0),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(alarm, &sub_alarm, "Dynamic alarm rules.", NULL);

/* `sensor types [<type>]`: the registry channel tables (#430), the channel
 * names / numbers `alarm set` takes. */
static void print_type(const struct shell *sh, const struct app_sensor_type *t)
{
	shell_print(sh, "type %u %s:", t->id, t->name);
	for (uint8_t ch = 0; ch < t->channel_count; ch++) {
		const struct app_sensor_channel *c = &t->channels[ch];

		if (c->flags & APP_SENSOR_F_RETIRED) {
			continue;
		}
		shell_print(sh, "  %2u %-18s %-9s%s%s", ch, c->name, m_kind_names[c->kind],
			    (c->flags & APP_SENSOR_F_MOMENTARY) ? " momentary" : "",
			    (c->flags & APP_SENSOR_F_WATCHDOG_ONLY) ? " watchdog-only" : "");
	}
}

static int cmd_sensor_types(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2) {
		const struct app_sensor_type *t = app_sensor_type_by_name(argv[1]);

		if (t == NULL) {
			t = app_sensor_type_get((uint8_t)strtoul(argv[1], NULL, 10));
		}
		if (t == NULL) {
			shell_error(sh, "unknown type: %s", argv[1]);
			return -EINVAL;
		}
		print_type(sh, t);
		return 0;
	}
	for (uint8_t id = 1; id != 0; id++) {
		const struct app_sensor_type *t = app_sensor_type_get(id);

		if (t == NULL) {
			break;
		}
		print_type(sh, t);
	}
	return 0;
}

#if defined(CONFIG_APP_SENSOR_SIM)
extern const union shell_cmd_entry app_sensor_sim_shell_cmds;
#define SENSOR_SIM_CMD                                                                             \
	SHELL_CMD(sim, &app_sensor_sim_shell_cmds, "Sensor simulation (debug, RAM only).", NULL),
#else
#define SENSOR_SIM_CMD
#endif /* defined(CONFIG_APP_SENSOR_SIM) */

SHELL_STATIC_SUBCMD_SET_CREATE(sub_sensor,
			       SHELL_CMD_ARG(types, NULL,
					     "List sensor types and their channels. Usage: types "
					     "[<type>]",
					     cmd_sensor_types, 1, 1),
			       SENSOR_SIM_CMD SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(sensor, &sub_sensor, "Sensor type registry.", NULL);
#endif /* defined(CONFIG_SHELL) */
