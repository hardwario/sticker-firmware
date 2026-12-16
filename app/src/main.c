/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_alarm.h"
#include "app_battery.h"
#include "app_calibration.h"
#include "app_clock.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_counters.h"
#include "app_eventlog.h"
#include "app_history.h"
#include "app_version.h"
#include "app_led.h"
#include "app_log.h"
#include "app_nfc.h"
#include "app_power.h"
#include "app_report.h"
#include "app_sensor.h"
#include "app_radio.h"
#include "app_wdog.h"

/* Zephyr includes */
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_DBG);

#define BLINK_INTERVAL_SECONDS 3

/* NFC poll runs on its own thread (not tied to the LED blink loop). It sleeps
 * on the ST25DV GPO interrupt (app_nfc_wait_event) and only wakes to read the
 * tag when the phone touches it — low power. When idle it waits FOREVER (-1):
 * event-driven, so a sticker with no phone near it never wakes to poll the tag
 * and stays in Stop2 indefinitely. The GPO EXTI (PB12) wakes it on RF field-on,
 * and the initial info-record write is done once at boot before the wait loop.
 * (Was a 30 s periodic fallback, which on the release build meant a Stop2 wake
 * every 30 s for nothing.) */
#define NFC_EVENT_FALLBACK_MS      (-1)
/* Sized for the deepest NFC command run on this thread: a GetConfig/GetParam
 * over NFC packs DUMP_FIELDS tags into a flat ids[] (#176), builds a Response
 * (union sized to ConfigDump) and runs AES-CCM (HW AES, app_ccm) + nanopb.
 * HW high-water mark over real-RF mailbox GetConfig/SetParam/GetInfo/history
 * (CONFIG_INIT_STACKS, 2026-10-09): 2704 B release, 2656 B debug. 4096 B keeps
 * ~1.4 KB for paths not measured (SettingsSave → NVS write before reboot). */
#define NFC_POLL_THREAD_STACK_SIZE 4096
#define NFC_POLL_THREAD_PRIO       K_LOWEST_APPLICATION_THREAD_PRIO

#define APP_ALARM_ORANGE_RATE_LIMIT_MS 500
#define APP_ALARM_ORANGE_AUTO_OFF_MS   (60 * 60 * 1000)
#define APP_ALARM_ORANGE_BLINK_MS      50

enum app_mode {
	APP_MODE_NORMAL = 0,
	APP_MODE_CALIBRATION,
};

/* NFC-ready state lives in app_nfc.c (app_nfc_ready()); the tag is non-essential
 * (#88): on init failure we degrade instead of die()-ing, and the poll thread
 * self-exits when it stays false so a broken ST25DV can't keep the device
 * awake/looping. */

static void die(void)
{
	LOG_ERR("Rebooting in 60 seconds due to fatal error");

	for (int i = 0; i < 60; i++) {
#if defined(CONFIG_WATCHDOG)
		app_wdog_feed();
#endif /* defined(CONFIG_WATCHDOG) */
		k_sleep(K_SECONDS(1));
	}

	sys_reboot(SYS_REBOOT_COLD);
}

/* Boot self-test of all three LEDs, 3 s. It plays in the LED thread; main()
 * goes on with the init chain meanwhile, and an NFC tap cuts it short
 * (app_led_hold), so neither the phone nor the boot waits for it. */
/* Returns how long the carousel plays (ms). */
static int play_carousel_boot(void)
{
	struct app_led_play_req req = {
		.commands = {{.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_R, APP_LED_ON}},
			     {.type = APP_LED_CMD_DELAY, .duration = 500},
			     {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_R, APP_LED_OFF}},
			     {.type = APP_LED_CMD_DELAY, .duration = 250},
			     {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_Y, APP_LED_ON}},
			     {.type = APP_LED_CMD_DELAY, .duration = 500},
			     {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_Y, APP_LED_OFF}},
			     {.type = APP_LED_CMD_DELAY, .duration = 250},
			     {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_ON}},
			     {.type = APP_LED_CMD_DELAY, .duration = 1500},
			     {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_OFF}},
			     {.type = APP_LED_CMD_END}},
		.repetitions = 1};
	int ms = 0;

	for (size_t i = 0; req.commands[i].type != APP_LED_CMD_END; i++) {
		if (req.commands[i].type == APP_LED_CMD_DELAY) {
			ms += req.commands[i].duration;
		}
	}
	app_led_play(&req);
	return ms * req.repetitions;
}

/* #414: before an NFC-triggered reboot, let the mailbox session's result finish
 * on the LED (green + yellow = applied, red = the last exchange failed, 2 s) so
 * the operator sees it; the boot carousel follows the reboot. Replaces the
 * pre-reboot green NFC carousel (#278). */
static void nfc_result_before_reboot(void)
{
	app_nfc_led_result_wait();
}

/* Run any deferred action queued by an NFC command (reboot/save/factory-reset/
 * ...). app_nfc_take_cmd_action() returns an action only once its mailbox
 * session has delivered the reply (the phone read it, or had a second to) and
 * closed, so a reboot/save fires *after* the phone has read the response. */
static void nfc_run_deferred_cmd_actions(void)
{
	enum app_cmd_action cmd_action = app_nfc_take_cmd_action();
	while (cmd_action != APP_CMD_ACTION_NONE) {
		if (app_cmd_action_reboots(cmd_action)) {
			nfc_result_before_reboot();
		}
		app_cmd_run_action(cmd_action);
		cmd_action = app_nfc_take_cmd_action();
	}
}

/* Dedicated NFC poll thread: independent of the LED blink loop. Each cycle does
 * the cheap gated poll (1-byte IT_STS_Dyn; full read only on RF activity) and
 * applies a consumed config. main() starts it right after app_nfc_init(). */
static void nfc_poll_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* NFC init failed at boot (#88): the tag is unusable, so exit instead of
	 * polling a dead ST25DV (which would error every wake and keep the CPU busy).
	 * main() starts this thread only after app_nfc_init() has run. */
	if (!app_nfc_ready()) {
		LOG_WRN("NFC unavailable; poll thread not started");
		return;
	}

	for (;;) {
		/* Sleep until the GPO interrupt fires (phone's field appeared / a mailbox
		 * message landed). Event-driven: with no phone around the thread waits
		 * forever and the device stays in Stop2. */
		(void)app_nfc_wait_event(NFC_EVENT_FALLBACK_MS);

		/* Serve the mailbox while the phone holds its field (#313). The tag holds
		 * no NDEF record any more, so there is nothing else to reconcile. */
		int ret = app_nfc_poll();
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("app_nfc_poll", ret);
		}

		/* Deferred action from a mailbox command (reboot/save/factory-reset/...):
		 * the session has already delivered the reply and closed, so it is safe to
		 * run now. Reboot-type actions first let the session result finish on the
		 * LED (nfc_result_before_reboot). */
		nfc_run_deferred_cmd_actions();
	}
}

/* Not started at boot (SYS_FOREVER_MS): main() starts it right after
 * app_nfc_init(), at the end of the init chain, so no phone command runs before
 * the components it reaches are up, and a phone kept on the tag across an
 * NFC-triggered reboot is served within ~0.2 s of the chip powering up (a fixed
 * start delay could do neither). */
K_THREAD_DEFINE(nfc_poll_tid, NFC_POLL_THREAD_STACK_SIZE, nfc_poll_thread_fn, NULL, NULL, NULL,
		NFC_POLL_THREAD_PRIO, 0, SYS_FOREVER_MS);

static enum app_mode detect_mode(void)
{
#if defined(CONFIG_APP_CALIBRATION)
	if (app_calibration_detect_magnets()) {
		LOG_WRN("Both magnets detected at boot — entering calibration mode");
		return APP_MODE_CALIBRATION;
	}

	if (g_app_config.calibration) {
		LOG_WRN("Calibration flag set in config — entering calibration mode");
		return APP_MODE_CALIBRATION;
	}
#endif /* defined(CONFIG_APP_CALIBRATION) */

	return APP_MODE_NORMAL;
}

static void event_led_handler(uint8_t channel, bool active, void *user_data)
{
	ARG_UNUSED(channel);
	ARG_UNUSED(user_data);

	static int64_t last_blink_ms;
	int64_t now = k_uptime_get();

	/* Commissioning-only diagnostic: the event LED confirms input activations for
	 * the first hour after power-up, then goes quiet. The cutoff is deliberately
	 * measured from boot (uptime), NOT from the event — once a unit is
	 * commissioned the blink is no longer wanted. */
	if (now > APP_ALARM_ORANGE_AUTO_OFF_MS) {
		return;
	}

	if (last_blink_ms != 0 && (now - last_blink_ms) < APP_ALARM_ORANGE_RATE_LIMIT_MS) {
		return;
	}

	/* #278: encode the input EDGE in the colour order so an installer can tell an
	 * activation from a release at a glance — and so this event blink can never be
	 * mistaken for the single-yellow radio-off heartbeat (it is a two-colour
	 * green/orange sequence, not plain yellow). Orange = R+G lit together.
	 *   activation (0->1, active=true):  green -> orange
	 *   release    (1->0, active=false): orange -> green
	 * Momentary sources (PIR, accelerometer) only ever send active=true, so they
	 * always show the green->orange activation sequence; hall/input send both
	 * edges. */
	const uint16_t d = APP_ALARM_ORANGE_BLINK_MS;
	struct app_led_play_req req;
	if (active) {
		/* green, then orange (R+G) */
		req = (struct app_led_play_req){
			.commands =
				{{.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_ON}},
				 {.type = APP_LED_CMD_DELAY, .duration = d},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_OFF}},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_R, APP_LED_ON}},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_ON}},
				 {.type = APP_LED_CMD_DELAY, .duration = d},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_R, APP_LED_OFF}},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_OFF}},
				 {.type = APP_LED_CMD_END}},
			.repetitions = 1};
	} else {
		/* orange (R+G), then green */
		req = (struct app_led_play_req){
			.commands =
				{{.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_R, APP_LED_ON}},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_ON}},
				 {.type = APP_LED_CMD_DELAY, .duration = d},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_R, APP_LED_OFF}},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_OFF}},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_ON}},
				 {.type = APP_LED_CMD_DELAY, .duration = d},
				 {.type = APP_LED_CMD_SET, .set = {APP_LED_CHANNEL_G, APP_LED_OFF}},
				 {.type = APP_LED_CMD_END}},
			.repetitions = 1};
	}
	app_led_play(&req);

	last_blink_ms = now;
}

/* #485 B2: fault record. The default fatal handler spins with interrupts off:
 * after app_wdog_init() the IWDG resets the unit 10 s later (reset cause
 * WATCHDOG, nothing says it was a fault), and before it -- any SYS_INIT, the
 * settings load -- the unit hangs at full current until a power cycle. Release
 * builds print nothing (CONFIG_PRINTK=n, FAULT_DUMP=0). Store what happened in
 * RAM that the reboot does not clear and reboot at once; main() reports it on
 * the next boot. A power loss clears the record (the check word fails). */
#define FAULT_MAGIC 0xFA017EC0U

struct fault_record {
	uint32_t magic;
	uint32_t reason;
	uint32_t pc;
	uint32_t lr;
	uint32_t check;
};

static __noinit struct fault_record m_fault;

/* Info.fault_reason carries the raw code; the TTN decoder names the Cortex-M
 * ones (K_ERR_ARM_*, 16..36). Moving them breaks those names. */
#if defined(CONFIG_CPU_CORTEX_M)
BUILD_ASSERT(K_ERR_ARM_MEM_GENERIC == 16 && K_ERR_ARM_BUS_INSTRUCTION_BUS == 27 &&
		     K_ERR_ARM_USAGE_UNDEFINED_INSTRUCTION == 36,
	     "K_ERR_ARM_* moved: update _FAULT_REASONS in app/decoder/decoder.js");
#endif

static uint32_t fault_check(const struct fault_record *f)
{
	return ~(f->magic ^ f->reason ^ f->pc ^ f->lr);
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	m_fault.magic = FAULT_MAGIC;
	m_fault.reason = reason;
#if defined(CONFIG_CPU_CORTEX_M)
	m_fault.pc = esf ? esf->basic.pc : 0;
	m_fault.lr = esf ? esf->basic.lr : 0;
#else
	/* native_sim (simulator) has no exception frame */
	ARG_UNUSED(esf);
	m_fault.pc = 0;
	m_fault.lr = 0;
#endif
	m_fault.check = fault_check(&m_fault);

	LOG_PANIC();

	/* Always reboot: CoreDebug C_DEBUGEN stays set after a J-Link session until
	 * a power cycle (see app_power.c), so it cannot tell a live debugger. To stop
	 * at the fault under GDB, break on k_sys_fatal_error_handler. */
	sys_reboot(SYS_REBOOT_COLD);
	CODE_UNREACHABLE;
}

/* Hand the fault record of the previous boot (if any) to GetInfo and clear it.
 * Returns true when the previous boot ended in a fatal error. */
static bool fault_record_take(void)
{
	bool faulted = m_fault.magic == FAULT_MAGIC && m_fault.check == fault_check(&m_fault);

	if (faulted) {
		LOG_WRN("Previous boot ended in a fatal error: reason %u, pc 0x%08x, lr 0x%08x",
			m_fault.reason, m_fault.pc, m_fault.lr);
		app_cmd_set_last_fault(m_fault.reason, m_fault.pc, m_fault.lr);
	}
	m_fault.magic = 0;
	return faulted;
}

/* #553: boot-loop guard. A run that ends in a watchdog reset or a fatal error
 * before BOOT_GUARD_STABLE_SEC counts as a crash boot; planned reboots and a
 * power-on reset clear the count. From BOOT_GUARD_THRESHOLD crash boots in a
 * row the node waits (60 s, doubling, at most an hour; the IWDG fed, Stop2 in
 * between) before sensors and radio start, so a crash loop does not drain the
 * cell nor burn the duty cycle every few seconds. */
#define BOOT_GUARD_MAGIC      0xB0071009U
#define BOOT_GUARD_STABLE_SEC 120
#define BOOT_GUARD_THRESHOLD  3
#define BOOT_GUARD_BASE_SEC   60
#define BOOT_GUARD_MAX_SEC    3600

struct boot_guard {
	uint32_t magic;
	uint32_t crashes;
	uint32_t check;
};

static __noinit struct boot_guard m_boot_guard;

static void boot_guard_stable_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	m_boot_guard.crashes = 0;
	m_boot_guard.check = ~(m_boot_guard.magic ^ m_boot_guard.crashes);
}

static K_WORK_DELAYABLE_DEFINE(m_boot_guard_work, boot_guard_stable_handler);

static uint32_t app_boot_guard_delay_sec(uint32_t crashes)
{
	if (crashes < BOOT_GUARD_THRESHOLD) {
		return 0;
	}

	uint32_t n = MIN(crashes - BOOT_GUARD_THRESHOLD, 6U);

	return MIN((uint32_t)BOOT_GUARD_BASE_SEC << n, (uint32_t)BOOT_GUARD_MAX_SEC);
}

/* Update the count for this boot; returns the wait before the app starts. */
static uint32_t boot_guard_take(bool crashed)
{
	bool valid = m_boot_guard.magic == BOOT_GUARD_MAGIC &&
		     m_boot_guard.check == ~(m_boot_guard.magic ^ m_boot_guard.crashes);
	uint32_t crashes = (valid && crashed) ? m_boot_guard.crashes + 1 : (crashed ? 1 : 0);

	m_boot_guard.magic = BOOT_GUARD_MAGIC;
	m_boot_guard.crashes = crashes;
	m_boot_guard.check = ~(m_boot_guard.magic ^ m_boot_guard.crashes);
	k_work_schedule(&m_boot_guard_work, K_SECONDS(BOOT_GUARD_STABLE_SEC));

	if (crashes > 0) {
		LOG_WRN("Crash boot %u in a row", crashes);
	}
	return app_boot_guard_delay_sec(crashes);
}

/* Power-up settle before the POST_KERNEL drivers (#485 B8): added with the
 * MPL3115A2 driver (54f45c09, 2025-05), it runs at priority 0, ahead of the
 * drivers that probe their chip at boot (e.g. the SHT40; the other on-board
 * sensors are zephyr,deferred-init and wait for app_sensor_init()). It costs
 * 500 ms per boot but runs before the IWDG starts. Shorten it only after a HIL
 * cold boot (battery insert) shows every sensor probing without it. */
static int init(void)
{
	k_sleep(K_MSEC(500));

	return 0;
}

SYS_INIT(init, POST_KERNEL, 0);

int main(void)
{
	int ret;

	LOG_INF("Firmware version: %d.%d.%d (%s, %s)", APP_VERSION_MAJOR, APP_VERSION_MINOR,
		APP_VERSION_PATCH, app_build_type_str(APP_BUILD_TYPE),
		app_version_is_debug() ? "debug" : "release");
	LOG_INF("Build time: " __DATE__ " " __TIME__);

	/* Capture why we last reset (watchdog / brownout / pin / software) and clear
	 * the latch so the next boot reports a fresh cause. Reported in GetInfo so a
	 * watchdog reset is visible in the field (#88). */
#if defined(CONFIG_HWINFO)
	uint32_t reset_cause = 0;
	if (hwinfo_get_reset_cause(&reset_cause) == 0) {
		LOG_INF("Reset cause: 0x%08x", reset_cause);
		(void)hwinfo_clear_reset_cause();
	} else {
		LOG_WRN("hwinfo_get_reset_cause unavailable");
	}
	app_cmd_set_reset_cause(reset_cause);
#endif /* defined(CONFIG_HWINFO) */
	bool crashed = fault_record_take();

#if defined(CONFIG_HWINFO)
	crashed = crashed || (reset_cause & RESET_WATCHDOG) != 0;
#endif /* defined(CONFIG_HWINFO) */
	uint32_t guard_sec = boot_guard_take(crashed);

#if defined(CONFIG_POWEROFF)
	/* #496: a depleted cell stays off instead of boot-looping on brownout.
	 * Measured before anything loads the cell; the boot carousel still plays,
	 * then the low-battery indication, then Shutdown -- before history, alarm
	 * rules or the radio start. Not before every flash write: app_config_init()
	 * already loaded settings and deleted stale keys at SYS_INIT. */
	const bool battery_low = app_power_boot_battery_low();
#endif /* defined(CONFIG_POWEROFF) */

	/* Shared HW init */
#if defined(CONFIG_WATCHDOG)
	ret = app_wdog_init();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_wdog_init", ret);
		die();
	}
	/* #553: the system work queue (Hall, inputs, LoRaMac, alarms) too. */
	ret = app_wdog_watch_queue(&k_sys_work_q, 60 * MSEC_PER_SEC);
	if (ret < 0) {
		LOG_ERR_CALL_FAILED_INT("app_wdog_watch_queue", ret);
	}
#endif /* defined(CONFIG_WATCHDOG) */

	ret = app_led_init();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_led_init", ret);
		die();
	}

	/* Mode detection */
	enum app_mode mode = detect_mode();

	switch (mode) {
	case APP_MODE_CALIBRATION:
#if defined(CONFIG_APP_CALIBRATION)
#if defined(CONFIG_POWEROFF)
		/* #552 H-4: a depleted cell must not run the calibration loop (#496):
		 * fall through to the normal path, which powers off. */
		if (battery_low) {
			break;
		}
#endif /* defined(CONFIG_POWEROFF) */
		ret = app_calibration_init();
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("app_calibration_init", ret);
			die();
		}
		app_calibration_run();
		/* Never reached */
#endif /* defined(CONFIG_APP_CALIBRATION) */
		break;

	case APP_MODE_NORMAL:
		break;
	}

	/* --- Normal mode --- */

#if defined(CONFIG_WATCHDOG)
	app_wdog_feed();
#endif /* defined(CONFIG_WATCHDOG) */

	int carousel_ms = play_carousel_boot();

#if defined(CONFIG_POWEROFF)
	if (battery_low) {
		/* Let the carousel finish; the margin covers the LED thread's own
		 * scheduling latency so the hold does not cut the last step. */
		k_sleep(K_MSEC(carousel_ms + 250));
		app_power_low_battery_off(); /* does not return */
	}
#else
	ARG_UNUSED(carousel_ms);
#endif /* defined(CONFIG_POWEROFF) */

	if (guard_sec > 0) {
		LOG_WRN("Boot loop: waiting %u s before start", guard_sec);
		for (int64_t end = k_uptime_get() + (int64_t)guard_sec * MSEC_PER_SEC;
		     k_uptime_get() < end;) {
#if defined(CONFIG_WATCHDOG)
			app_wdog_feed();
#endif /* defined(CONFIG_WATCHDOG) */
			k_sleep(K_SECONDS(5));
		}
		/* The wait does not count towards a stable run. */
		k_work_reschedule(&m_boot_guard_work, K_SECONDS(BOOT_GUARD_STABLE_SEC));
	}

	ret = app_clock_init();
	if (ret) {
		LOG_WRN("app_clock_init failed: %d (wall-clock unavailable)", ret);
	}

	/* Before history: a changed log_split erases the shared partition. */
	ret = app_eventlog_init();
	if (ret && ret != -ENOSPC) {
		LOG_WRN("app_eventlog_init failed: %d (event log unavailable)", ret);
	}

	ret = app_history_init();
	if (ret) {
		LOG_WRN("app_history_init failed: %d (history unavailable)", ret);
	}

	ret = app_alarm_rules_init();
	if (ret) {
		LOG_WRN("app_alarm_rules_init failed: %d (alarms unavailable)", ret);
	}

	/* Radio (#118): bring up the stack selected by `radio_mode` (LoRaWAN or
	 * raw-LoRa P2P). Both are linked; only the chosen one is started. */
	ret = app_radio_init();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_radio_init", ret);
		die();
	}

	/* Report orchestration (#126): owns the interval_report cadence and hands
	 * telemetry frames to the radio. Register before the start so the
	 * link-ready kick is wired when the radio comes up. */
	ret = app_report_init();
	if (ret) {
		LOG_ERR_CALL_FAILED_INT("app_report_init", ret);
		die();
	}

	/* A failed battery monitor must not brick an otherwise-healthy device into a
	 * die() reboot loop (#88): the radio and sensors work without it. Degrade
	 * gracefully — app_battery_measure() then returns an error and callers already
	 * treat that as "unavailable" (Info battery = 0, DevStatusAns level = 255). */
	ret = app_battery_init();
	if (ret) {
		LOG_WRN("app_battery_init failed: %d (battery monitoring unavailable)", ret);
	}

#if defined(CONFIG_WATCHDOG)
	app_wdog_feed();
#endif /* defined(CONFIG_WATCHDOG) */

	ret = app_sensor_init();
	if (ret) {
		LOG_WRN("Sensor init partially failed: %d (continuing)", ret);
	}

	/* #552 H-1: the layout is final now; restore the stored ring right away
	 * instead of at the first capture (req_history read empty until then). */
	app_history_settle();

	/* Restore persisted pulse totalizers. Must run after app_sensor_init so the
	 * seed is not clobbered by app_hall_init / app_input_init. */
	ret = app_counters_init();
	if (ret) {
		LOG_WRN("app_counters_init failed: %d (counter persistence unavailable)", ret);
	}

#if defined(CONFIG_WATCHDOG)
	/* #485 B1: app_sensor_init() can take seconds (1-Wire scans of taught slots);
	 * feed between the init steps so their sum never meets the 10 s IWDG. */
	app_wdog_feed();
#endif /* defined(CONFIG_WATCHDOG) */

	/* NFC last, once every component a command can reach is up (#414): the poll
	 * thread serves phone commands as soon as it starts, and one served before
	 * app_counters_init() / app_history_init() / app_sensor_init() / ... would act
	 * on uninitialised state (#340 M8: a reset_counters saved before the counters
	 * were restored wiped every totalizer). Until then the chip stays unpowered,
	 * so a phone on the tag just waits for VCC_ON. Before app_radio_start()
	 * (the LoRaWAN join): the claim state loaded here feeds the join Info.
	 *
	 * The NFC tag (ST25DV) is non-essential: a broken tag must not brick an
	 * otherwise-healthy device (radio + sensors fine) into a die() reboot loop
	 * (#88). On init failure, log and continue with NFC disabled — the poll
	 * thread self-exits (app_nfc_ready() stays false). The tag holds no NDEF
	 * record (#313, mailbox-only), so there is nothing to lay down at boot. */
	ret = app_nfc_init();
	if (ret) {
		LOG_WRN("app_nfc_init failed: %d (NFC unavailable, continuing)", ret);
	}
	/* Also on failure: the thread then sees !app_nfc_ready() and exits. */
	k_thread_start(nfc_poll_tid);

#if defined(CONFIG_WATCHDOG)
	app_wdog_feed();
#endif /* defined(CONFIG_WATCHDOG) */

	app_radio_start();

	app_alarm_set_event_callback(event_led_handler, NULL);

	/* Normal mode main loop */
	for (;;) {
		LOG_INF("Alive");

#if defined(CONFIG_POWEROFF)
		/* Debug auto-suspend: deep-sleep after a configurable idle timeout
		 * (no-op outside the Debug build / when the timeout is 0). */
		app_power_check_idle();
#endif

#if defined(CONFIG_WATCHDOG)
		/* -EBUSY = feed deliberately withheld because a worker is wedged
		 * (app_wdog logs which channel); let the IWDG reset us. */
		ret = app_wdog_feed();
		if (ret && ret != -EBUSY) {
			LOG_ERR_CALL_FAILED_INT("app_wdog_feed", ret);
		}
#endif /* defined(CONFIG_WATCHDOG) */

		/* NFC is polled on its own thread (nfc_poll_thread_fn), not here. */

#if defined(CONFIG_APP_CALIBRATION)
		/* Detect magnet on BOTH Hall sensors → reboot into calibration mode */
		if (k_uptime_get() < (int64_t)APP_CALIBRATION_ACTIVATION_WINDOW_MIN * 60 * 1000) {
			app_calibration_check_trigger();
		}
#endif /* defined(CONFIG_APP_CALIBRATION) */

		/* While a phone is interacting over NFC, the NFC interaction LED (app_nfc.c)
		 * owns the indicator — suppress the periodic status/heartbeat blinks below so
		 * they do not fight it. Alarm polling still runs (its latch/queue side
		 * effects), only its LED is gated like the rest. */
		bool led_handled = app_nfc_session_active();

		/* Config NVS failed to load at boot (H-4): the device is running on
		 * compile-time defaults with its identity + provisioning gone. Signal it
		 * with a distinct red+yellow alternating pattern (highest priority) so a
		 * technician sees a corrupt-config fault rather than a silently blank or
		 * merely "not provisioned" device. */
		if (!led_handled && app_config_load_failed()) {
			struct app_led_play_req req = {
				.commands = {{.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_R, APP_LED_ON}},
					     {.type = APP_LED_CMD_DELAY, .duration = 60},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_R, APP_LED_OFF}},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_Y, APP_LED_ON}},
					     {.type = APP_LED_CMD_DELAY, .duration = 60},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_Y, APP_LED_OFF}},
					     {.type = APP_LED_CMD_END}},
				.repetitions = 2};
			app_led_play(&req);
			led_handled = true;
		}

		/* Status LED reflects the active radio, LoRaWAN or P2P, through the
		 * common app_radio state (a P2P join, self-heal or link-check-like
		 * WARNING animates exactly like its LoRaWAN counterpart). */
		enum app_radio_state radio_state = app_radio_get_state();

		if (led_handled) {
			/* NFC interaction (or a higher-priority indicator) owns the LED. */
		} else if (radio_state == APP_RADIO_STATE_JOINING ||
			   radio_state == APP_RADIO_STATE_RECONNECT) {
			/* Not on the network — initial join or a rejoin after the link was
			 * lost (#278). This is the SEVERE LoRaWAN state (worse than WARNING,
			 * which keeps its session), so it carries a red accent: one yellow
			 * blink followed by one red. The severity scale across the three
			 * yellow states is radio-off (1× yellow) < warning (2× yellow) <
			 * joining/reconnect (yellow + red). */
			struct app_led_play_req req = {
				.commands = {{.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_Y, APP_LED_ON}},
					     {.type = APP_LED_CMD_DELAY, .duration = 10},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_Y, APP_LED_OFF}},
					     {.type = APP_LED_CMD_DELAY, .duration = 200},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_R, APP_LED_ON}},
					     {.type = APP_LED_CMD_DELAY, .duration = 80},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_R, APP_LED_OFF}},
					     {.type = APP_LED_CMD_END}},
				.repetitions = 1};
			app_led_play(&req);
			led_handled = true;
		} else if (radio_state == APP_RADIO_STATE_WARNING) {
			/* Link-check streak failing but the session is still up (#278) — the
			 * MILD network state. Two yellow blinks, no red (one step above
			 * radio-off's single yellow, one below joining's yellow+red). */
			struct app_led_blink_req req = {.color = APP_LED_CHANNEL_Y,
							.duration = 10,
							.space = 200,
							.repetitions = 2};
			app_led_blink(&req);
			led_handled = true;
		} else if (radio_state == APP_RADIO_STATE_DISABLED) {
			/* Radio disabled (#271/#278): a single yellow blink — the lowest rung
			 * of the yellow severity scale. LoRaWAN: DevEUI all-zero; P2P:
			 * radio_appkey or radio_deveui all-zero (device not provisioned). */
			struct app_led_blink_req req = {.color = APP_LED_CHANNEL_Y,
							.duration = 5,
							.space = 0,
							.repetitions = 1};
			app_led_blink(&req);
			led_handled = true;
		}

		/* Always evaluate alarms — do NOT short-circuit on led_handled. The poll
		 * is the only place thresholds/state/count rules, the no-data watchdog and
		 * the low-battery watchdog run and latch/queue their fPort-3 events. Gating
		 * it behind the LRW LED (JOINING/RECONNECT/WARNING) left the device blind to
		 * real alarms exactly while the network was down, and edge-triggered
		 * threshold crossings during that window were lost forever. The red alarm
		 * LED is still suppressed while the LRW LED owns the indicator. */
		bool alarm_active = app_alarm_poll();

		if (!led_handled && alarm_active) {
			struct app_led_blink_req req = {.color = APP_LED_CHANNEL_R,
							.duration = 5,
							.space = 0,
							.repetitions = 1};
			app_led_blink(&req);
			led_handled = true;
		}

		if (!led_handled) {
#if defined(CONFIG_FW_DEBUG)
			/* Debug: green + yellow LED blink */
			struct app_led_play_req req = {
				.commands = {{.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_G, APP_LED_ON}},
					     {.type = APP_LED_CMD_DELAY, .duration = 5},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_G, APP_LED_OFF}},
					     {.type = APP_LED_CMD_DELAY, .duration = 50},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_Y, APP_LED_ON}},
					     {.type = APP_LED_CMD_DELAY, .duration = 5},
					     {.type = APP_LED_CMD_SET,
					      .set = {APP_LED_CHANNEL_Y, APP_LED_OFF}},
					     {.type = APP_LED_CMD_END}},
				.repetitions = 1};
			app_led_play(&req);
#else
			/* Release: green LED blink */
			struct app_led_blink_req req = {.color = APP_LED_CHANNEL_G,
							.duration = 5,
							.space = 0,
							.repetitions = 1};
			app_led_blink(&req);
#endif /* defined(CONFIG_FW_DEBUG) */
		}

		k_sleep(K_SECONDS(BLINK_INTERVAL_SECONDS));
	}

	return 0;
}

#if defined(CONFIG_SHELL)

/* Unlike app_radio_start() (boot-time bring-up), app_radio_rejoin() always forces
 * a fresh join, even with a live session or pairing. */
static int cmd_join(const struct shell *shell, size_t argc, char **argv)
{
	int ret = app_radio_rejoin();

	if (ret) {
		shell_error(shell, "radio not ready yet (%d), try again later", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

SHELL_CMD_REGISTER(join, NULL, "Force a fresh (re)join, even if already joined/paired.", cmd_join);

static int cmd_send(const struct shell *shell, size_t argc, char **argv)
{
	app_report_trigger();

	shell_print(shell, "command succeeded");

	return 0;
}

SHELL_CMD_REGISTER(send, NULL, "Trigger an ad-hoc report send.", cmd_send);

#endif /* defined(CONFIG_SHELL) */
