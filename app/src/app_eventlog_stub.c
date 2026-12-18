/* Alarm log without flash history (debug / provisioning images, #597): no
 * ring and no replay, which would not fit their flash. Each edge still gets a
 * seq and goes at once as an fPort-3 AlarmReport (full format); while the
 * radio holds data frames (link down, announce first) up to STUB_PENDING
 * edges wait in RAM. */

#include "app_eventlog.h"
#include "app_cmd.h"
#include "app_radio.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <errno.h>
#include <string.h>

#define STUB_PENDING  16
#define STUB_RETRY_MS 5000

static struct k_spinlock m_lock;
static struct app_cmd_alarm_event m_ev[STUB_PENDING];
static uint32_t m_at_s[STUB_PENDING];
static uint32_t m_seq[STUB_PENDING];
static uint8_t m_n;
static uint32_t m_next_seq = 1;
static uint32_t m_lost;

static void stub_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(m_work, stub_work_handler);

static void stub_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	int32_t hold = app_radio_data_hold_ms();

	if (hold != 0) {
		if (hold > 0) {
			k_work_reschedule(&m_work, K_MSEC(hold));
		}
		return; /* link down: app_eventlog_kick() releases it */
	}

	struct app_cmd_alarm_event ev[STUB_PENDING];
	uint32_t seq0;
	uint8_t n;
	uint32_t base;
	k_spinlock_key_t key = k_spin_lock(&m_lock);

	n = m_n;
	memcpy(ev, m_ev, n * sizeof(ev[0]));
	seq0 = n ? m_seq[0] : 0;
	base = n ? m_at_s[0] : 0;
	for (uint8_t i = 0; i < n; i++) {
		ev[i].rel_s = m_at_s[i] - base;
		ev[i].seq = (i && m_seq[i] != m_seq[i - 1] + 1) ? m_seq[i] : 0;
	}
	k_spin_unlock(&m_lock, key);
	if (n == 0) {
		return;
	}

	size_t cap = APP_RADIO_TX_SLOT_SIZE;
	uint8_t dr = app_radio_get_max_payload();
	uint8_t buf[APP_RADIO_TX_SLOT_SIZE];
	size_t len = 0;
	uint8_t k = n;
	int ret = -EMSGSIZE;

	if (dr > 0 && dr < cap) {
		cap = dr;
	}
	/* Uptime base: these images keep no unix stamps of their own */
	struct app_cmd_alarm_seq sq = {.first_seq = seq0, .oldest = seq0, .replay = false};

	while (k > 0) {
		ret = app_cmd_build_alarm_report_seq(base, k, false, ev, k, 0, 1, &sq, buf, cap,
						     &len);
		if (ret == 0) {
			break;
		}
		k--;
	}
	if (ret == 0) {
		ret = app_radio_tx_queue(APP_RADIO_FRAME_ALARM, APP_RADIO_TAG_OTHER, 0, buf, len);
	}
	if (ret) {
		k_work_reschedule(&m_work, K_MSEC(STUB_RETRY_MS));
		return;
	}
	key = k_spin_lock(&m_lock);
	m_n -= k;
	memmove(m_ev, &m_ev[k], m_n * sizeof(m_ev[0]));
	memmove(m_at_s, &m_at_s[k], m_n * sizeof(m_at_s[0]));
	memmove(m_seq, &m_seq[k], m_n * sizeof(m_seq[0]));
	bool more = m_n > 0;
	k_spin_unlock(&m_lock, key);
	if (more) {
		k_work_reschedule(&m_work, K_NO_WAIT);
	}
}

void app_eventlog_add(const struct app_cmd_alarm_event *ev, int64_t at_ms)
{
	if (ev == NULL) {
		return;
	}
	int64_t at = at_ms > 0 ? at_ms : k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&m_lock);

	if (m_n < STUB_PENDING) {
		m_ev[m_n] = *ev;
		m_at_s[m_n] = (uint32_t)(at / 1000);
		m_seq[m_n] = m_next_seq;
		m_n++;
	} else {
		m_lost++;
	}
	m_next_seq++;
	k_spin_unlock(&m_lock, key);
	k_work_reschedule(&m_work, K_NO_WAIT);
}

void app_eventlog_kick(void)
{
	k_work_reschedule(&m_work, K_NO_WAIT);
}

bool app_eventlog_flush_pending(void)
{
	return m_n > 0;
}

int app_eventlog_init(void)
{
	return -ENOTSUP;
}

uint16_t app_eventlog_flash_pages(void)
{
	return 0;
}

void app_eventlog_on_clock_sync(uint32_t unix_now)
{
	(void)unix_now;
}

void app_eventlog_flush(void)
{
	app_eventlog_kick();
}

int app_eventlog_request(uint32_t from_unix, uint32_t to_unix)
{
	(void)from_unix;
	(void)to_unix;
	return -ENODATA;
}

int app_eventlog_request_ranges(const uint32_t *pairs, size_t n_pairs)
{
	(void)pairs;
	(void)n_pairs;
	return -ENODATA;
}

void app_eventlog_request_priority(bool priority)
{
	ARG_UNUSED(priority);
}

int app_eventlog_request_seqs(const uint32_t *seqs, size_t n)
{
	(void)seqs;
	(void)n;
	return -ENODATA;
}

void app_eventlog_frame_dropped(const uint8_t *buf, size_t len)
{
	(void)buf;
	(void)len;
}

int app_eventlog_export(uint32_t start_seq, uint32_t from_unix, uint32_t to_unix,
			struct app_cmd_alarm_event *ev, size_t max, struct app_eventlog_page *page)
{
	(void)start_seq;
	(void)from_unix;
	(void)to_unix;
	(void)ev;
	(void)max;
	(void)page;
	return -ENODATA;
}

uint32_t app_eventlog_pending(void)
{
	return m_n;
}

uint32_t app_eventlog_lost(void)
{
	return m_lost;
}

uint32_t app_eventlog_last_seq(void)
{
	return m_next_seq - 1;
}

bool app_eventlog_active(void)
{
	return false;
}
