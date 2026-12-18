/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* LoRaMac NVM backend (#596, CONFIG_LORAWAN_NVM_APP), replacing Zephyr's
 * lorawan_nvm_settings.c, which wrote the Crypto/MacGroup1/RegionGroup1 groups
 * to the settings NVS (next to configuration and keys) after every uplink.
 *
 * Hot groups (change on every uplink) live in the runtime data store
 * (app_data.c, data_partition):
 *   - Crypto is stored with FCntUp reserved CONFIG_APP_LRW_NVM_FCNT_STEP frames
 *     ahead (R). Invariant: every frame counter sent so far is <= the stored R,
 *     so after any reset LoRaMac resumes at R + 1 and never repeats a counter.
 *     The notification comes after each uplink; once FCntUp + 1 >= R a new
 *     block is stored. Any other Crypto change (join: DevNonce/JoinNonce,
 *     downlink: FCntDown) is stored at once.
 *   - LoRaMac notifies the DevNonce of a JoinRequest only when the join ends
 *     (accept or timeout), ~5-8 s after the TX. app_lrw_nvm_reserve_devnonce()
 *     stores the DevNonce the JoinRequest will carry before it is sent, so a
 *     reset inside the join window never repeats a DevNonce.
 *   - MacGroup1 / RegionGroup1 (ADR ack counter, last TX time, US915 channel
 *     rotation) are stored together with a Crypto write, i.e. at most a block
 *     old after an unplanned reset; downlinks carrying MAC commands store them
 *     immediately (FCntDown changes).
 * Cold groups (MacGroup2, SecureElement, RegionGroup2, ClassB: join, MAC
 * commands, 1.7 KB together - too big for the 4 KB data partition) stay in the
 * settings NVS under the same keys as before, written on change.
 *
 * Upgrade from v2.0/v2.1: the hot groups are moved from the settings keys
 * "lorawan/nvm/<group>" on the first restore (exact FCntUp, so R = FCntUp). */

#include "app_data.h"
#include "app_lrw_nvm.h"
#include "app_log.h"

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

/* LoRaMac includes */
#include <LoRaMac.h>
#include <utilities.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
#include <string.h>

LOG_MODULE_REGISTER(app_lrw_nvm, LOG_LEVEL_INF);

#define BASE "lorawan/nvm"

#define FCNT_STEP ((uint32_t)CONFIG_APP_LRW_NVM_FCNT_STEP)

struct grp {
	const char *name; /* member name = settings key under BASE */
	const char *key;  /* full settings key */
	uint16_t flag;    /* LORAMAC_NVM_NOTIFY_FLAG_* */
	uint16_t data_id; /* 0 = cold group (settings NVS) */
	uint16_t offset;
	uint16_t size;
};

#define GRP(_member, _flag, _id)                                                                   \
	{                                                                                          \
		.name = STRINGIFY(_member),                                                        \
				  .key = BASE                                                      \
				  "/" STRINGIFY(_member), .flag = _flag, .data_id = _id,           \
						.offset = offsetof(LoRaMacNvmData_t, _member),     \
						.size = sizeof(((LoRaMacNvmData_t *)0)->_member),  \
				  }

static const struct grp m_grps[] = {
	GRP(Crypto, LORAMAC_NVM_NOTIFY_FLAG_CRYPTO, APP_DATA_ID_LRW_CRYPTO),
	GRP(MacGroup1, LORAMAC_NVM_NOTIFY_FLAG_MAC_GROUP1, APP_DATA_ID_LRW_MAC_GROUP1),
	GRP(MacGroup2, LORAMAC_NVM_NOTIFY_FLAG_MAC_GROUP2, 0),
	GRP(SecureElement, LORAMAC_NVM_NOTIFY_FLAG_SECURE_ELEMENT, 0),
	GRP(RegionGroup1, LORAMAC_NVM_NOTIFY_FLAG_REGION_GROUP1, APP_DATA_ID_LRW_REGION_GROUP1),
	GRP(RegionGroup2, LORAMAC_NVM_NOTIFY_FLAG_REGION_GROUP2, 0),
	GRP(ClassB, LORAMAC_NVM_NOTIFY_FLAG_CLASS_B, 0),
};

#define HOT_FLAGS                                                                                  \
	(LORAMAC_NVM_NOTIFY_FLAG_CRYPTO | LORAMAC_NVM_NOTIFY_FLAG_MAC_GROUP1 |                     \
	 LORAMAC_NVM_NOTIFY_FLAG_REGION_GROUP1)

static K_MUTEX_DEFINE(m_lock);
/* The Crypto group as last stored (FCntUp = reservation R, valid Crc32). */
static LoRaMacCryptoNvmData_t m_crypto_saved;
static bool m_crypto_valid;
/* Hot groups changed since their last write. */
static uint16_t m_dirty;
static struct app_lrw_nvm_stats m_stats;
/* Set once the session was deleted (reset, a reboot follows): no write may
 * bring the old frame counters back before it. */
static bool m_frozen;

static LoRaMacNvmData_t *get_nvm(void)
{
	MibRequestConfirm_t mib = {.Type = MIB_NVM_CTXS};

	if (LoRaMacMibGetRequestConfirm(&mib) != LORAMAC_STATUS_OK) {
		LOG_ERR("Could not get NVM context");
		return NULL;
	}
	return mib.Param.Contexts;
}

static void crypto_seal(LoRaMacCryptoNvmData_t *c)
{
	c->Crc32 = Crc32((uint8_t *)c, sizeof(*c) - sizeof(c->Crc32));
}

/* True if `cur` differs from the stored copy in anything but FCntUp / Crc32. */
static bool crypto_changed(const LoRaMacCryptoNvmData_t *cur)
{
	LoRaMacCryptoNvmData_t tmp;

	if (!m_crypto_valid) {
		return true;
	}
	memcpy(&tmp, cur, sizeof(tmp));
	tmp.FCntList.FCntUp = m_crypto_saved.FCntList.FCntUp;
	tmp.Crc32 = m_crypto_saved.Crc32;
	return memcmp(&tmp, &m_crypto_saved, sizeof(tmp)) != 0;
}

/* Store Crypto with FCntUp = `reserve` plus every dirty hot group. */
static int store_hot(const LoRaMacNvmData_t *nvm, uint32_t reserve)
{
	LoRaMacCryptoNvmData_t c;
	int ret;

	memcpy(&c, &nvm->Crypto, sizeof(c));
	c.FCntList.FCntUp = reserve;
	crypto_seal(&c);

	ret = app_data_write(APP_DATA_ID_LRW_CRYPTO, &c, sizeof(c));
	if (ret) {
		/* m_crypto_saved stays: the next uplink retries. */
		m_stats.errors++;
		return ret;
	}
	m_crypto_saved = c;
	m_crypto_valid = true;
	m_stats.crypto_writes++;

	for (size_t i = 0; i < ARRAY_SIZE(m_grps); i++) {
		const struct grp *g = &m_grps[i];

		if (g->data_id == 0 || g->flag == LORAMAC_NVM_NOTIFY_FLAG_CRYPTO ||
		    !(m_dirty & g->flag)) {
			continue;
		}
		ret = app_data_write(g->data_id, (const uint8_t *)nvm + g->offset, g->size);
		if (ret) {
			m_stats.errors++;
			continue;
		}
		m_dirty &= ~g->flag;
		m_stats.group_writes++;
	}
	m_dirty &= ~LORAMAC_NVM_NOTIFY_FLAG_CRYPTO;
	return 0;
}

static uint32_t next_reserve(uint32_t fcnt)
{
	return fcnt > UINT32_MAX - FCNT_STEP ? UINT32_MAX : fcnt + FCNT_STEP;
}

/* LoRaMac NvmDataChange callback (lorawan.c), after each MAC cycle. */
void lorawan_nvm_data_mgmt_event(uint16_t flags)
{
	if (flags == LORAMAC_NVM_NOTIFY_FLAG_NONE) {
		return;
	}

	LoRaMacNvmData_t *nvm = get_nvm();

	if (nvm == NULL) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	m_stats.events++;
	if (m_frozen) {
		k_mutex_unlock(&m_lock);
		return;
	}

	/* Cold groups: written on change, as before (settings NVS). */
	for (size_t i = 0; i < ARRAY_SIZE(m_grps); i++) {
		const struct grp *g = &m_grps[i];

		if (g->data_id != 0 || !(flags & g->flag)) {
			continue;
		}
		int ret = settings_save_one(g->key, (const uint8_t *)nvm + g->offset, g->size);

		if (ret) {
			LOG_ERR("Could not save %s: %d", g->name, ret);
			m_stats.errors++;
		} else {
			m_stats.group_writes++;
		}
	}

	m_dirty |= flags & HOT_FLAGS;

	const uint32_t fcnt = nvm->Crypto.FCntList.FCntUp;
	const bool urgent =
		(flags & LORAMAC_NVM_NOTIFY_FLAG_CRYPTO) && crypto_changed(&nvm->Crypto);
	/* The next frame would be fcnt + 1: it must stay <= the stored R. */
	const bool reserve = !m_crypto_valid || fcnt >= m_crypto_saved.FCntList.FCntUp;

	if (urgent || reserve) {
		(void)store_hot(nvm, next_reserve(fcnt));
	}
	k_mutex_unlock(&m_lock);
}

int app_lrw_nvm_reserve_devnonce(void)
{
	LoRaMacNvmData_t *nvm = get_nvm();
	LoRaMacCryptoNvmData_t c;
	int ret;

	if (nvm == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	if (m_frozen) {
		k_mutex_unlock(&m_lock);
		return 0;
	}
	memcpy(&c, &nvm->Crypto, sizeof(c));
	/* LoRaMac increments DevNonce, then sends it (LoRaWAN 1.0.4). */
	c.DevNonce++;
	c.FCntList.FCntUp = m_crypto_valid ? m_crypto_saved.FCntList.FCntUp
					   : next_reserve(nvm->Crypto.FCntList.FCntUp);
	crypto_seal(&c);

	ret = app_data_write(APP_DATA_ID_LRW_CRYPTO, &c, sizeof(c));
	if (ret) {
		m_stats.errors++;
	} else {
		m_crypto_saved = c;
		m_crypto_valid = true;
		m_stats.crypto_writes++;
	}
	k_mutex_unlock(&m_lock);
	return ret;
}

int app_lrw_nvm_flush(void)
{
	LoRaMacNvmData_t *nvm = get_nvm();
	int ret = 0;

	if (nvm == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	/* Planned reboot: store the exact counter (the next boot resumes at
	 * FCntUp + 1, no gap). Only when something is pending. */
	if (!m_frozen && m_crypto_valid &&
	    (m_dirty || crypto_changed(&nvm->Crypto) ||
	     nvm->Crypto.FCntList.FCntUp != m_crypto_saved.FCntList.FCntUp)) {
		ret = store_hot(nvm, nvm->Crypto.FCntList.FCntUp);
	}
	k_mutex_unlock(&m_lock);
	return ret;
}

static int cold_loaded(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
		       void *param)
{
	LoRaMacNvmData_t *nvm = param;

	for (size_t i = 0; i < ARRAY_SIZE(m_grps); i++) {
		const struct grp *g = &m_grps[i];

		if (g->data_id != 0 || key == NULL || strcmp(key, g->name) != 0) {
			continue;
		}
		if (len != g->size || read_cb(cb_arg, (uint8_t *)nvm + g->offset, len) != len) {
			LOG_ERR("Could not read %s (len %u)", g->name, (unsigned)len);
		}
		return 0;
	}
	return 0;
}

int lorawan_nvm_data_restore(void)
{
	LoRaMacNvmData_t *nvm = get_nvm();

	if (nvm == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	/* Upgrade from v2.0/v2.1: move the hot groups out of the settings NVS. */
	for (size_t i = 0; i < ARRAY_SIZE(m_grps); i++) {
		const struct grp *g = &m_grps[i];

		if (g->data_id == 0) {
			continue;
		}
		int ret = app_data_migrate(g->key, g->data_id, g->size);

		if (ret < 0) {
			LOG_ERR("Could not move %s: %d", g->name, ret);
		}
	}

	int ret = settings_load_subtree_direct(BASE, cold_loaded, nvm);

	if (ret) {
		LOG_ERR("Could not load LoRaWAN settings: %d", ret);
	}

	for (size_t i = 0; i < ARRAY_SIZE(m_grps); i++) {
		const struct grp *g = &m_grps[i];

		if (g->data_id == 0) {
			continue;
		}
		ret = app_data_read(g->data_id, (uint8_t *)nvm + g->offset, g->size);
		if (ret >= 0 && ret != g->size) {
			LOG_WRN("%s size mismatch (%d)", g->name, ret);
		}
	}

	/* The stored Crypto carries the reservation R: resume after it. */
	m_crypto_saved = nvm->Crypto;
	m_crypto_valid = Crc32((uint8_t *)&m_crypto_saved,
			       sizeof(m_crypto_saved) - sizeof(uint32_t)) == m_crypto_saved.Crc32;
	m_dirty = 0;

	LOG_INF("LoRaWAN NVM restored: DevNonce %u FCntUp %u", nvm->Crypto.DevNonce,
		nvm->Crypto.FCntList.FCntUp);

	MibRequestConfirm_t mib = {.Type = MIB_NVM_CTXS, .Param.Contexts = nvm};
	LoRaMacStatus_t status = LoRaMacMibSetRequestConfirm(&mib);

	k_mutex_unlock(&m_lock);
	if (status != LORAMAC_STATUS_OK) {
		LOG_ERR("Could not set the NVM context: %d", status);
		return -EINVAL;
	}
	return 0;
}

int lorawan_nvm_init(void)
{
	return settings_subsys_init();
}

int app_lrw_nvm_delete(uint16_t flags)
{
	int ret = 0;

	k_mutex_lock(&m_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(m_grps); i++) {
		const struct grp *g = &m_grps[i];

		if (!(flags & g->flag)) {
			continue;
		}
		/* Both places: a hot group may still sit in the settings NVS when
		 * no restore ran this boot (radio off). */
		int err = settings_delete(g->key);

		if (err && err != -ENOENT) {
			LOG_WRN("settings_delete(%s) failed: %d", g->key, err);
			ret = err;
		}
		if (g->data_id != 0) {
			err = app_data_delete(g->data_id);
			if (err) {
				LOG_WRN("app_data_delete(%s) failed: %d", g->name, err);
				ret = err;
			}
		}
		if (g->flag == LORAMAC_NVM_NOTIFY_FLAG_CRYPTO) {
			m_crypto_valid = false;
			m_frozen = true;
		}
		m_dirty &= ~g->flag;
	}
	k_mutex_unlock(&m_lock);
	return ret;
}

void app_lrw_nvm_get_stats(struct app_lrw_nvm_stats *out)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	*out = m_stats;
	out->reserved = m_crypto_valid ? m_crypto_saved.FCntList.FCntUp : 0;
	k_mutex_unlock(&m_lock);
}

#if defined(CONFIG_ZTEST)
/* Simulated reboot: forget the RAM state. */
void app_lrw_nvm_test_reset(void)
{
	memset(&m_crypto_saved, 0, sizeof(m_crypto_saved));
	m_crypto_valid = false;
	m_dirty = 0;
	m_frozen = false;
	memset(&m_stats, 0, sizeof(m_stats));
}
#endif /* defined(CONFIG_ZTEST) */
