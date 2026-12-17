/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_DATA_H_
#define APP_DATA_H_

/* Runtime value store (#596): its own NVS instance on data_partition, apart
 * from the settings NVS in storage_partition (configuration + keys). Holds only
 * values that change while the device runs, so their writes and the NVS garbage
 * collection they cause never move configuration or keys around (#586, #571). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Record IDs. Never reuse or renumber: they are the on-flash format. */
enum app_data_id {
	APP_DATA_ID_COUNTERS = 1,       /* app_counters.c totalizer blob */
	/* 2: reserved (P2P FCnt stays in settings: written once per 256 frames). */
	APP_DATA_ID_LRW_CRYPTO = 16,    /* LoRaMac NVM Crypto (FCntUp reserved) */
	APP_DATA_ID_LRW_MAC_GROUP1 = 17,
	APP_DATA_ID_LRW_REGION_GROUP1 = 18,
	/* Reserved for block-reserved sequence numbers (#597 alarm/event log,
	 * #554 telemetry record_seq); not written yet. */
	APP_DATA_ID_SEQ_ALARM = 32,
	APP_DATA_ID_SEQ_TLM = 33,
};

struct app_data_stats {
	uint32_t writes;  /* successful writes since boot */
	uint32_t bytes;   /* payload bytes of those writes */
	uint32_t errors;  /* failed writes / deletes */
	uint32_t migrated; /* keys moved from storage_partition this boot */
	uint32_t free;    /* free bytes in the active sector (nvs_calc_free_space) */
};

/* Mounted (SYS_INIT, right after the settings load). false: every call returns
 * -ENODEV. */
bool app_data_ready(void);

/* Read the record into buf. Returns the stored length (may differ from len;
 * only min(len, stored) bytes are copied), -ENOENT if absent, or an errno. */
int app_data_read(uint16_t id, void *buf, size_t len);

/* Write the record (NVS skips an identical value). 0 or an errno. */
int app_data_write(uint16_t id, const void *buf, size_t len);

/* Delete the record. 0 (also when absent) or an errno. */
int app_data_delete(uint16_t id);

/* Move the settings key `key` (in storage_partition) of exactly `len` bytes to
 * record `id`: read it, write it here, read it back, then delete the old key.
 * A key still present in storage_partition is always newer than the record
 * here (this firmware never writes it), so it always wins. Returns 1 if moved,
 * 0 if there was nothing to move, or an errno (the old key is then kept). */
int app_data_migrate(const char *key, uint16_t id, size_t len);

/* Raw erase of the whole partition, only for paths that reboot right after
 * (`settings erase`): the mounted NVS state is stale afterwards. */
int app_data_erase_raw(void);

void app_data_get_stats(struct app_data_stats *out);

/* Write every rate-limited value now (counters, LoRaWAN hot groups with the
 * exact FCntUp). Called by LOG_WRN_REBOOTING before a planned reboot and on a
 * low battery. */
void app_data_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_DATA_H_ */
