/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_LRW_NVM_H_
#define APP_LRW_NVM_H_

/* LoRaMac NVM backend (#596, CONFIG_LORAWAN_NVM_APP), see app_lrw_nvm.c. Also
 * provides lorawan_nvm_init/_data_restore/_data_mgmt_event for lorawan.c. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct app_lrw_nvm_stats {
	uint32_t events;        /* NvmDataChange notifications */
	uint32_t crypto_writes; /* Crypto (FCntUp reservation) writes */
	uint32_t group_writes;  /* other group writes (data + settings NVS) */
	uint32_t errors;
	uint32_t reserved; /* stored FCntUp reservation R */
};

/* Store pending hot groups with the exact FCntUp (planned reboot). */
/* Store the DevNonce the next JoinRequest carries (current + 1) before it is
 * sent; LoRaMac reports it only when the join ends. OTAA only. */
int app_lrw_nvm_reserve_devnonce(void);

int app_lrw_nvm_flush(void);

/* Delete the groups in `flags` (LORAMAC_NVM_NOTIFY_FLAG_*) from both stores. */
int app_lrw_nvm_delete(uint16_t flags);

void app_lrw_nvm_get_stats(struct app_lrw_nvm_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* APP_LRW_NVM_H_ */
