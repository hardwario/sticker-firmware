/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_eventlog.h"
#include "app_alarm_types.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_log.h"
#include "app_radio.h"

#if defined(__has_include) && __has_include("app_clock.h")
#include "app_clock.h"
#define APP_EVENTLOG_HAVE_CLOCK 1
#endif

/* Zephyr includes */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(app_eventlog, LOG_LEVEL_DBG);

/* Alarm log (#597): every alarm edge gets a seq and lands here; batches go on
 * fPort 3 after alarm_send_count new edges or alarm_send_interval seconds
 * (whichever comes first, NO_DATA / SENSOR_MISMATCH at once), on both radios.
 *
 * Page ring at the top of history_partition (log_split % of it, at least 2
 * pages; history keeps the bottom), or two small RAM pages with log_split 0
 * (no replay across a reboot). Every page opens with a 16 B header and a fix-up double
 * word, followed by 126 fixed 16 B records. Records hold their own time: unix
 * seconds in a segment opened with the clock synced, else this boot's uptime
 * seconds, turned into unix by the segment's fix-up offset (programmed once at
 * the clock sync). A segment from an earlier boot without a fix-up keeps
 * unsynced (uptime) times. A page opens with segment 0 (fix-up in the double
 * word after the header). A later boot goes on in the head page (#593): a
 * BOOT record opens its segment (unless both the head and the clock are
 * synced, EL-8), and a SEGFIX record later in the page fixes it; one slot is
 * kept free for that SEGFIX while it is due. SENT records go in the head page
 * whenever it has room.
 *
 * What was uploaded is remembered by SENT records (rule 0xFD, value = the
 * absolute ordinal of the first record not uploaded yet), so unsent events
 * survive a reboot. Ordinal = page seq * EV_RPP + record index.
 *
 * Event seq: every event gets the next number of a global counter that never
 * restarts. A page header holds the seq of its first event (ev_first); the
 * following events of the page (every slot but SENT records, torn ones
 * included) count on by one, so no record grows. A jump in the numbering (an
 * edge dropped from the pending queue) is a GAP record (value = seqs skipped). After a reboot the
 * counter goes on from the head page's last seq + 1. */
#define EV_PAGE_SIZE     2048
#define EV_TOTAL_PAGES   (FIXED_PARTITION_SIZE(history_partition) / EV_PAGE_SIZE)
#define EV_MAGIC         0x45564c32 /* "EVL2": header carries ev_first */
#define EV_HDR_SIZE      16
#define EV_FIXUP_OFF     EV_HDR_SIZE
#define EV_DATA_OFF      (EV_HDR_SIZE + 8)
#define EV_REC_SIZE      16
#define EV_RPP           ((EV_PAGE_SIZE - EV_DATA_OFF) / EV_REC_SIZE) /* 126 */
#define EV_REC_MARK      0xA5
#define EV_FIXUP_MARK    0x5A
#define EV_RULE_SENT     0xFD
#define EV_RULE_GAP      0xFC /* value = seqs dropped before the next event (EL-8) */
#define EV_RULE_BOOT     0xFB /* a later boot's segment starts after it: value bit 0 = synced */
#define EV_RULE_SEGFIX   0xFA /* value = unix - uptime of the segment it is in */
#define EV_SEG_MAX       4    /* segments (boots) per page */
/* log_split 0: the log lives in RAM only (lost on a reboot). */
#define EV_RAM_PAGES     2
#define EV_RAM_RPP       24
#define EV_RAM_PAGE_SIZE (EV_DATA_OFF + EV_RAM_RPP * EV_REC_SIZE)
#define EV_PAGES_MAX     MAX(EV_TOTAL_PAGES, EV_RAM_PAGES)
/* ev_rec.has_value flags. */
#define EV_F_VALUE       BIT(0) /* value present */
#define EV_F_BOOT        BIT(1) /* AlarmEvent.boot (#601) */

/* Events uploaded per batch (one AlarmReport sequence of pages). */
#define EVENTLOG_CHUNK          64
/* Room of one AlarmReport frame (APP_RADIO_TX_SLOT_SIZE). */
#define EVENTLOG_FRAME_MAX      APP_RADIO_TX_SLOT_SIZE
/* AlarmReport.events max_count (app_config.options.in). */
#define EVENTLOG_PAGE_EVENTS    8
/* Worst-case (one-byte varint) page numbers for the layout pass. */
#define EVENTLOG_PAGE_BOUND     127
/* Answer slots left free while a batch streams: one page queued at most, so
 * an alarm or a command response waits for one page, not three (#569). */
#define EVENTLOG_ANSWER_RESERVE (APP_RADIO_TX_QUEUE_DEPTH - 1)
/* A page that found no free slot is tried again after this. */
#define EVENTLOG_RETRY_MS       5000
/* Poll cadence while neither trigger is armed (picks up a config change). */
#define EVENTLOG_IDLE_POLL_S    60
/* Not even one event fits the link budget (US915 DR0): try again after this. */
#define EVENTLOG_NOFIT_RETRY_MS 60000
/* Edges waiting for the flash writer (alarm context never writes flash). The
 * writer runs at the lowest priority, so a burst from a higher-priority thread
 * (all 16 rules plus no-data watchdogs flipping in one poll) queues up here
 * before the first record is written: size for that, not for the average. */
#define EVENTLOG_PENDING        32

struct ev_hdr {
	uint32_t magic;
	uint32_t seq;
	uint8_t synced;    /* 1: records carry unix time */
	uint8_t split;     /* log_split the ring was laid out for */
	uint32_t ev_first; /* seq of the page's first event */
	uint16_t crc;      /* crc16-ccitt over the preceding 14 bytes */
} __packed;
BUILD_ASSERT(sizeof(struct ev_hdr) == EV_HDR_SIZE, "event page header must be 16 B");

struct ev_fixup {
	uint32_t offset; /* unix - uptime (s) */
	uint8_t mark;
	uint8_t rsv;
	uint16_t crc;
} __packed;
BUILD_ASSERT(sizeof(struct ev_fixup) == 8, "fix-up must be one double word");

struct ev_rec {
	uint32_t time; /* unix (synced page) or uptime seconds */
	int32_t value;
	uint8_t rule;
	uint8_t slot;
	uint8_t channel;
	uint8_t edge;
	uint8_t type;
	uint8_t sensor_type;
	uint8_t has_value; /* EV_F_* */
	uint8_t mark;      /* EV_REC_MARK; 0xFF = unwritten */
} __packed;
BUILD_ASSERT(sizeof(struct ev_rec) == EV_REC_SIZE, "event record must be 16 B");

/* One boot's run of records in a page (#593). */
struct ev_seg {
	uint8_t start;   /* first record index */
	uint8_t flags;   /* EVP_* */
	uint32_t offset; /* fix-up offset (valid with EVP_FIXED) */
};
struct ev_page {
	uint32_t seq;
	uint32_t ev_first; /* seq of the first event */
	uint16_t phys;
	uint8_t nrec;  /* written records */
	uint8_t nseg;  /* segments, >= 1 */
	uint32_t ev_n; /* seqs spanned (events, torn slots, GAP values) */
	struct ev_seg seg[EV_SEG_MAX];
};
#define EVP_SYNCED   BIT(0) /* records carry unix time */
#define EVP_FIXED    BIT(1) /* fix-up offset known (flash or this boot's clock) */
#define EVP_CUR_BOOT BIT(2) /* opened during this boot */
#define EVP_FIXUP_WR BIT(3) /* fix-up (double word or SEGFIX) still to be written */

/* m_lock: ring state, held by the event-log queue across flash writes (which
 * wait for the radio, app_radio_flash_hold()). Callers from the alarm, radio
 * and downlink paths (sysworkq, main, radio thread) must never take it: they
 * only touch the inbox below under the short m_in_lock (EL-1, #551). */
static K_MUTEX_DEFINE(m_lock);
static struct k_spinlock m_in_lock;

static const struct flash_area *m_fa;
static off_t m_base; /* offset of the ring in the partition */
static uint16_t m_npages;
static bool m_ready;
static bool m_ram;     /* log_split 0: pages in m_ram_buf */
static size_t m_psize; /* page size */
static uint8_t m_rpp;  /* records per page */
static uint8_t m_ram_buf[EV_RAM_PAGES * EV_RAM_PAGE_SIZE];

static struct ev_page m_pages[EV_PAGES_MAX]; /* [0] = oldest .. [n-1] = head */
static uint16_t m_nlive;
static uint32_t m_next_seq;
static uint16_t m_last_phys;
static bool m_head_open; /* the head page takes this boot's events */

static uint32_t m_sent_abs;  /* first ordinal not uploaded yet */
static uint32_t m_lost;      /* unsent events overwritten by the ring */
static uint32_t m_pend_lost; /* edges dropped on a full pending queue (m_in_lock) */
static uint32_t m_ev_next;   /* seq of the next edge app_eventlog_add() takes (m_in_lock) */
static uint32_t m_ev_wr;     /* seq the next written event continues the head with */
static uint16_t m_unsent;    /* events at/after m_sent_abs */
static atomic_t m_new;       /* edges since the last batch (count trigger) */
static atomic_t m_immediate; /* an edge of an immediate type is waiting */
static int64_t m_first_ms;   /* uptime of the first edge since the last batch (m_in_lock) */
static atomic_t m_force;
/* Clock sync waiting for the writer (m_in_lock). */
static bool m_sync_pend;
static uint32_t m_sync_off;

/* Edges queued by app_eventlog_add() for the writer work (m_in_lock). */
struct pend_ev {
	struct app_cmd_alarm_event ev;
	int64_t at_ms;
	uint32_t seq;
};
static struct pend_ev m_pend[EVENTLOG_PENDING];
static uint8_t m_pend_n;

/* Upload in progress: a chunk of selected records, paged up front. */
static struct app_cmd_alarm_event m_tx[EVENTLOG_CHUNK];
static uint32_t m_tx_seq[EVENTLOG_CHUNK];
static uint8_t m_tx_page_n[EVENTLOG_CHUNK];
static uint8_t m_tx_fmt; /* enum app_config_event_format of the loaded chunk */
static uint16_t m_tx_total;
static uint16_t m_tx_first;
static uint8_t m_tx_pages;
static bool m_tx_nofit; /* not even one event fits the budget */

/* Pages handed to the radio, to re-send one the radio drops over budget. */
#define EVENTLOG_SENT_LOG 8
struct sent_page {
	uint32_t crc;
	uint32_t first_seq;
	uint32_t seq_last;
	bool auto_rp; /* a re-send of dropped frames: never re-sent again */
};
static struct sent_page m_sent_log[EVENTLOG_SENT_LOG];
static uint8_t m_sent_log_wr;
static uint8_t m_tx_page;
static uint32_t m_tx_base;
static bool m_tx_synced;

/* Scan cursor of the running upload. */
static bool m_up_active;
static bool m_up_replay;
static uint32_t m_up_next_abs; /* next ordinal to look at */
static uint32_t m_up_end_abs;  /* stop before this ordinal */
static bool m_up_any;          /* the running replay found an event */

/* What a replay selects (req_events). */
enum sel_kind {
	SEL_TIME,
	SEL_RANGES,
	SEL_SEQS
};
#define SEL_MAX_RANGES 8
#define SEL_MAX_SEQS   20
struct sel {
	uint8_t kind;
	uint8_t n;
	uint32_t from, to;               /* SEL_TIME */
	uint32_t rng[SEL_MAX_RANGES][2]; /* SEL_RANGES: seq_from, count */
	uint32_t seqs[SEL_MAX_SEQS];     /* SEL_SEQS */
};
static struct sel m_up_sel;
static bool m_req;
static struct sel m_req_sel;
/* N-5: req_events.priority of m_req; the running replay skips the bulk reserve */
static bool m_req_priority;
static bool m_up_priority;
/* A priority req_events came while a replay runs: that replay, held by the
 * reserve, would block it, so it goes past the reserve too. */
static atomic_t m_prio_boost;
/* Frames the radio dropped (over budget, abandoned): re-sent before m_req,
 * kept apart so a req_events downlink does not replace them. */
static bool m_drop;
static struct sel m_drop_sel;
static bool m_up_auto; /* the running replay re-sends dropped frames */

static struct k_work_delayable m_flush_work;
static struct k_work m_write_work;
/* Own queue: flash erase/program may wait for the radio (app_radio_flash_hold). */
static K_THREAD_STACK_DEFINE(m_q_stack, 1536);
static struct k_work_q m_q_obj;
static struct k_work_q *const m_q = &m_q_obj;

/* ---- split ---------------------------------------------------------------- */

static uint8_t split_pct(void)
{
	return (uint8_t)CLAMP(g_app_config.log_split, 0, 100);
}

/* Flash pages for `pct` % of the partition: 0 (RAM only) or at least 2. */
static uint16_t split_pages(int pct)
{
	if (pct <= 0) {
		return 0;
	}
	return (uint16_t)MAX(2, (EV_TOTAL_PAGES * MIN(pct, 100) + 50) / 100);
}

uint16_t app_eventlog_flash_pages(void)
{
	/* Debug/provisioning images overlap history_partition: never touch it */
	if (!IS_ENABLED(CONFIG_APP_HISTORY_FLASH)) {
		return 0;
	}
	return split_pages(split_pct());
}

/* The split the flash is laid out for, kept in settings so a change erases
 * the whole partition (history and event log) on the next boot. */
static int m_saved_split = -1; /* -1: never stored (all history) */
/* #596: the partition size (pages) the rings were laid out for. Not stored
 * before #596, when history_partition had 16 pages: a missing value is a
 * geometry change too (the event log sits at the top and would move). */
static int m_saved_pages = -1;

static int split_set(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	uint8_t v;

	if (len != sizeof(v) || read_cb(cb_arg, &v, sizeof(v)) <= 0) {
		return 0;
	}
	if (strcmp(key, "split") == 0) {
		m_saved_split = v;
	} else if (strcmp(key, "pages") == 0) {
		m_saved_pages = v;
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(app_evlog, "evlog", NULL, split_set, NULL, NULL);

/* ---- flash helpers -------------------------------------------------------- */

static off_t page_off(uint16_t phys)
{
	return m_base + (off_t)phys * (off_t)m_psize;
}

static int ev_read(off_t off, void *data, size_t len)
{
	if (m_ram) {
		memcpy(data, &m_ram_buf[off], len);
		return 0;
	}
	return flash_area_read(m_fa, off, data, len);
}

static int ev_write(off_t off, const void *data, size_t len)
{
	if (m_ram) {
		memcpy(&m_ram_buf[off], data, len);
		return 0;
	}
	app_radio_flash_hold();
	int ret = flash_area_write(m_fa, off, data, len);
	app_radio_flash_release();
	return ret;
}

static int ev_erase(off_t off, size_t len)
{
	if (m_ram) {
		memset(&m_ram_buf[off], 0xFF, len);
		return 0;
	}
	app_radio_flash_hold();
	int ret = flash_area_erase(m_fa, off, len);
	app_radio_flash_release();
	return ret;
}

static void hdr_crc_set(struct ev_hdr *h)
{
	h->crc = crc16_ccitt(0xffff, (const uint8_t *)h, offsetof(struct ev_hdr, crc));
}

static bool hdr_valid(const struct ev_hdr *h)
{
	return h->magic == EV_MAGIC &&
	       h->crc == crc16_ccitt(0xffff, (const uint8_t *)h, offsetof(struct ev_hdr, crc));
}

static uint32_t page_abs(const struct ev_page *p, uint8_t idx)
{
	return p->seq * EV_RPP + idx;
}

static bool now_unix(uint32_t *out)
{
#ifdef APP_EVENTLOG_HAVE_CLOCK
	return app_clock_get_unix(out) == 0;
#else
	ARG_UNUSED(out);
	return false;
#endif
}

static uint32_t now_up_s(void)
{
	return (uint32_t)(k_uptime_get() / 1000);
}

/* ---- mount ---------------------------------------------------------------- */

static int read_rec(const struct ev_page *p, uint8_t idx, struct ev_rec *r)
{
	return ev_read(page_off(p->phys) + EV_DATA_OFF + idx * EV_REC_SIZE, r, sizeof(*r));
}

static bool rec_erased(const struct ev_rec *r)
{
	const uint8_t *b = (const uint8_t *)r;

	for (size_t i = 0; i < sizeof(*r); i++) {
		if (b[i] != 0xFF) {
			return false;
		}
	}
	return true;
}

/* Records in a page: the first fully erased slot ends it (a torn record —
 * not erased, bad mark — is skipped on read but still counts). */
/* Seqs slot k spans: SENT 0, GAP its value, an event or torn slot 1. */
static uint32_t rec_span(const struct ev_page *p, uint8_t k)
{
	struct ev_rec r;

	if (read_rec(p, k, &r) == 0 && r.mark == EV_REC_MARK) {
		if (r.rule == EV_RULE_SENT || r.rule == EV_RULE_BOOT || r.rule == EV_RULE_SEGFIX) {
			return 0;
		}
		if (r.rule == EV_RULE_GAP) {
			return (uint32_t)r.value;
		}
	}
	return 1;
}

/* Records, seqs spanned and segments of a mounted page (seg[0] set). */
static void scan_page(struct ev_page *p)
{
	struct ev_rec r;

	p->nrec = 0;
	p->ev_n = 0;
	for (uint8_t k = 0; k < m_rpp; k++) {
		if (read_rec(p, k, &r) || rec_erased(&r)) {
			break;
		}
		p->nrec++;
		if (r.mark != EV_REC_MARK) {
			p->ev_n++; /* torn slot */
			continue;
		}
		if (r.rule == EV_RULE_BOOT && p->nseg < EV_SEG_MAX) {
			p->seg[p->nseg++] = (struct ev_seg){
				.start = (uint8_t)(k + 1),
				.flags = (r.value & 1) ? EVP_SYNCED : 0,
			};
		} else if (r.rule == EV_RULE_SEGFIX) {
			struct ev_seg *s = &p->seg[p->nseg - 1];

			if (!(s->flags & EVP_SYNCED)) {
				s->offset = (uint32_t)r.value;
				s->flags |= EVP_FIXED;
			}
		}
		p->ev_n += rec_span(p, k);
	}
}

/* Segment holding record `idx`. */
static const struct ev_seg *seg_of(const struct ev_page *p, uint8_t idx)
{
	uint8_t i = p->nseg - 1;

	while (i > 0 && p->seg[i].start > idx) {
		i--;
	}
	return &p->seg[i];
}

/* A slot kept free on page `p` for this boot's SEGFIX (#593). */
static uint8_t page_reserve(const struct ev_page *p)
{
	const struct ev_seg *s = &p->seg[p->nseg - 1];

	return (p->nseg > 1 && (s->flags & EVP_CUR_BOOT) && !(s->flags & (EVP_SYNCED | EVP_FIXED)))
		       ? 1
		       : 0;
}

static void insert_sorted(const struct ev_page *pg)
{
	uint16_t i = m_nlive;

	while (i > 0 && m_pages[i - 1].seq > pg->seq) {
		m_pages[i] = m_pages[i - 1];
		i--;
	}
	m_pages[i] = *pg;
	m_nlive++;
}

static bool rec_is_event(const struct ev_page *p, uint8_t k, struct ev_rec *r)
{
	return read_rec(p, k, r) == 0 && r->mark == EV_REC_MARK && r->rule != EV_RULE_SENT &&
	       r->rule != EV_RULE_GAP && r->rule != EV_RULE_BOOT && r->rule != EV_RULE_SEGFIX;
}

/* Events at or after the upload position. */
static uint16_t count_unsent(void)
{
	uint16_t n = 0;

	for (uint16_t i = 0; i < m_nlive; i++) {
		for (uint8_t k = 0; k < m_pages[i].nrec; k++) {
			struct ev_rec r;

			if (page_abs(&m_pages[i], k) >= m_sent_abs &&
			    rec_is_event(&m_pages[i], k, &r)) {
				n++;
			}
		}
	}
	return n;
}

static void mount(void)
{
	m_nlive = 0;
	m_next_seq = 1;
	m_last_phys = m_npages - 1;

	for (uint16_t phys = 0; phys < m_npages; phys++) {
		struct ev_hdr h;
		struct ev_fixup f;

		if (ev_read(page_off(phys), &h, sizeof(h)) || !hdr_valid(&h)) {
			continue;
		}
		struct ev_page pg = {.seq = h.seq, .ev_first = h.ev_first, .phys = phys, .nseg = 1};

		if (h.synced) {
			pg.seg[0].flags |= EVP_SYNCED;
		} else if (ev_read(page_off(phys) + EV_FIXUP_OFF, &f, sizeof(f)) == 0 &&
			   f.mark == EV_FIXUP_MARK &&
			   f.crc == crc16_ccitt(h.crc, (const uint8_t *)&f,
						offsetof(struct ev_fixup, crc))) {
			pg.seg[0].offset = f.offset;
			pg.seg[0].flags |= EVP_FIXED;
		}
		scan_page(&pg);
		insert_sorted(&pg);
		if (h.seq >= m_next_seq) {
			m_next_seq = h.seq + 1;
			m_last_phys = phys;
		}
	}

	/* Upload position: the newest SENT record. */
	m_sent_abs = m_nlive ? page_abs(&m_pages[0], 0) : 0;
	for (uint16_t i = 0; i < m_nlive; i++) {
		for (uint8_t k = 0; k < m_pages[i].nrec; k++) {
			struct ev_rec r;

			if (read_rec(&m_pages[i], k, &r) == 0 && r.mark == EV_REC_MARK &&
			    r.rule == EV_RULE_SENT) {
				m_sent_abs = MAX(m_sent_abs, (uint32_t)r.value);
			}
		}
	}
	m_unsent = count_unsent();
	atomic_set(&m_new, m_unsent);
	m_first_ms = k_uptime_get();
	/* Seq goes on after the newest event (1 on an empty ring). */
	m_ev_next = 1;
	if (m_nlive) {
		const struct ev_page *hd = &m_pages[m_nlive - 1];

		m_ev_next = MAX(hd->ev_first + hd->ev_n, 1);
	}
	m_ev_wr = m_ev_next;
	LOG_INF("Alarm log: %u page(s)%s, %u unsent, next seq %u", m_nlive, m_ram ? " (RAM)" : "",
		m_unsent, m_ev_next);
}

/* ---- append (writer work only) ------------------------------------------- */

/* Open a new head page (the oldest is erased when the ring is full). */
static int open_page(uint32_t ev_first)
{
	uint16_t phys = (m_last_phys + 1) % m_npages;

	if (m_nlive == m_npages) {
		/* Dropping the oldest page: its unsent events are lost. */
		struct ev_page *old = &m_pages[0];

		for (uint8_t k = 0; k < old->nrec; k++) {
			struct ev_rec r;

			if (page_abs(old, k) >= m_sent_abs && rec_is_event(old, k, &r)) {
				m_lost++;
				if (m_unsent) {
					m_unsent--;
				}
			}
		}
		memmove(&m_pages[0], &m_pages[1], (m_nlive - 1) * sizeof(m_pages[0]));
		m_nlive--;
		if (m_lost) {
			LOG_WRN("Alarm log full: %u unsent event(s) lost", m_lost);
		}
	}

	int ret = ev_erase(page_off(phys), m_psize);

	if (ret) {
		return ret;
	}

	uint32_t u;
	struct ev_hdr h = {
		.magic = EV_MAGIC,
		.seq = m_next_seq,
		.synced = now_unix(&u) ? 1 : 0,
		.split = split_pct(),
		.ev_first = ev_first,
	};

	hdr_crc_set(&h);
	ret = ev_write(page_off(phys), &h, sizeof(h));
	if (ret) {
		return ret;
	}

	struct ev_page pg = {.seq = m_next_seq, .ev_first = ev_first, .phys = phys, .nseg = 1};

	pg.seg[0].flags = EVP_CUR_BOOT | (h.synced ? EVP_SYNCED : 0);
	m_pages[m_nlive++] = pg;
	m_next_seq++;
	m_last_phys = phys;
	m_head_open = true;
	if (m_sent_abs < page_abs(&m_pages[0], 0)) {
		m_sent_abs = page_abs(&m_pages[0], 0);
	}
	return 0;
}

/* Where event `seq` goes: the head page (take), behind a BOOT record opening
 * this boot's segment (marker), and whether that segment carries unix time
 * (synced). Without take, append_event() opens a new page. */
struct head_plan {
	bool take;
	bool marker;
	bool synced;
};

static struct head_plan plan_head(uint32_t seq)
{
	struct head_plan pl = {0};
	struct ev_page *h = m_nlive ? &m_pages[m_nlive - 1] : NULL;
	uint32_t u;

	if (h == NULL || seq < m_ev_wr) {
		return pl;
	}
	bool clk = now_unix(&u);
	const struct ev_seg *last = &h->seg[h->nseg - 1];
	unsigned int need = 1 + (seq > m_ev_wr ? 1 : 0);

	if (m_head_open) {
		/* This boot already writes here (its own or a synced segment) */
		pl.synced = (last->flags & EVP_SYNCED) != 0;
		need += page_reserve(h);
	} else if ((last->flags & EVP_SYNCED) && clk) {
		pl.synced = true; /* EL-8: unix time goes on in the same segment */
	} else {
		/* #593: a new segment in the head page instead of a new page */
		if (h->nseg >= EV_SEG_MAX) {
			return pl;
		}
		pl.marker = true;
		pl.synced = clk;
		need += 1 + (clk ? 0 : 1); /* BOOT + the slot for its SEGFIX */
	}
	pl.take = h->nrec + need <= m_rpp;
	return pl;
}

static int rec_write(struct ev_page *h, const struct ev_rec *in)
{
	struct ev_rec r = *in;

	r.mark = EV_REC_MARK;
	int ret = ev_write(page_off(h->phys) + EV_DATA_OFF + h->nrec * EV_REC_SIZE, &r, sizeof(r));

	h->nrec++; /* a failed write leaves a torn slot behind; it is skipped */
	return ret;
}

/* Append event `r` (time still unset) with `seq`, which happened at uptime
 * second `up`: stamped unix when its segment is synced, else uptime. */
static int append_event(struct ev_rec *r, uint32_t seq, uint32_t up)
{
	struct head_plan pl = plan_head(seq);
	uint32_t u;
	bool clk = now_unix(&u);

	if (seq != m_ev_wr) {
		LOG_WRN("Alarm log: seq %u..%u missing", m_ev_wr, seq - 1);
	}
	if (!pl.take) {
		int ret = open_page(seq);

		if (ret) {
			LOG_ERR_CALL_FAILED_INT("open_page", ret);
			return ret;
		}
		pl.synced = (m_pages[m_nlive - 1].seg[0].flags & EVP_SYNCED) != 0;
	}

	struct ev_page *h = &m_pages[m_nlive - 1];

	if (pl.take && pl.marker) {
		struct ev_rec b = {
			.time = now_up_s(), .value = pl.synced ? 1 : 0, .rule = EV_RULE_BOOT};

		(void)rec_write(h, &b);
		h->seg[h->nseg++] = (struct ev_seg){
			.start = h->nrec,
			.flags = EVP_CUR_BOOT | (pl.synced ? EVP_SYNCED : 0),
		};
	}
	if (pl.take && seq > m_ev_wr) {
		/* EL-8: a GAP record keeps the page instead of opening one. */
		struct ev_rec g = {
			.time = now_up_s(), .value = (int32_t)(seq - m_ev_wr), .rule = EV_RULE_GAP};

		(void)rec_write(h, &g);
		h->ev_n += seq - m_ev_wr;
	}
	r->time = (pl.synced && clk) ? u - (now_up_s() - up) : up;
	int ret = rec_write(h, r);

	h->ev_n++; /* a torn event slot still holds its seq */
	m_ev_wr = seq + 1;
	m_head_open = true;
	return ret;
}

/* Append a SENT record: in the head page when it has room past the reserve. */
static int append_sent(uint32_t abs)
{
	struct ev_rec r = {.time = now_up_s(), .value = (int32_t)abs, .rule = EV_RULE_SENT};
	struct ev_page *h = m_nlive ? &m_pages[m_nlive - 1] : NULL;

	if (h == NULL || h->nrec + 1 + page_reserve(h) > m_rpp) {
		int ret = open_page(m_ev_wr);

		if (ret) {
			LOG_ERR_CALL_FAILED_INT("open_page", ret);
			return ret;
		}
		h = &m_pages[m_nlive - 1];
	}
	return rec_write(h, &r);
}

/* Write pending fix-ups of this boot's unsynced segments: the double word for
 * segment 0, a SEGFIX record (in the slot kept for it) for a later one. */
static void flush_fixups(void)
{
	for (uint16_t i = 0; i < m_nlive; i++) {
		struct ev_page *p = &m_pages[i];

		for (uint8_t s = 0; s < p->nseg; s++) {
			struct ev_seg *sg = &p->seg[s];

			if (!(sg->flags & EVP_FIXUP_WR)) {
				continue;
			}
			if (s > 0) {
				struct ev_rec r = {.time = now_up_s(),
						   .value = (int32_t)sg->offset,
						   .rule = EV_RULE_SEGFIX};

				if (p->nrec < m_rpp) {
					(void)rec_write(p, &r);
				}
				sg->flags &= ~EVP_FIXUP_WR;
				continue;
			}
			struct ev_hdr h;

			if (ev_read(page_off(p->phys), &h, sizeof(h))) {
				continue;
			}
			struct ev_fixup f = {.offset = sg->offset, .mark = EV_FIXUP_MARK, .rsv = 0};

			f.crc = crc16_ccitt(h.crc, (const uint8_t *)&f,
					    offsetof(struct ev_fixup, crc));
			if (ev_write(page_off(p->phys) + EV_FIXUP_OFF, &f, sizeof(f)) == 0) {
				sg->flags &= ~EVP_FIXUP_WR;
			}
		}
	}
}

/* Clock offset from app_eventlog_on_clock_sync(): this boot's unsynced
 * segments become unix time. m_lock held. */
static void apply_sync(void)
{
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);
	bool pend = m_sync_pend;
	uint32_t off = m_sync_off;

	m_sync_pend = false;
	k_spin_unlock(&m_in_lock, key);
	if (!pend) {
		return;
	}
	for (uint16_t i = 0; i < m_nlive; i++) {
		struct ev_page *p = &m_pages[i];

		for (uint8_t s = 0; s < p->nseg; s++) {
			struct ev_seg *sg = &p->seg[s];

			if ((sg->flags & EVP_CUR_BOOT) && !(sg->flags & (EVP_SYNCED | EVP_FIXED))) {
				sg->offset = off;
				sg->flags |= EVP_FIXED | EVP_FIXUP_WR;
			}
		}
	}
}

static void write_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	uint8_t n;

	k_mutex_lock(&m_lock, K_FOREVER);
	apply_sync();
	flush_fixups();

	/* app_eventlog_add() only writes at m_pend_n, so entries [0, n) stay
	 * put while they are written without the inbox lock. */
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);

	n = m_pend_n;
	k_spin_unlock(&m_in_lock, key);
	const struct pend_ev *batch = m_pend;

	for (uint8_t i = 0; i < n; i++) {
		const struct app_cmd_alarm_event *e = &batch[i].ev;
		struct ev_rec r = {
			.value = e->value,
			.rule = e->rule,
			.slot = e->slot,
			.channel = e->channel,
			.edge = e->edge,
			.type = e->type,
			.sensor_type = e->sensor_type,
			.has_value = (e->has_value ? EV_F_VALUE : 0) | (e->boot ? EV_F_BOOT : 0),
		};

		if (append_event(&r, batch[i].seq, (uint32_t)(batch[i].at_ms / 1000)) == 0) {
			m_unsent++;
		}
	}
	key = k_spin_lock(&m_in_lock);
	m_pend_n -= n;
	memmove(m_pend, &m_pend[n], m_pend_n * sizeof(m_pend[0]));
	k_spin_unlock(&m_in_lock, key);
	k_mutex_unlock(&m_lock);
}

/* ---- upload --------------------------------------------------------------- */

/* Unix time of record `r` (index `idx`) on page `p`, or its raw (uptime) time
 * when unknown; `epoch` tells unsynced segments (boots) apart. */
static uint32_t rec_time(const struct ev_page *p, uint8_t idx, const struct ev_rec *r, bool *synced,
			 uint32_t *epoch)
{
	const struct ev_seg *sg = seg_of(p, idx);

	*epoch = p->seq * EV_SEG_MAX + (uint32_t)(sg - p->seg);
	*synced = true;
	if (sg->flags & EVP_SYNCED) {
		return r->time;
	}
	if (sg->flags & EVP_FIXED) {
		return r->time + sg->offset;
	}
	*synced = false;
	return r->time;
}

/* Page holding ordinal `abs` (with its record index), NULL if none. */
static struct ev_page *page_of(uint32_t abs, uint8_t *idx)
{
	for (uint16_t i = 0; i < m_nlive; i++) {
		uint32_t first = page_abs(&m_pages[i], 0);

		if (abs >= first && abs < first + m_pages[i].nrec) {
			*idx = (uint8_t)(abs - first);
			return &m_pages[i];
		}
	}
	return NULL;
}

/* Next ordinal at or after `abs` that holds a record (skips page gaps). */
static bool next_abs(uint32_t abs, uint32_t *out)
{
	for (uint16_t i = 0; i < m_nlive; i++) {
		uint32_t first = page_abs(&m_pages[i], 0);

		if (abs < first + m_pages[i].nrec) {
			*out = MAX(abs, first);
			return true;
		}
	}
	return false;
}

/* Seq of record `idx` on page `p`: ev_first + the event slots before it. The
 * upload walks records in order, so the last answer is cached. m_lock held. */
static uint32_t rec_seq(const struct ev_page *p, uint8_t idx)
{
	static uint32_t c_page = UINT32_MAX;
	static uint8_t c_idx;
	static uint32_t c_val;
	uint8_t k = 0;
	uint32_t v = p->ev_first;

	if (c_page == p->seq && c_idx <= idx) {
		k = c_idx;
		v = c_val;
	}
	for (; k < idx; k++) {
		v += rec_span(p, k);
	}
	c_page = p->seq;
	c_idx = idx;
	c_val = v;
	return v;
}

/* Oldest retained seq (the next one when the ring holds no event). */
static uint32_t oldest_seq(void)
{
	return m_nlive ? m_pages[0].ev_first : m_ev_next;
}

/* Does the running replay want this event? */
static bool sel_match(const struct sel *q, uint32_t seq, uint32_t t, bool synced)
{
	switch (q->kind) {
	case SEL_RANGES:
		for (uint8_t i = 0; i < q->n; i++) {
			if (seq >= q->rng[i][0] && seq - q->rng[i][0] < q->rng[i][1]) {
				return true;
			}
		}
		return false;
	case SEL_SEQS:
		for (uint8_t i = 0; i < q->n; i++) {
			if (q->seqs[i] == seq) {
				return true;
			}
		}
		return false;
	default:
		/* Unsynced times cannot be compared: always sent */
		return !synced || (t >= q->from && t <= q->to);
	}
}

/* Raw format (fPort 3, version 0x03): u8 version, u32 LE base_time, u8 flags,
 * u32 LE first_seq, [u32 LE oldest_seq when replay], then per event: u16 LE
 * rel_s, u8 edge << 7 | rule (0..63 user rule, 0x40..0x7F built-in, #601),
 * [u8 seq delta from the previous event when flag bit 2]. Flags: bit 0 = time
 * synced, bit 1 = replay, bit 2 = per-event seq delta. */
#define EVENTLOG_RAW_VERSION     0x03
#define EVENTLOG_RAW_HDR         10
#define EVENTLOG_RAW_HDR_RP      14
#define EVENTLOG_RAW_REC         3
#define EVENTLOG_RAW_F_SYNC      BIT(0)
#define EVENTLOG_RAW_F_RP        BIT(1)
#define EVENTLOG_RAW_F_DELTA     BIT(2)
/* Compact format (version 0x02): AlarmReport with only rel_s / edge / rule. */
#define EVENTLOG_COMPACT_VERSION 0x02

static uint8_t raw_rule(uint8_t rule)
{
	/* Built-in rule codes 0x40..0x7F fit as they are (app_alarm_types.yaml);
	 * the radio section (0x80..) is reserved and saturates to 0x7F. */
	return rule < 0x80 ? rule : 0x7F;
}

/* Build one fPort-3 page of the loaded chunk's events [first, first + n) in
 * its format (n = 0: an empty replay answer). */
static int page_build(uint16_t first, uint8_t n, uint32_t page_index, uint32_t page_count,
		      uint8_t *buf, size_t cap, size_t *len)
{
	const struct app_cmd_alarm_event *ev = &m_tx[first];
	const uint32_t *sq = &m_tx_seq[first];
	uint32_t first_seq = n ? sq[0] : m_ev_next;
	bool gaps = false;

	for (uint8_t i = 1; i < n; i++) {
		gaps |= sq[i] != sq[i - 1] + 1;
	}

	if (m_tx_fmt == APP_CONFIG_EVENT_FORMAT_RAW) {
		size_t hdr = m_up_replay ? EVENTLOG_RAW_HDR_RP : EVENTLOG_RAW_HDR;
		size_t rec = EVENTLOG_RAW_REC + (gaps ? 1 : 0);
		size_t need = hdr + (size_t)n * rec;

		if (need > cap) {
			return -EMSGSIZE;
		}
		buf[0] = EVENTLOG_RAW_VERSION;
		sys_put_le32(m_tx_base, &buf[1]);
		buf[5] = (m_tx_synced ? EVENTLOG_RAW_F_SYNC : 0) |
			 (m_up_replay ? EVENTLOG_RAW_F_RP : 0) | (gaps ? EVENTLOG_RAW_F_DELTA : 0);
		sys_put_le32(first_seq, &buf[6]);
		if (m_up_replay) {
			sys_put_le32(oldest_seq(), &buf[10]);
		}
		for (uint8_t i = 0; i < n; i++) {
			uint8_t *r = &buf[hdr + i * rec];

			sys_put_le16((uint16_t)ev[i].rel_s, r);
			r[2] = (uint8_t)((ev[i].edge ? 0x80 : 0x00) | raw_rule(ev[i].rule));
			if (gaps) {
				uint32_t d = i ? sq[i] - sq[i - 1] : 0;

				if (d > UINT8_MAX) {
					return -EMSGSIZE; /* split the page here */
				}
				r[3] = (uint8_t)d;
			}
		}
		*len = need;
		return 0;
	}

	/* Own seq only where the +1 run breaks */
	for (uint8_t i = 0; i < n; i++) {
		m_tx[first + i].seq = (i && sq[i] != sq[i - 1] + 1) ? sq[i] : 0;
	}
	struct app_cmd_alarm_seq aseq = {
		.first_seq = first_seq, .oldest = oldest_seq(), .replay = m_up_replay};
	int ret = app_cmd_build_alarm_report_seq(m_tx_base, m_tx_total, m_tx_synced, ev, n,
						 page_index, page_count, &aseq, buf, cap, len);

	if (ret == 0 && m_tx_fmt == APP_CONFIG_EVENT_FORMAT_COMPACT) {
		buf[0] = EVENTLOG_COMPACT_VERSION;
	}
	return ret;
}

/* Events one page may hold in the loaded chunk's format. */
static uint8_t page_max_events(size_t cap)
{
	if (m_tx_fmt == APP_CONFIG_EVENT_FORMAT_RAW) {
		size_t hdr = m_up_replay ? EVENTLOG_RAW_HDR_RP : EVENTLOG_RAW_HDR;

		return cap <= hdr ? 0 : (uint8_t)MIN((cap - hdr) / EVENTLOG_RAW_REC, UINT8_MAX);
	}
	return EVENTLOG_PAGE_EVENTS;
}

/* Load the next chunk of the running upload into m_tx and lay out its pages.
 * A chunk never mixes synced and unsynced times, nor two unsynced segments
 * (each has its own boot's uptime epoch). Returns the event count. m_lock held. */
static uint16_t chunk_load(void)
{
	uint16_t n = 0;
	bool have_dom = false, dom_synced = false;
	uint32_t dom_epoch = 0;
	uint32_t abs;
	uint32_t t_min = UINT32_MAX, t_max = 0;

	m_tx_fmt = (uint8_t)g_app_config.event_format;

	while (n < EVENTLOG_CHUNK && m_up_next_abs < m_up_end_abs &&
	       next_abs(m_up_next_abs, &abs) && abs < m_up_end_abs) {
		uint8_t idx;
		struct ev_page *p = page_of(abs, &idx);
		struct ev_rec r;
		bool synced;

		if (p == NULL || !rec_is_event(p, idx, &r)) {
			m_up_next_abs = abs + 1;
			continue;
		}
		uint32_t epoch;
		uint32_t t = rec_time(p, idx, &r, &synced, &epoch);
		uint32_t seq = rec_seq(p, idx);

		if (m_up_replay && !sel_match(&m_up_sel, seq, t, synced)) {
			m_up_next_abs = abs + 1;
			continue;
		}
		if (have_dom && (synced != dom_synced || (!synced && epoch != dom_epoch))) {
			break; /* next chunk */
		}
		/* Raw stamps rel_s on 16 bits: keep a chunk within ~18 h */
		if (m_tx_fmt == APP_CONFIG_EVENT_FORMAT_RAW && n > 0 &&
		    MAX(t_max, t) - MIN(t_min, t) > UINT16_MAX) {
			break;
		}
		t_min = MIN(t_min, t);
		t_max = MAX(t_max, t);
		have_dom = true;
		dom_synced = synced;
		dom_epoch = epoch;

		m_tx[n] = (struct app_cmd_alarm_event){
			.rule = r.rule,
			.slot = r.slot,
			.channel = r.channel,
			.edge = r.edge,
			.type = r.type,
			.sensor_type = r.sensor_type,
			.has_value = (r.has_value & EV_F_VALUE) != 0,
			.boot = (r.has_value & EV_F_BOOT) != 0,
			.value = r.value,
		};
		if (m_tx_fmt != APP_CONFIG_EVENT_FORMAT_FULL) {
			/* time / edge / rule only: the rule index identifies the rest */
			m_tx[n] = (struct app_cmd_alarm_event){.rule = r.rule, .edge = r.edge};
		}
		/* rel_s holds the absolute time until the base is known (saves a
		 * 256 B scratch array: RAM headroom) */
		m_tx[n].rel_s = t;
		m_tx_seq[n++] = seq;
		m_up_next_abs = abs + 1;
	}

	m_tx_total = n;
	m_tx_nofit = false;
	m_tx_pages = 0;
	m_tx_page = 0;
	m_tx_first = 0;
	if (n == 0) {
		return 0;
	}
	m_up_any = true;

	const uint32_t base = t_min;

	for (uint16_t i = 0; i < n; i++) {
		m_tx[i].rel_s -= base;
	}
	m_tx_base = base;
	m_tx_synced = dom_synced;

	size_t cap = EVENTLOG_FRAME_MAX;
	uint8_t dr = app_radio_get_max_payload();

	if (dr > 0 && dr < cap) {
		cap = dr;
	}

	uint8_t buf[EVENTLOG_FRAME_MAX];
	uint16_t laid = 0;

	while (laid < m_tx_total) {
		size_t len = 0;
		uint8_t k = MIN(m_tx_total - laid, page_max_events(cap));
		int ret = -EMSGSIZE;

		while (k > 0) {
			ret = page_build(laid, k, EVENTLOG_PAGE_BOUND, EVENTLOG_PAGE_BOUND, buf,
					 cap, &len);
			if (ret == 0) {
				break;
			}
			k--;
		}
		if (ret != 0) {
			LOG_WRN("Alarm log: no event fits %u B; upload deferred", (unsigned)cap);
			m_tx_nofit = true;
			m_tx_pages = 0;
			break;
		}
		m_tx_page_n[m_tx_pages++] = k;
		laid += k;
	}

	LOG_INF("Alarm log %s: %u event(s) in %u page(s)", m_up_replay ? "replay" : "batch",
		m_tx_total, m_tx_pages);
	return n;
}

/* Queue the pages of the loaded chunk while slots are free: a batch as alarm
 * frames (the alarm port, never held back by the bulk reserve), a replay as
 * answers on the same port. Returns true when pages are left. m_lock held. */
static bool chunk_send(void)
{
	uint8_t buf[EVENTLOG_FRAME_MAX];

	while (m_tx_page < m_tx_pages) {
		if (m_up_replay ? app_radio_tx_answer_free() <= EVENTLOG_ANSWER_RESERVE
				: app_radio_tx_alarm_free() == 0) {
			return true;
		}

		uint8_t n = m_tx_page_n[m_tx_page];
		size_t len = 0;
		int ret = page_build(m_tx_first, n, m_tx_page, m_tx_pages, buf, sizeof(buf), &len);
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("page_build", ret);
			break;
		}
		/* #569: the reserve for telemetry and alarms; N-5: a priority
		 * replay takes it too (the MAC duty cycle still applies). */
		if (m_up_replay && !m_up_priority && !atomic_get(&m_prio_boost) &&
		    app_radio_bulk_wait_ms(len) > 0) {
			return true;
		}

		ret = m_up_replay
			      ? app_radio_tx_queue(APP_RADIO_FRAME_ANSWER, APP_RADIO_TAG_EVENTLOG,
						   APP_EVENTLOG_PORT, buf, len)
			      : app_radio_tx_queue(APP_RADIO_FRAME_ALARM, APP_RADIO_TAG_EVENTLOG, 0,
						   buf, len);
		if (ret == -ENOMEM) {
			return true;
		}
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("app_radio_tx_queue", ret);
		} else {
			k_spinlock_key_t key = k_spin_lock(&m_in_lock);

			m_sent_log[m_sent_log_wr] = (struct sent_page){
				.crc = crc32_ieee(buf, len),
				.first_seq = m_tx_seq[m_tx_first],
				.seq_last = m_tx_seq[m_tx_first + n - 1],
				.auto_rp = m_up_auto,
			};
			m_sent_log_wr = (m_sent_log_wr + 1) % EVENTLOG_SENT_LOG;
			k_spin_unlock(&m_in_lock, key);
			LOG_INF("Alarm log page %u/%u: events %u..%u of %u (%u B)", m_tx_page + 1,
				m_tx_pages, m_tx_first + 1, m_tx_first + n, m_tx_total,
				(unsigned)len);
		}
		m_tx_first += n;
		m_tx_page++;
	}
	m_tx_pages = 0;
	m_tx_page = 0;
	return false;
}

/* Remember the upload position in flash (a SENT record). */
static void mark_sent(uint32_t abs)
{
	m_sent_abs = abs;
	(void)append_sent(abs);
	/* Edges stored while the batch streamed stay unsent. */
	m_unsent = count_unsent();
}

/* A replay that found nothing still answers: an empty page with oldest_seq. */
static void send_empty_replay(void)
{
	uint8_t buf[EVENTLOG_FRAME_MAX];
	size_t len = 0;

	m_tx_fmt = (uint8_t)g_app_config.event_format;
	m_tx_total = 0;
	m_tx_base = 0;
	m_tx_synced = false;
	if (page_build(0, 0, 0, 1, buf, sizeof(buf), &len) == 0 &&
	    app_radio_tx_queue(APP_RADIO_FRAME_ANSWER, APP_RADIO_TAG_OTHER, APP_EVENTLOG_PORT, buf,
			       len) == 0) {
		LOG_INF("Alarm log replay: nothing selected (oldest seq %u)", oldest_seq());
	}
}

static void up_start(bool replay, const struct sel *q)
{
	m_up_active = true;
	m_up_replay = replay;
	m_up_any = false;
	if (q) {
		m_up_sel = *q;
	}
	m_up_next_abs = replay ? (m_nlive ? page_abs(&m_pages[0], 0) : 0) : m_sent_abs;
	m_up_end_abs = m_nlive ? page_abs(&m_pages[m_nlive - 1], 0) + m_pages[m_nlive - 1].nrec : 0;
	if (!replay) {
		atomic_set(&m_new, 0);
		atomic_set(&m_immediate, 0);
		m_up_auto = false;
	}
}

/* Advance the running upload. Returns true while it needs another run. */
static bool up_step(void)
{
	if (m_tx_page < m_tx_pages && chunk_send()) {
		return true;
	}
	while (m_up_active) {
		uint16_t loaded = chunk_load();

		if (loaded > 0 && m_tx_nofit) {
			/* Budget too small for one event (e.g. US915 DR0): keep the
			 * events unsent, the next flush tries again. */
			m_up_active = false;
			if (!m_up_replay) {
				(void)atomic_cas(&m_new, 0, 1);
			}
			break;
		}
		if (loaded == 0) {
			if (!m_up_replay) {
				mark_sent(m_up_end_abs);
			} else if (!m_up_any) {
				send_empty_replay();
			}
			m_up_active = false;
			break;
		}
		if (chunk_send()) {
			return true;
		}
	}
	return false;
}

/* Batch triggers: alarm_send_count new edges (an immediate type at once), or
 * alarm_send_interval seconds after the first of them. Returns the ms until
 * the interval trigger (INT64_MAX: none armed), 0 when due. */
static int64_t batch_due_in(int64_t now)
{
	atomic_val_t n = atomic_get(&m_new);
	int cnt = MAX(g_app_config.alarm_send_count, 1);
	int interval = g_app_config.alarm_send_interval;

	if (n <= 0) {
		return INT64_MAX;
	}
	if (n >= cnt || atomic_get(&m_immediate)) {
		return 0;
	}
	if (interval <= 0) {
		return INT64_MAX;
	}
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);
	int64_t left = m_first_ms + (int64_t)interval * 1000 - now;

	k_spin_unlock(&m_in_lock, key);
	return MAX(left, 0);
}

static void flush_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	int64_t now = k_uptime_get();
	k_timeout_t next = K_SECONDS(EVENTLOG_IDLE_POLL_S);

	k_mutex_lock(&m_lock, K_FOREVER);
	apply_sync();

	if (up_step()) {
		next = K_MSEC(EVENTLOG_RETRY_MS);
		goto out;
	}

	struct sel q;
	bool drop = false, req = false;
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);

	if (m_drop) {
		q = m_drop_sel;
		m_drop = false;
		drop = true;
	} else if (m_req) {
		q = m_req_sel;
		m_req = false;
		req = true;
		m_up_priority = m_req_priority;
		atomic_clear(&m_prio_boost);
	}
	k_spin_unlock(&m_in_lock, key);

	if (drop || req) {
		m_up_auto = drop;
		if (drop) {
			m_up_priority = false;
		}
		up_start(true, &q);
		if (up_step() || m_drop || m_req) {
			next = K_MSEC(EVENTLOG_RETRY_MS);
			goto out;
		}
	}

	bool force = atomic_clear(&m_force);
	int64_t due_in = batch_due_in(now);

	if ((force || due_in == 0) && m_unsent > 0) {
		/* Boot/join order (Info first) and link down hold data frames; the
		 * announce releases them via app_alarm_flush_held(). */
		int32_t hold = app_radio_data_hold_ms();

		if (hold != 0) {
			atomic_set(&m_force, force);
			if (hold > 0) {
				next = K_MSEC(hold);
			}
			goto out;
		}
		up_start(false, NULL);
		if (up_step()) {
			next = K_MSEC(EVENTLOG_RETRY_MS);
			goto out;
		}
		if (m_tx_nofit) {
			next = K_MSEC(EVENTLOG_NOFIT_RETRY_MS);
			goto out;
		}
		due_in = batch_due_in(now); /* edges stored while it streamed */
	}
	if (due_in != INT64_MAX) {
		next = K_MSEC(CLAMP(due_in, 100, (int64_t)EVENTLOG_IDLE_POLL_S * 1000));
	}
out:
	k_mutex_unlock(&m_lock);
	k_work_reschedule_for_queue(m_q, &m_flush_work, next);
}

/* ---- API ------------------------------------------------------------------ */

void app_eventlog_add(const struct app_cmd_alarm_event *ev, int64_t at_ms)
{
	if (ev == NULL || !m_ready) {
		return;
	}

	/* Alarm path (sysworkq, main): only the short inbox lock, never m_lock. */
	int64_t at = at_ms > 0 ? at_ms : k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);

	if (m_pend_n < EVENTLOG_PENDING) {
		m_pend[m_pend_n].ev = *ev;
		m_pend[m_pend_n].at_ms = at;
		m_pend[m_pend_n].seq = m_ev_next;
		m_pend_n++;
	} else {
		m_pend_lost++;
	}
	m_ev_next++; /* a dropped edge leaves its seq out: a visible gap */
	if (atomic_inc(&m_new) == 0) {
		m_first_ms = k_uptime_get(); /* the interval trigger runs from here */
	}
	k_spin_unlock(&m_in_lock, key);

	if (app_alarm_type_immediate(ev->type)) {
		atomic_set(&m_immediate, 1);
	}

	int64_t due_in = batch_due_in(k_uptime_get());

	LOG_INF("Alarm log: rule %u %s", ev->rule, ev->edge ? "deactivate" : "activate");

	k_work_submit_to_queue(m_q, &m_write_work);
	if (due_in == 0) {
		/* After the writer work (same queue) has stored the edge. */
		k_work_reschedule_for_queue(m_q, &m_flush_work, K_MSEC(100));
	} else if (due_in != INT64_MAX) {
		k_ticks_t left = k_work_delayable_remaining_get(&m_flush_work);

		if (left == 0 || k_ticks_to_ms_ceil64(left) > (uint64_t)due_in) {
			k_work_reschedule_for_queue(m_q, &m_flush_work, K_MSEC(due_in));
		}
	}
}

void app_eventlog_kick(void)
{
	if (m_ready) {
		k_work_reschedule_for_queue(m_q, &m_flush_work, K_NO_WAIT);
	}
}

bool app_eventlog_flush_pending(void)
{
	/* Lock-free snapshot: a batch streams, or one is due. */
	return m_ready &&
	       (m_up_active || (app_eventlog_pending() > 0 && batch_due_in(k_uptime_get()) == 0));
}

void app_eventlog_flush(void)
{
	if (!m_ready) {
		return;
	}
	atomic_set(&m_force, 1);
	k_work_reschedule_for_queue(m_q, &m_flush_work, K_NO_WAIT);
}

static bool m_req_priority_next;

void app_eventlog_request_priority(bool priority)
{
	m_req_priority_next = priority;
}

static int request(const struct sel *q)
{
	bool priority = m_req_priority_next;

	m_req_priority_next = false;
	if (!m_ready) {
		return -ENODATA;
	}
	/* Downlink path: inbox lock only (EL-1). */
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);

	m_req = true;
	m_req_sel = *q;
	m_req_priority = priority;
	if (priority) {
		atomic_set(&m_prio_boost, 1);
	}
	k_spin_unlock(&m_in_lock, key);
	k_work_reschedule_for_queue(m_q, &m_flush_work, K_NO_WAIT);
	return 0;
}

int app_eventlog_request(uint32_t from_unix, uint32_t to_unix)
{
	struct sel q = {.kind = SEL_TIME, .from = from_unix, .to = to_unix};

	return request(&q);
}

int app_eventlog_request_ranges(const uint32_t *pairs, size_t n_pairs)
{
	struct sel q = {.kind = SEL_RANGES};

	if (n_pairs == 0 || n_pairs > SEL_MAX_RANGES) {
		return -EINVAL;
	}
	for (size_t i = 0; i < n_pairs; i++) {
		q.rng[i][0] = pairs[2 * i];
		q.rng[i][1] = pairs[2 * i + 1];
	}
	q.n = (uint8_t)n_pairs;
	return request(&q);
}

int app_eventlog_request_seqs(const uint32_t *seqs, size_t n)
{
	struct sel q = {.kind = SEL_SEQS};

	if (n == 0 || n > SEL_MAX_SEQS) {
		return -EINVAL;
	}
	memcpy(q.seqs, seqs, n * sizeof(seqs[0]));
	q.n = (uint8_t)n;
	return request(&q);
}

void app_eventlog_frame_dropped(const uint8_t *buf, size_t len)
{
	uint32_t crc = crc32_ieee(buf, len);
	bool queued = false;
	int i;

	/* Radio thread: inbox lock only (EL-1); log after unlocking. */
	uint32_t first = 0, cnt = 0;
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);

	for (i = 0; i < EVENTLOG_SENT_LOG; i++) {
		if (m_sent_log[i].seq_last != 0 && m_sent_log[i].crc == crc) {
			break;
		}
	}
	if (i < EVENTLOG_SENT_LOG) {
		struct sent_page *sp = &m_sent_log[i];
		first = sp->first_seq;
		cnt = sp->seq_last - sp->first_seq + 1;

		sp->seq_last = 0;
		/* Several pages dropped in a row join one ranges request. A
		 * re-send that is dropped again is left to the receiver (seq gap),
		 * so a dead link does not loop. */
		if (!m_drop) {
			m_drop_sel = (struct sel){.kind = SEL_RANGES};
		}
		if (!sp->auto_rp && m_drop_sel.n < SEL_MAX_RANGES) {
			m_drop_sel.rng[m_drop_sel.n][0] = first;
			m_drop_sel.rng[m_drop_sel.n][1] = cnt;
			m_drop_sel.n++;
			m_drop = true;
			queued = true;
		}
	}
	k_spin_unlock(&m_in_lock, key);
	if (cnt) {
		LOG_WRN("Alarm log page seq %u..%u dropped by the radio: %s", first,
			first + cnt - 1, queued ? "replay" : "gap left");
	} else {
		LOG_WRN("Alarm log page dropped by the radio: unknown, gap left");
	}
	if (queued) {
		k_work_reschedule_for_queue(m_q, &m_flush_work, K_NO_WAIT);
	}
}

int app_eventlog_export(uint32_t start_seq, uint32_t from_unix, uint32_t to_unix,
			struct app_cmd_alarm_event *ev, size_t max, struct app_eventlog_page *page)
{
	struct sel q = {.kind = SEL_TIME, .from = from_unix, .to = to_unix};
	uint32_t times[EVENTLOG_PAGE_EVENTS];
	uint32_t seqs[EVENTLOG_PAGE_EVENTS];
	bool have_dom = false, dom_synced = false;
	uint32_t dom_epoch = 0;
	size_t n = 0;

	max = MIN(max, ARRAY_SIZE(times));
	memset(page, 0, sizeof(*page));

	/* NFC / command path: the queue may hold m_lock across a radio wait;
	 * do not stall the caller, the phone asks again (EL-1). */
	if (k_mutex_lock(&m_lock, K_MSEC(500))) {
		return -EBUSY;
	}
	if (!m_ready) {
		k_mutex_unlock(&m_lock);
		return -ENODATA;
	}
	page->oldest = oldest_seq();
	page->next_seq = m_ev_next;

	for (uint16_t i = 0; i < m_nlive; i++) {
		const struct ev_page *p = &m_pages[i];

		if (p->ev_n == 0 || p->ev_first + p->ev_n <= start_seq) {
			continue; /* whole page before the cursor */
		}
		for (uint8_t k = 0; k < p->nrec; k++) {
			struct ev_rec r;
			bool synced;

			if (!rec_is_event(p, k, &r)) {
				continue;
			}
			uint32_t seq = rec_seq(p, k);
			uint32_t epoch;
			uint32_t t = rec_time(p, k, &r, &synced, &epoch);

			if (seq < start_seq || !sel_match(&q, seq, t, synced)) {
				continue;
			}
			if (n == max || (have_dom && (synced != dom_synced ||
						      (!synced && epoch != dom_epoch)))) {
				/* Page full: the next one starts here */
				page->next_seq = seq;
				page->more = true;
				goto done;
			}
			have_dom = true;
			dom_synced = synced;
			dom_epoch = epoch;
			ev[n] = (struct app_cmd_alarm_event){
				.rule = r.rule,
				.slot = r.slot,
				.channel = r.channel,
				.edge = r.edge,
				.type = r.type,
				.sensor_type = r.sensor_type,
				.has_value = (r.has_value & EV_F_VALUE) != 0,
				.boot = (r.has_value & EV_F_BOOT) != 0,
				.value = r.value,
			};
			times[n] = t;
			seqs[n++] = seq;
		}
	}
done:
	k_mutex_unlock(&m_lock);

	uint32_t base = UINT32_MAX;

	for (size_t i = 0; i < n; i++) {
		base = MIN(base, times[i]);
	}
	for (size_t i = 0; i < n; i++) {
		ev[i].rel_s = times[i] - base;
		ev[i].seq = (i && seqs[i] != seqs[i - 1] + 1) ? seqs[i] : 0;
	}
	page->base_time = n ? base : 0;
	page->synced = dom_synced;
	page->first_seq = n ? seqs[0] : page->next_seq;
	return (int)n;
}

void app_eventlog_on_clock_sync(uint32_t unix_now)
{
	if (!m_ready) {
		return;
	}

	/* Downlink callback: hand the offset to the writer work, which fixes this
	 * boot's unsynced pages and writes the fixups (no flash here, #96; no
	 * m_lock, EL-1). Earlier boots' pages stay unsynced unless fixed. */
	k_spinlock_key_t key = k_spin_lock(&m_in_lock);

	m_sync_off = unix_now - now_up_s();
	m_sync_pend = true;
	k_spin_unlock(&m_in_lock, key);
	k_work_submit_to_queue(m_q, &m_write_work);
}

uint32_t app_eventlog_pending(void)
{
	/* Lock-free snapshot: callable from any context. */
	uint32_t n = m_unsent + m_pend_n;

	return n;
}

uint32_t app_eventlog_lost(void)
{
	uint32_t n = m_lost + m_pend_lost;

	return n;
}

uint32_t app_eventlog_last_seq(void)
{
	/* Lock-free snapshot: m_ev_next only grows. */
	return m_ev_next - 1;
}

bool app_eventlog_active(void)
{
	return m_ready;
}

int app_eventlog_init(void)
{
	static bool q_started;

	if (!q_started) {
		k_work_queue_init(&m_q_obj);
		k_work_queue_start(&m_q_obj, m_q_stack, K_THREAD_STACK_SIZEOF(m_q_stack),
				   K_LOWEST_APPLICATION_THREAD_PRIO, NULL);
		k_work_init_delayable(&m_flush_work, flush_work_handler);
		k_work_init(&m_write_work, write_work_handler);
		q_started = true;
	}

	/* A second init (tests: a simulated reboot) starts from a clean RAM state. */
	struct k_work_sync sync;

	(void)k_work_cancel_delayable_sync(&m_flush_work, &sync);
	(void)k_work_flush(&m_write_work, &sync);
	k_mutex_lock(&m_lock, K_FOREVER);
	m_ready = false;
	m_head_open = false;
	m_pend_n = 0;
	m_lost = 0;
	m_pend_lost = 0;
	atomic_set(&m_force, 0);
	atomic_set(&m_immediate, 0);
	m_sync_pend = false;
	m_req = false;
	m_drop = false;
	m_up_auto = false;
	m_up_active = false;
	memset(m_sent_log, 0, sizeof(m_sent_log));
	m_tx_pages = 0;
	m_tx_page = 0;
	k_mutex_unlock(&m_lock);

	if (!IS_ENABLED(CONFIG_APP_HISTORY_FLASH)) {
		return -ENOTSUP;
	}

	int ret = flash_area_open(FIXED_PARTITION_ID(history_partition), &m_fa);

	if (ret) {
		return ret;
	}

	/* A log_split that changes the page count re-lays the partition: erase
	 * it all (history too). */
	(void)settings_load_subtree("evlog");
	uint8_t split = split_pct();

	if (m_saved_split < 0) {
		m_saved_split = 0; /* firmware before the alarm log: all history */
	}
	const uint8_t pages = (uint8_t)EV_TOTAL_PAGES;

	if (split_pages(m_saved_split) != split_pages(split) || m_saved_pages != pages) {
		LOG_WRN("log_split %d -> %u %%, pages %d -> %u: erasing history + alarm log",
			m_saved_split, split, m_saved_pages, pages);
		m_ram = false;
		ret = ev_erase(0, FIXED_PARTITION_SIZE(history_partition));
		if (ret) {
			return ret;
		}
	}
	if (m_saved_split != split || m_saved_pages != pages) {
		ret = settings_save_one("evlog/split", &split, sizeof(split));
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("settings_save_one", ret);
		}
		ret = settings_save_one("evlog/pages", &pages, sizeof(pages));
		if (ret) {
			LOG_ERR_CALL_FAILED_INT("settings_save_one", ret);
		}
		m_saved_split = split;
		m_saved_pages = pages;
	}

	m_npages = app_eventlog_flash_pages();
	if (m_npages == 0) {
		/* log_split 0: two RAM pages, a reboot starts empty (#597) */
		m_ram = true;
		m_npages = EV_RAM_PAGES;
		m_psize = EV_RAM_PAGE_SIZE;
		m_rpp = EV_RAM_RPP;
		m_base = 0;
		memset(m_ram_buf, 0xFF, sizeof(m_ram_buf));
	} else {
		m_ram = false;
		m_psize = EV_PAGE_SIZE;
		m_rpp = EV_RPP;
		m_base = (off_t)(EV_TOTAL_PAGES - m_npages) * EV_PAGE_SIZE;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	mount();
	m_ready = true;
	k_mutex_unlock(&m_lock);

	k_work_schedule_for_queue(m_q, &m_flush_work, K_SECONDS(EVENTLOG_IDLE_POLL_S));
	return 0;
}

#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#include <stdlib.h>

static int cmd_eventlog_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&m_lock, K_FOREVER);
	shell_print(sh,
		    "ready %d ram %d pages %u live %u unsent %u queued %u lost %u sent_abs %u "
		    "upload %d replay %d format %d seq next %u oldest %u",
		    m_ready, m_ram, m_npages, m_nlive, m_unsent, m_pend_n, m_lost, m_sent_abs,
		    m_up_active, m_up_replay, g_app_config.event_format, m_ev_next, oldest_seq());
	for (uint16_t i = 0; i < m_nlive; i++) {
		shell_print(sh, "  page %u phys %u nrec %u seg %u ev %u..%u", m_pages[i].seq,
			    m_pages[i].phys, m_pages[i].nrec, m_pages[i].nseg, m_pages[i].ev_first,
			    m_pages[i].ev_first + m_pages[i].ev_n - 1);
	}
	k_mutex_unlock(&m_lock);
	return 0;
}

static int cmd_eventlog_flush(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	app_eventlog_flush();
	shell_print(sh, "flush requested");
	return 0;
}

/* eventlog page [start_seq]: what one NFC read returns */
static int cmd_eventlog_page(const struct shell *sh, size_t argc, char **argv)
{
	struct app_cmd_alarm_event ev[6];
	struct app_eventlog_page pg;
	uint32_t start = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 0;
	int n = app_eventlog_export(start, 0, UINT32_MAX, ev, ARRAY_SIZE(ev), &pg);

	shell_print(sh, "n %d first %u oldest %u next %u more %d synced %d base %u", n,
		    pg.first_seq, pg.oldest, pg.next_seq, pg.more, pg.synced, pg.base_time);
	for (int i = 0; i < n; i++) {
		shell_print(sh, "  rule %u edge %u rel %u own_seq %u", ev[i].rule, ev[i].edge,
			    ev[i].rel_s, ev[i].seq);
	}
	return 0;
}

/* eventlog req time <from> <to> | rng <seq> <count> [...] | seq <seq> [...] */
static int cmd_eventlog_req(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t v[MAX(2 * SEL_MAX_RANGES, SEL_MAX_SEQS)];
	size_t n = argc - 2;
	int ret;

	if (argc < 3 || n > ARRAY_SIZE(v)) {
		shell_error(sh,
			    "usage: req time <from> <to> | rng <seq> <count>... | seq <seq>...");
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i++) {
		v[i] = (uint32_t)strtoul(argv[i + 2], NULL, 0);
	}
	if (strcmp(argv[1], "time") == 0 && n == 2) {
		ret = app_eventlog_request(v[0], v[1]);
	} else if (strcmp(argv[1], "rng") == 0 && n % 2 == 0) {
		ret = app_eventlog_request_ranges(v, n / 2);
	} else if (strcmp(argv[1], "seq") == 0) {
		ret = app_eventlog_request_seqs(v, n);
	} else {
		ret = -EINVAL;
	}
	shell_print(sh, "req: %d", ret);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_eventlog,
	SHELL_CMD_ARG(req, NULL, "Replay: time|rng|seq ...", cmd_eventlog_req, 3, SEL_MAX_SEQS - 1),
	SHELL_CMD(info, NULL, "Event log state.", cmd_eventlog_info),
	SHELL_CMD_ARG(page, NULL, "NFC page from [seq].", cmd_eventlog_page, 1, 1),
	SHELL_CMD(flush, NULL, "Upload pending events now.", cmd_eventlog_flush),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(eventlog, &sub_eventlog, "Alarm log (fPort 3).", NULL);
#endif /* defined(CONFIG_SHELL) */
