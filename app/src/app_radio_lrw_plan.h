/*
 * Copyright (c) 2026 HARDWARIO a.s.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_RADIO_LRW_PLAN_H_
#define APP_RADIO_LRW_PLAN_H_

/* Pure decisions of the LoRaWAN TX backend (app_radio_lrw.c), kept apart so
 * the unit tests (tests/radio_common) cover them without the LoRaWAN stack. */

#include <stdbool.h>
#include <stdint.h>

/* LinkCheckReq size in FOpts (CID only). */
#define APP_RADIO_LRW_LC_LEN 1

enum app_radio_lrw_plan {
	APP_RADIO_LRW_SEND,       /* the frame goes as it is */
	APP_RADIO_LRW_SEND_LC,    /* the frame goes with a LinkCheckReq in FOpts */
	APP_RADIO_LRW_FLUSH,      /* an empty frame drains FOpts; the frame waits */
	APP_RADIO_LRW_FLUSH_LC,   /* an empty frame carries the LinkCheckReq; the frame waits */
	APP_RADIO_LRW_TOO_BIG,    /* over the budget even after a flush: drop it */
};

/* What to send for a frame of `len` B against the live payload `budget`.
 * `lc`: a LinkCheckReq is due and none is pending. `flushed`: the previous
 * attempt of this frame already sent a flush and it still does not fit.
 * `lc_rode`: a LinkCheckReq of this frame already rode an empty frame; the
 * frame then goes without one, even after the answer cleared the pending flag
 * (else FLUSH_LC repeats forever at len == budget).
 *
 * #552 R-2: a pending MAC command (DeviceTimeReq, MAC answers) shrinks the
 * budget below a compact 11 B frame; an empty frame drains FOpts and the
 * frame fits again on the next attempt (one flush per frame: a sticky answer
 * that stays in FOpts must not loop empty frames).
 * #552 R-1: at the 11 B tier the 1 B LinkCheckReq never fits next to a full
 * frame; it goes alone on an empty frame instead, so the link check is never
 * skipped and the recovery ladder can reach its rejoin. */
static inline enum app_radio_lrw_plan app_radio_lrw_plan(uint16_t len, uint8_t budget, bool lc,
							 bool flushed, bool lc_rode)
{
	lc = lc && !lc_rode;
	if (budget > 0 && len > 0 && len > budget && flushed) {
		return APP_RADIO_LRW_TOO_BIG;
	}
	if (budget == 0 || len == 0 || len > budget) {
		return lc ? APP_RADIO_LRW_FLUSH_LC : APP_RADIO_LRW_FLUSH;
	}
	if (lc) {
		return len + APP_RADIO_LRW_LC_LEN > budget ? APP_RADIO_LRW_FLUSH_LC
							   : APP_RADIO_LRW_SEND_LC;
	}
	return APP_RADIO_LRW_SEND;
}

/* #552 R-3: the DR to restore once the link is back, or -1 for none. With ADR
 * off the recovery ladder lowers the DR through lorawan_set_datarate() and
 * nothing raised it again until a rejoin; `saved` is the DR before its first
 * rung (-1 when no rung lowered it). With ADR on the network restores it. */
static inline int app_radio_lrw_restore_dr(int saved, int current, bool adr)
{
	return (!adr && saved >= 0 && saved > current) ? saved : -1;
}

#endif /* APP_RADIO_LRW_PLAN_H_ */
