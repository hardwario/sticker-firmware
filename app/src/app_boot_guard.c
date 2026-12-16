/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_boot_guard.h"

#include <zephyr/sys/util.h>

#define BOOT_GUARD_MAGIC 0xB0071009U

static uint32_t guard_check(const struct app_boot_guard *g)
{
	return ~(g->magic ^ g->crashes);
}

static void guard_store(struct app_boot_guard *g, uint32_t crashes)
{
	g->magic = BOOT_GUARD_MAGIC;
	g->crashes = crashes;
	g->check = guard_check(g);
}

uint32_t app_boot_guard_update(struct app_boot_guard *g, bool crashed)
{
	bool valid = g->magic == BOOT_GUARD_MAGIC && g->check == guard_check(g);
	uint32_t crashes = 0;

	if (crashed) {
		/* Saturate: a count never wraps back to "no crash". */
		crashes = (valid && g->crashes < UINT32_MAX) ? g->crashes + 1 : 1;
		if (valid && g->crashes == UINT32_MAX) {
			crashes = UINT32_MAX;
		}
	}
	guard_store(g, crashes);
	return crashes;
}

void app_boot_guard_clear(struct app_boot_guard *g)
{
	guard_store(g, 0);
}

uint32_t app_boot_guard_delay_sec(uint32_t crashes)
{
	if (crashes < APP_BOOT_GUARD_THRESHOLD) {
		return 0;
	}

	/* Bounded shift: BASE << 3 already exceeds MAX. */
	uint32_t n = MIN(crashes - APP_BOOT_GUARD_THRESHOLD, 8U);

	return MIN((uint32_t)APP_BOOT_GUARD_BASE_SEC << n, (uint32_t)APP_BOOT_GUARD_MAX_SEC);
}
