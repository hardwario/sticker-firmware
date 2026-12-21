/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STUBS_H_
#define STUBS_H_

#include <zephyr/lorawan/lorawan.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FAKE_LOG_MAX 32

/* Scripted fake of the Zephyr LoRaWAN API and the LoRaMac MIB. */
struct fake_lrw {
	/* lorawan_get_payload_sizes() */
	uint8_t max_next;
	uint8_t max_now;

	/* lorawan_send(): return values in order, then send_ret_default. */
	int send_ret[FAKE_LOG_MAX];
	int send_ret_n;
	int send_ret_idx;
	int send_ret_default;
	int send_calls;
	uint8_t send_port[FAKE_LOG_MAX];
	uint8_t send_len[FAKE_LOG_MAX];
	enum lorawan_message_type send_type[FAKE_LOG_MAX];

	uint32_t duty_wait_ms; /* lorawan_get_duty_cycle_wait_ms() */

	int link_check_ret;
	int link_check_calls;

	int join_ret;
	int join_calls;
	enum lorawan_act_type join_mode;
	int start_ret;
	int start_calls;
	int set_region_calls;
	bool public_network;

	int set_dr_ret;
	int set_dr_calls;
	int set_dr_last;
	bool adr;
	int min_dr;

	/* LoRaMac MIB */
	int8_t dr;
	int8_t tx_power;
	int8_t def_tx_power;
	int activation; /* ActivationType_t */
	uint32_t dev_addr;
	int mac_busy_polls; /* LoRaMacIsBusy() answers true this many times */
	bool mac_busy_forever;
	int deinit_calls;
	int device_time_calls;
	int mib_set_tx_power_calls;

	/* Registered callbacks */
	struct lorawan_downlink_cb *dl_cb;
	lorawan_dr_changed_cb_t dr_cb;
	lorawan_link_check_ans_cb_t lc_cb;
	lorawan_battery_level_cb_t batt_cb;
};

extern struct fake_lrw g_fake;

/* app_radio / app_* recorders */
struct fake_app {
	int link_result_true;
	int link_result_false;
	int link_up_calls;
	int announce_calls;
	int tx_kick_calls;
	int ready_cb_calls;
	int compose_reset_calls;
	int count[8]; /* enum app_radio_counter */
	int note_send_calls;
	bool note_send_last_sent;
	bool note_send_last_held;
	int duty_charge_calls;
	int duty_held_true;
	int64_t duty_hold_ms;
	uint32_t join_attempts;
	int downlink_calls;
	uint8_t downlink_buf[256];
	size_t downlink_len;
	int margin_calls;
	uint8_t margin_gw;
	int announce_kick_calls;
	int time_event_calls;
	bool time_wanted; /* app_radio_time_wanted() */
	float battery_v;
};

extern struct fake_app g_app;

/* Clear every log/counter; the scripted values go back to a healthy EU868
 * MAC (DR5, budget 51 B, every call succeeding). */
void stubs_reset(void);

/* Script the next lorawan_send() results. */
void fake_send_script(const int *rets, int n);

#endif /* STUBS_H_ */
