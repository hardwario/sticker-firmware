/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_BOOT_GUARD_H_
#define APP_BOOT_GUARD_H_

#include <stdbool.h>
#include <stdint.h>

/* #553: boot-loop guard. A run that ends in a watchdog reset or a fatal error
 * before APP_BOOT_GUARD_STABLE_SEC counts as a crash boot; planned reboots and
 * a power-on reset clear the count. From APP_BOOT_GUARD_THRESHOLD crash boots
 * in a row the node waits (60 s, doubling, at most 5 min) before sensors and
 * radio start, so a crash loop does not drain the cell nor burn the duty cycle
 * every few seconds. The state lives in noinit RAM (owned by the caller). */
#define APP_BOOT_GUARD_STABLE_SEC 120
#define APP_BOOT_GUARD_THRESHOLD  3
#define APP_BOOT_GUARD_BASE_SEC   60
#define APP_BOOT_GUARD_MAX_SEC    300

struct app_boot_guard {
	uint32_t magic;
	uint32_t crashes;
	uint32_t check;
};

/* Count this boot (crashed or not); returns the crash boots in a row. A record
 * that fails its check (power-on garbage) counts as zero. */
uint32_t app_boot_guard_update(struct app_boot_guard *g, bool crashed);

/* The run was stable: the next crash starts a new count. */
void app_boot_guard_clear(struct app_boot_guard *g);

/* Wait before start for that many crash boots in a row. */
uint32_t app_boot_guard_delay_sec(uint32_t crashes);

#endif /* APP_BOOT_GUARD_H_ */
