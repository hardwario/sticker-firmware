/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Stubs for the modules app_data.c / app_counters.c / app_lrw_nvm.c call. */

#include "app_hall.h"
#include "app_input.h"
#include "stubs.h"

#include <zephyr/sys/crc.h>

#include <LoRaMac.h>
#include <utilities.h>

#include <string.h>

LoRaMacNvmData_t stub_nvm;
uint32_t stub_hall_left, stub_hall_right, stub_input_a, stub_input_b;
int stub_flash_holds;

uint32_t Crc32(uint8_t *buffer, uint16_t length)
{
	return crc32_ieee(buffer, length);
}

LoRaMacStatus_t LoRaMacMibGetRequestConfirm(MibRequestConfirm_t *mib)
{
	if (mib->Type != MIB_NVM_CTXS) {
		return LORAMAC_STATUS_PARAMETER_INVALID;
	}
	mib->Param.Contexts = &stub_nvm;
	return LORAMAC_STATUS_OK;
}

LoRaMacStatus_t LoRaMacMibSetRequestConfirm(MibRequestConfirm_t *mib)
{
	if (mib->Type != MIB_NVM_CTXS) {
		return LORAMAC_STATUS_PARAMETER_INVALID;
	}
	if (mib->Param.Contexts != &stub_nvm) {
		memcpy(&stub_nvm, mib->Param.Contexts, sizeof(stub_nvm));
	}
	return LORAMAC_STATUS_OK;
}

int app_hall_get_data(struct app_hall_data *data)
{
	memset(data, 0, sizeof(*data));
	data->left_count = stub_hall_left;
	data->right_count = stub_hall_right;
	return 0;
}

void app_hall_set_counts(uint32_t left, uint32_t right)
{
	stub_hall_left = left;
	stub_hall_right = right;
}

int app_input_get_data(struct app_input_data *data)
{
	memset(data, 0, sizeof(*data));
	data->input_a_count = stub_input_a;
	data->input_b_count = stub_input_b;
	return 0;
}

void app_input_set_counts(uint32_t a, uint32_t b)
{
	stub_input_a = a;
	stub_input_b = b;
}

void app_radio_flash_hold(void)
{
	stub_flash_holds++;
}

void app_radio_flash_release(void)
{
}

void app_history_flush(void)
{
}
