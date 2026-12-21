/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Fakes for app_radio_lrw.c: the Zephyr LoRaWAN API (incl. the sticker-zephyr
 * additions), the LoRaMac MIB / crypto calls, a no-op lora0 device, a real
 * radio work queue, and recorders for the app_radio / app_* hooks.
 */

#include "stubs.h"

#include "app_battery.h"
#include "app_clock.h"
#include "app_compose.h"
#include "app_config.h"
#include "app_radio.h"

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/lorawan/lorawan.h>

#include <LoRaMac.h>
#include <LoRaMacCrypto.h>

#include <errno.h>
#include <string.h>

struct app_config g_app_config;
struct fake_lrw g_fake;
struct fake_app g_app;

void stubs_reset(void)
{
	struct lorawan_downlink_cb *dl_cb = g_fake.dl_cb;
	lorawan_dr_changed_cb_t dr_cb = g_fake.dr_cb;
	lorawan_link_check_ans_cb_t lc_cb = g_fake.lc_cb;
	lorawan_battery_level_cb_t batt_cb = g_fake.batt_cb;

	memset(&g_fake, 0, sizeof(g_fake));
	memset(&g_app, 0, sizeof(g_app));

	/* The callbacks are registered once, at init. */
	g_fake.dl_cb = dl_cb;
	g_fake.dr_cb = dr_cb;
	g_fake.lc_cb = lc_cb;
	g_fake.batt_cb = batt_cb;

	g_fake.max_next = 51;
	g_fake.max_now = 51;
	g_fake.dr = 5;
	g_fake.tx_power = 1;
	g_fake.def_tx_power = 1;
	g_fake.activation = ACTIVATION_TYPE_OTAA;
	g_fake.dev_addr = 0x26011234;
	g_fake.public_network = true;
}

void fake_send_script(const int *rets, int n)
{
	__ASSERT_NO_MSG(n <= FAKE_LOG_MAX);
	memcpy(g_fake.send_ret, rets, n * sizeof(int));
	g_fake.send_ret_n = n;
	g_fake.send_ret_idx = 0;
}

/* ---- lora0: a no-op device ---------------------------------------------- */

#define DT_DRV_COMPAT hardwario_lora_emul

static int emul_lora_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

DEVICE_DT_INST_DEFINE(0, emul_lora_init, NULL, NULL, NULL, POST_KERNEL,
		      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

/* ---- Radio work queue ----------------------------------------------------- */

K_THREAD_STACK_DEFINE(m_work_q_stack, 4096);
static struct k_work_q m_work_q;
static bool m_work_q_started;

struct k_work_q *app_radio_work_q(void)
{
	if (!m_work_q_started) {
		k_work_queue_start(&m_work_q, m_work_q_stack, K_THREAD_STACK_SIZEOF(m_work_q_stack),
				   K_PRIO_COOP(2), NULL);
		m_work_q_started = true;
	}
	return &m_work_q;
}

/* ---- Zephyr LoRaWAN API ------------------------------------------------- */

void lorawan_register_battery_level_callback(lorawan_battery_level_cb_t cb)
{
	g_fake.batt_cb = cb;
}

void lorawan_register_downlink_callback(struct lorawan_downlink_cb *cb)
{
	g_fake.dl_cb = cb;
}

void lorawan_register_dr_changed_callback(lorawan_dr_changed_cb_t cb)
{
	g_fake.dr_cb = cb;
}

void lorawan_register_link_check_ans_callback(lorawan_link_check_ans_cb_t cb)
{
	g_fake.lc_cb = cb;
}

int lorawan_join(const struct lorawan_join_config *config)
{
	g_fake.join_calls++;
	g_fake.join_mode = config->mode;
	return g_fake.join_ret;
}

int lorawan_start(void)
{
	g_fake.start_calls++;
	return g_fake.start_ret;
}

int lorawan_send(uint8_t port, uint8_t *data, uint8_t len, enum lorawan_message_type type)
{
	ARG_UNUSED(data);
	int i = g_fake.send_calls++;

	if (i < FAKE_LOG_MAX) {
		g_fake.send_port[i] = port;
		g_fake.send_len[i] = len;
		g_fake.send_type[i] = type;
	}
	if (g_fake.send_ret_idx < g_fake.send_ret_n) {
		return g_fake.send_ret[g_fake.send_ret_idx++];
	}
	return g_fake.send_ret_default;
}

uint32_t lorawan_get_duty_cycle_wait_ms(void)
{
	return g_fake.duty_wait_ms;
}

void lorawan_enable_adr(bool enable)
{
	g_fake.adr = enable;
}

int lorawan_set_channels_mask(uint16_t *channels_mask, size_t channels_mask_size)
{
	ARG_UNUSED(channels_mask);
	ARG_UNUSED(channels_mask_size);
	return 0;
}

int lorawan_set_datarate(enum lorawan_datarate dr)
{
	g_fake.set_dr_calls++;
	g_fake.set_dr_last = (int)dr;
	if (g_fake.set_dr_ret == 0) {
		g_fake.dr = (int8_t)dr;
	}
	return g_fake.set_dr_ret;
}

enum lorawan_datarate lorawan_get_min_datarate(void)
{
	return (enum lorawan_datarate)g_fake.min_dr;
}

void lorawan_get_payload_sizes(uint8_t *max_next_payload_size, uint8_t *max_payload_size)
{
	*max_next_payload_size = g_fake.max_next;
	*max_payload_size = g_fake.max_now;
}

int lorawan_set_region(enum lorawan_region region)
{
	ARG_UNUSED(region);
	g_fake.set_region_calls++;
	return 0;
}

void lorawan_set_public_network(bool enable)
{
	g_fake.public_network = enable;
}

int lorawan_request_device_time(bool force_request)
{
	ARG_UNUSED(force_request);
	g_fake.device_time_calls++;
	return 0;
}

int lorawan_device_time_get(uint32_t *gps_time)
{
	*gps_time = 0;
	return 0;
}

int lorawan_request_link_check(bool force_request)
{
	ARG_UNUSED(force_request);
	g_fake.link_check_calls++;
	return g_fake.link_check_ret;
}

void lorawan_mac_lock(void)
{
}

void lorawan_mac_unlock(void)
{
}

/* ---- LoRaMac ---------------------------------------------------------------- */

LoRaMacStatus_t LoRaMacMibGetRequestConfirm(MibRequestConfirm_t *mib)
{
	switch (mib->Type) {
	case MIB_CHANNELS_DATARATE:
		mib->Param.ChannelsDatarate = g_fake.dr;
		break;
	case MIB_CHANNELS_TX_POWER:
		mib->Param.ChannelsTxPower = g_fake.tx_power;
		break;
	case MIB_CHANNELS_DEFAULT_TX_POWER:
		mib->Param.ChannelsDefaultTxPower = g_fake.def_tx_power;
		break;
	case MIB_NETWORK_ACTIVATION:
		mib->Param.NetworkActivation = (ActivationType_t)g_fake.activation;
		break;
	case MIB_DEV_ADDR:
		mib->Param.DevAddr = g_fake.dev_addr;
		break;
	default:
		return LORAMAC_STATUS_SERVICE_UNKNOWN;
	}
	return LORAMAC_STATUS_OK;
}

LoRaMacStatus_t LoRaMacMibSetRequestConfirm(MibRequestConfirm_t *mib)
{
	switch (mib->Type) {
	case MIB_CHANNELS_DATARATE:
		g_fake.dr = mib->Param.ChannelsDatarate;
		break;
	case MIB_CHANNELS_TX_POWER:
		g_fake.tx_power = mib->Param.ChannelsTxPower;
		g_fake.mib_set_tx_power_calls++;
		break;
	default:
		break;
	}
	return LORAMAC_STATUS_OK;
}

bool LoRaMacIsBusy(void)
{
	if (g_fake.mac_busy_forever) {
		return true;
	}
	if (g_fake.mac_busy_polls > 0) {
		g_fake.mac_busy_polls--;
		return true;
	}
	return false;
}

LoRaMacStatus_t LoRaMacDeInitialization(void)
{
	g_fake.deinit_calls++;
	return LORAMAC_STATUS_OK;
}

LoRaMacCryptoStatus_t LoRaMacCryptoGetFCntUp(uint32_t *currentUp)
{
	*currentUp = 7;
	return LORAMAC_CRYPTO_SUCCESS;
}

/* ---- Settings (only deletes of the LoRaWAN NVM keys) -------------------- */

int settings_delete(const char *name)
{
	ARG_UNUSED(name);
	return -ENOENT;
}

/* ---- app_* ------------------------------------------------------------------ */

float app_battery_last_sample(void)
{
	return g_app.battery_v;
}

int app_clock_set_network_time(uint32_t unix_s)
{
	ARG_UNUSED(unix_s);
	return 0;
}

void app_compose_reset(void)
{
	g_app.compose_reset_calls++;
}

void app_radio_air_begin(void)
{
}

void app_radio_air_end(void)
{
}

void app_radio_announce(void)
{
	g_app.announce_calls++;
}

void app_radio_announce_kick(void)
{
	g_app.announce_kick_calls++;
}

void app_radio_count(enum app_radio_counter c)
{
	if ((int)c < (int)ARRAY_SIZE(g_app.count)) {
		g_app.count[c]++;
	}
}

void app_radio_downlink(const uint8_t *buf, size_t len)
{
	g_app.downlink_calls++;
	g_app.downlink_len = MIN(len, sizeof(g_app.downlink_buf));
	memcpy(g_app.downlink_buf, buf, g_app.downlink_len);
}

void app_radio_duty_charge(uint32_t air_ms)
{
	ARG_UNUSED(air_ms);
	g_app.duty_charge_calls++;
}

void app_radio_duty_init(uint32_t budget_ms)
{
	ARG_UNUSED(budget_ms);
}

void app_radio_get_link(struct app_radio_link *link)
{
	memset(link, 0, sizeof(*link));
}

enum app_radio_state app_radio_get_state(void)
{
	return APP_RADIO_STATE_IDLE;
}

void app_radio_heartbeat_start(void)
{
}

void app_radio_link_result(bool ok)
{
	if (ok) {
		g_app.link_result_true++;
	} else {
		g_app.link_result_false++;
	}
}

void app_radio_link_up(void)
{
	g_app.link_up_calls++;
}

void app_radio_note_downlink(int16_t rssi, int8_t snr)
{
	ARG_UNUSED(rssi);
	ARG_UNUSED(snr);
}

void app_radio_note_duty_hold(int64_t hold_ms)
{
	g_app.duty_hold_ms = hold_ms;
}

void app_radio_note_send(bool sent, bool duty_held)
{
	g_app.note_send_calls++;
	g_app.note_send_last_sent = sent;
	g_app.note_send_last_held = duty_held;
}

void app_radio_set_duty_held(bool held)
{
	if (held) {
		g_app.duty_held_true++;
	}
}

void app_radio_set_join_attempts(uint32_t n)
{
	g_app.join_attempts = n;
}

void app_radio_set_params(uint8_t sf, int datarate, int8_t tx_power_dbm)
{
	ARG_UNUSED(sf);
	ARG_UNUSED(datarate);
	ARG_UNUSED(tx_power_dbm);
}

void app_radio_set_session(uint32_t dev_addr, uint32_t fcnt_up)
{
	ARG_UNUSED(dev_addr);
	ARG_UNUSED(fcnt_up);
}

void app_radio_set_uplink_margin(uint8_t margin, uint8_t gw_count)
{
	ARG_UNUSED(margin);
	g_app.margin_calls++;
	g_app.margin_gw = gw_count;
}

void app_radio_time_event(void)
{
	g_app.time_event_calls++;
}

bool app_radio_time_wanted(void)
{
	return g_app.time_wanted;
}

void app_radio_tx_kick(void)
{
	g_app.tx_kick_calls++;
}
