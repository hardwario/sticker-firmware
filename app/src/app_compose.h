/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_COMPOSE_H_
#define APP_COMPOSE_H_

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Compose one telemetry frame into `buf` (max `size`, also bounded by the
 * LoRaWAN payload budget). On the first call of a report a consistent snapshot
 * of all sensor groups is taken; each call emits the highest-priority pending
 * groups that fit (whole groups only). *len = encoded length, *more = true when
 * groups remain for a follow-up frame of the same snapshot (send ASAP).
 *
 * Returns 0 on success, -EAGAIN when the payload budget is unknown (pre-join),
 * or -EMSGSIZE on encode failure. */
/* Below this LoRaWAN payload budget (the 11 B tier: US915 DR0, AU915 / AS923
 * DR2 with dwell) telemetry goes out as compact bit-packed frames on
 * APP_COMPOSE_COMPACT_PORT instead of protobuf on the telemetry port. */
#define APP_COMPOSE_COMPACT_BUDGET  20
#define APP_COMPOSE_COMPACT_PORT    11
#define APP_COMPOSE_COMPACT_MAX_LEN 11

int app_compose(uint8_t *buf, size_t size, size_t *len, bool *more);

/* As app_compose(), but with an explicit payload budget instead of the live
 * LoRaWAN one. Lets a test/debug path (e.g. `ats radio compose`) build the exact
 * uplink bytes for a chosen data rate without a network join. budget == 0 still
 * returns -EAGAIN. #340 M16: unlike app_compose(), this never consumes the
 * one-shot post-boot marker (SYSTEM_FLAG_BOOT) — a debug probe run before the
 * real first uplink must not steal it. */
int app_compose_ex(uint8_t *buf, size_t size, size_t *len, bool *more, uint8_t budget);

/* As app_compose_ex(), but a REAL report path (#118 P2P transport, mirroring
 * app_compose()'s own LoRaWAN case): consumes the one-shot post-boot marker
 * like app_compose() does, just against an explicit budget instead of
 * app_radio_lrw_get_max_payload(). Use this, never app_compose_ex(), for any
 * non-debug transport whose payload budget isn't the LoRaWAN one. */
int app_compose_budget(uint8_t *buf, size_t size, size_t *len, bool *more, uint8_t budget);

/* Take a fresh, full reading of every sensor group into `*out` (a complete
 * Telemetry, not budget-split). For a synchronous response such as the Sample
 * command over NFC, where the whole message fits in one frame. Independent of
 * the app_compose() multi-frame state, so it can run off m_work_q. */
struct _Telemetry; /* fwd: real type is the nanopb Telemetry */
void app_compose_snapshot(struct _Telemetry *out);

/* Discard any in-progress snapshot so the next app_compose() starts fresh.
 * Call from the join path: a rejoin must not continue a pre-outage snapshot
 * with stale data and no indication (#93.5). */
void app_compose_reset(void);

/* #553 R-7: a frame of the real report left; consumes the boot flag it carried. */
void app_compose_note_sent(void);

/* fPort of the frame the last app_compose*() call produced: 0 = the default
 * telemetry port, APP_COMPOSE_COMPACT_PORT for a compact frame. */
uint8_t app_compose_port(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_COMPOSE_H_ */
