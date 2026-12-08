/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 */

/* #552 K-4: app_config_load_failed() must report a settings backend that cannot
 * be brought up (corrupt / unreadable NVS) — Zephyr's settings_load_subtree()
 * ignores the backend's load result, so the only failure the init can see is
 * settings_subsys_init(). app_config_init() runs at SYS_INIT, before the test. */

#include "app_config.h"

#include <zephyr/settings/settings.h>
#include <zephyr/ztest.h>

#include <errno.h>

/* CONFIG_SETTINGS_CUSTOM: the backend the settings core initialises. */
int settings_backend_init(void)
{
#ifdef TEST_BACKEND_OK
	return 0;
#else
	return -EIO;
#endif
}

ZTEST(config_load, test_load_failed_flag)
{
#ifdef TEST_BACKEND_OK
	zassert_false(app_config_load_failed(), "a healthy boot flagged as failed");
#else
	zassert_true(app_config_load_failed(), "backend init failure not flagged");
#endif
}

ZTEST_SUITE(config_load, NULL, NULL, NULL, NULL, NULL);
