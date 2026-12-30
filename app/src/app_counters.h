/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_COUNTERS_H_
#define APP_COUNTERS_H_

/* Standard includes */
#include <stdbool.h>
#include <stdint.h>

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
 * (LOG_WRN_REBOOTING -> app_counters_flush()), as does a low battery. An
 * unplanned reset (IWDG, fault, NRST/SWD) loses nothing: the totals are also
 * mirrored in noinit RAM and taken from there on the next boot (#610).
 */

/* Move the v2.0/v2.1 blob out of the settings NVS if present, load the persisted totals and seed
 * them back into app_hall / app_input. Must run AFTER app_hall_init / app_input_init (i.e. after
 * app_sensor_init) so the seed is not clobbered by module init.
 * cold_boot: the reset followed a power-on / brownout, so the RAM mirror (#610)
 * is not trusted. */
int app_counters_init(bool cold_boot);

/* Persist the current totals if they changed since the last save (dirty flag).
 * Pass force=true to write unconditionally (e.g. right after ResetCounters, so
 * the cleared value cannot be resurrected by a reboot). */
int app_counters_save(bool force);

/* Persist the current totals now if they changed, ignoring the rate limit
 * (planned reboot, low battery). */
int app_counters_flush(void);

/* #610: copy the totals to the reset-surviving RAM mirror. app_hall / app_input
 * call their pair on every counter change, inside their data mutex (IRQ lock
 * only, no other lock taken). app_counters_mirror_update() gathers both pairs
 * (must not be called with a hall/input data mutex held). All are no-ops until
 * app_counters_init() has restored the totals. */
void app_counters_mirror_hall(uint32_t left, uint32_t right);
void app_counters_mirror_input(uint32_t input_a, uint32_t input_b);
void app_counters_mirror_update(void);

/* #610: drop the RAM mirror (raw storage erase) so the next boot cannot
 * resurrect the erased totals. */
void app_counters_mirror_invalidate(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_COUNTERS_H_ */
