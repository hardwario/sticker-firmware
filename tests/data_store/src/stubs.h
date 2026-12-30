/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STUBS_H_
#define STUBS_H_

#include <stdint.h>

#include <LoRaMac.h>

extern LoRaMacNvmData_t stub_nvm;
extern uint32_t stub_hall_left, stub_hall_right, stub_input_a, stub_input_b;
extern int stub_flash_holds;

/* ZTEST hooks in the modules under test (simulated reboot). */
int app_data_test_reboot(void);
void app_lrw_nvm_test_reset(void);
void app_counters_test_reset(void);
void app_counters_test_power_loss(void);
int lorawan_nvm_data_restore(void);
void lorawan_nvm_data_mgmt_event(uint16_t flags);

#endif /* STUBS_H_ */
