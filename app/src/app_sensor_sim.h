/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_SENSOR_SIM_H_
#define APP_SENSOR_SIM_H_

/* Debug-only sensor simulation (CONFIG_APP_SENSOR_SIM). Overrides channel values
 * at the end of app_sensor_sample(), so the alarm evaluator, telemetry, history
 * and the event log see them like a real reading. RAM only, lost on reboot.
 * Driven from the shell: `sensor sim ...`. */

#include "app_sensor.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Target: 0 = motherboard, 1..APP_W1_SLOT_COUNT = 1-Wire slot. */
#define APP_SENSOR_SIM_TARGET_MB 0

/* Override channel `ch` of `target` with `value` (physical unit; a counter
 * channel takes the integer part). `type` sets the 1-Wire slot type the values
 * belong to (APP_SENSOR_TYPE_NONE = keep the slot's own type, or dallas when
 * the slot is unbound); ignored for the motherboard. Returns 0 or -EINVAL. */
int app_sensor_sim_set(uint8_t target, uint8_t ch, float value, uint8_t type);

/* Force channel `ch` of `target` absent (NaN, valid bit clear). */
int app_sensor_sim_absent_ch(uint8_t target, uint8_t ch);

/* Force a whole 1-Wire slot absent (present=false, no values). */
int app_sensor_sim_absent_slot(uint8_t target);

/* Drop the override of one channel of `target`. */
int app_sensor_sim_clear(uint8_t target, uint8_t ch);

/* Drop every override (values, absent slots). */
void app_sensor_sim_clear_all(void);

/* Apply the overrides to one sweep's result. Called by app_sensor_sample()
 * under g_app_sensor_data_lock, right before the sweep is published. */
void app_sensor_sim_apply(struct app_sensor_mb *mb, struct app_sensor_w1 *w1);

/* Override state of one channel, for `sensor sim list` and tests. */
enum app_sensor_sim_mode {
	APP_SENSOR_SIM_OFF = 0,
	APP_SENSOR_SIM_VALUE,
	APP_SENSOR_SIM_ABSENT,
};
enum app_sensor_sim_mode app_sensor_sim_get(uint8_t target, uint8_t ch, float *value);
bool app_sensor_sim_slot_absent(uint8_t target);
uint8_t app_sensor_sim_slot_type(uint8_t target);

/* Ramp helper: next value from `cur` one `step` towards `to`, clamped at `to`.
 * Returns false when `cur` already equals `to` (ramp done). */
bool app_sensor_sim_ramp_next(float cur, float to, float step, float *next);

/* GPIO level overrides, read by the drivers' 100 ms poll in place of the pin
 * (level -1 = release to the real pin). Implemented in app_hall.c / app_input.c. */
void app_hall_sim_set(bool left, int level);
void app_input_sim_set(bool a, int level);

/* Momentary motion event on the PIR / accelerometer path (counter + alarm event),
 * implemented in app_sensor.c. `ch` is APP_SENSOR_CH_MOTHERBOARD_PIR_MOTION or
 * ..._ACCEL_MOTION. */
void app_sensor_sim_motion(uint8_t ch);

#ifdef __cplusplus
}
#endif

#endif /* APP_SENSOR_SIM_H_ */
