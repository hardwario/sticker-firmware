/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_COUNTERS_H_
#define APP_COUNTERS_H_

/* Standard includes */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Persist the hall/input pulse totalizers across reboots and power loss.
 *
 * The live counters live in RAM (app_hall / app_input). This module mirrors
 * them to the runtime data store (app_data.h, data_partition, #596) so a reset,
 * FUOTA, battery swap or brownout does not silently zero a metering total.
 *
 * Save cadence (all independent of the LoRaWAN join state, so counters persist
 * even on a device that never joins): offered on every sensor sample
 * (app_sensor) and report (app_report), written only when changed and at most
 * once per CONFIG_APP_COUNTERS_SAVE_INTERVAL (#586, flash wear). A power cut
 * loses at most that window of pulses; planned reboots flush
 * (LOG_WRN_REBOOTING -> app_counters_flush()), as does a low battery.
 */

/* Move the v2.0/v2.1 blob out of the settings NVS if present, load the persisted totals and seed them back
 * into app_hall / app_input. Must run AFTER app_hall_init / app_input_init
 * (i.e. after app_sensor_init) so the seed is not clobbered by module init. */
int app_counters_init(void);

/* Persist the current totals if they changed since the last save (dirty flag).
 * Pass force=true to write unconditionally (e.g. right after ResetCounters, so
 * the cleared value cannot be resurrected by a reboot). */
int app_counters_save(bool force);

/* Persist the current totals now if they changed, ignoring the rate limit
 * (planned reboot, low battery). */
int app_counters_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_COUNTERS_H_ */
