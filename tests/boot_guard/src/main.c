/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Boot-loop guard (#553): the crash count across boots and the start delay. */

#include "app_boot_guard.h"

#include <zephyr/ztest.h>

#include <string.h>

ZTEST_SUITE(boot_guard, NULL, NULL, NULL, NULL, NULL);

/* Below the threshold no wait; then 60, 120, 240 s and capped at 300 s. */
ZTEST(boot_guard, test_delay_ladder)
{
	zassert_equal(app_boot_guard_delay_sec(0), 0);
	zassert_equal(app_boot_guard_delay_sec(1), 0);
	zassert_equal(app_boot_guard_delay_sec(2), 0);
	zassert_equal(app_boot_guard_delay_sec(3), 60);
	zassert_equal(app_boot_guard_delay_sec(4), 120);
	zassert_equal(app_boot_guard_delay_sec(5), 240);
	zassert_equal(app_boot_guard_delay_sec(6), 300);
	zassert_equal(app_boot_guard_delay_sec(7), 300);
	zassert_equal(app_boot_guard_delay_sec(40), 300, "no shift overflow");
	zassert_equal(app_boot_guard_delay_sec(UINT32_MAX), 300);
}

/* Crash boots in a row count up; the third one starts the wait. */
ZTEST(boot_guard, test_crashes_count_up)
{
	struct app_boot_guard g;

	memset(&g, 0, sizeof(g));
	zassert_equal(app_boot_guard_update(&g, true), 1);
	zassert_equal(app_boot_guard_update(&g, true), 2);
	zassert_equal(app_boot_guard_update(&g, true), 3);
	zassert_equal(app_boot_guard_delay_sec(g.crashes), 60);
	zassert_equal(app_boot_guard_update(&g, true), 4);
}

/* A clean boot (planned reboot) resets the count. */
ZTEST(boot_guard, test_clean_boot_resets)
{
	struct app_boot_guard g;

	memset(&g, 0, sizeof(g));
	app_boot_guard_update(&g, true);
	app_boot_guard_update(&g, true);
	zassert_equal(app_boot_guard_update(&g, false), 0);
	zassert_equal(app_boot_guard_update(&g, true), 1, "new count after a clean boot");
}

/* A stable run clears the count: the next crash is the first one again. */
ZTEST(boot_guard, test_stable_run_clears)
{
	struct app_boot_guard g;

	memset(&g, 0, sizeof(g));
	for (int i = 0; i < 5; i++) {
		app_boot_guard_update(&g, true);
	}
	app_boot_guard_clear(&g);
	zassert_equal(app_boot_guard_update(&g, true), 1);
}

/* Power-on garbage (bad check) never counts as a run of crashes. */
ZTEST(boot_guard, test_garbage_is_ignored)
{
	struct app_boot_guard g;

	memset(&g, 0xa5, sizeof(g));
	zassert_equal(app_boot_guard_update(&g, true), 1);

	memset(&g, 0xa5, sizeof(g));
	zassert_equal(app_boot_guard_update(&g, false), 0);

	/* A valid record with a flipped count bit is rejected too. */
	memset(&g, 0, sizeof(g));
	app_boot_guard_update(&g, true);
	app_boot_guard_update(&g, true);
	g.crashes ^= 0x100;
	zassert_equal(app_boot_guard_update(&g, true), 1);
}

/* The count saturates instead of wrapping to zero. */
ZTEST(boot_guard, test_count_saturates)
{
	struct app_boot_guard g;

	memset(&g, 0, sizeof(g));
	app_boot_guard_update(&g, true);
	g.crashes = UINT32_MAX - 1;
	g.check = ~(g.magic ^ g.crashes);
	zassert_equal(app_boot_guard_update(&g, true), UINT32_MAX);
	zassert_equal(app_boot_guard_update(&g, true), UINT32_MAX);
}
