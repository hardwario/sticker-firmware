/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_CALIBRATION_H_
#define APP_CALIBRATION_H_

#include <stdbool.h>

/* Longest calibration window (minutes, 14 h); matches calibration_duration max. */
#define APP_CALIBRATION_DURATION_MAX_MIN 840

#define APP_CALIBRATION_ACTIVATION_WINDOW_MIN 30

#ifdef __cplusplus
extern "C" {
#endif

bool app_calibration_detect_magnets(void);
void app_calibration_check_trigger(void);
int app_calibration_init(void);
void app_calibration_run(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CALIBRATION_H_ */
