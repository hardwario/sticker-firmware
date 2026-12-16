/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* STICKER simulator: Maxim DS2484 I2C-to-1-Wire bridge with DS18B20
 * thermometers on its bus.
 *
 * Bridge: the commands of the Zephyr driver (w1_ds2482_84_common.h) - device
 * reset, set read pointer, write config, adjust port, 1-Wire reset, single
 * bit, write/read byte and triplet - complete at once (1WB never set).
 *
 * Bus: time slots. In each slot every selected device either drives its next
 * bit (wired-AND with the master's bit) or samples the bus, so search ROM,
 * read ROM, match/skip ROM and the DS18B20 function commands (convert T,
 * read/write scratchpad, copy, recall, read power supply) work bit by bit as
 * on the wire. A conversion finishes immediately.
 *
 * Any device can instead be a machine probe: a DS28E17 1-Wire-to-I2C bridge
 * (family 0x19) with its I2C parts behind it (SHT33 or SHT43, TMP112, OPT3001,
 * Si7210, LIS2DH12). The bridge commands the driver (w1_ds28e17.c) uses - write,
 * read and write-read with stop, write config, enable sleep - are checked
 * against their CRC16 and executed at once: the busy poll reads 0 on its first
 * bit, then come the status byte, the write status and the read data. */

#define DT_DRV_COMPAT maxim_ds2484

#include "sim.h"

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/w1.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include <errno.h>
#include <math.h>
#include <string.h>

/* Bridge commands and registers. */
#define CMD_1WT  0x78
#define CMD_1WSB 0x87
#define CMD_1WRB 0x96
#define CMD_1WWB 0xa5
#define CMD_1WRS 0xb4
#define CMD_ADJP 0xc3
#define CMD_WCFG 0xd2
#define CMD_SRP  0xe1
#define CMD_DRST 0xf0

#define REG_CONFIG 0xc3
#define REG_DATA   0xe1
#define REG_STATUS 0xf0
#define REG_PORT   0xb4

#define STATUS_PPD BIT(1)
#define STATUS_LL  BIT(3)
#define STATUS_RST BIT(4)
#define STATUS_SBR BIT(5)
#define STATUS_TSB BIT(6)
#define STATUS_DIR BIT(7)

/* 1-Wire ROM and DS18B20 function commands. */
#define ROM_SEARCH       0xf0
#define ROM_READ         0x33
#define ROM_MATCH        0x55
#define ROM_SKIP         0xcc
#define ROM_ALARM_SEARCH 0xec
#define FN_CONVERT_T     0x44
#define FN_WRITE_SP      0x4e
#define FN_READ_SP       0xbe
#define FN_COPY_SP       0x48
#define FN_RECALL        0xb8
#define FN_READ_POWER    0xb4

#define FAMILY_DS18B20 0x28
#define FAMILY_DS28E17 0x19

/* DS28E17 device commands. */
#define MP_WRITE_STOP      0x4b
#define MP_READ_STOP       0x87
#define MP_WRITE_READ_STOP 0x2d
#define MP_WRITE_CONFIG    0xd2
#define MP_ENABLE_SLEEP    0x1e

#define MP_STATUS_CRC  BIT(0)
#define MP_STATUS_NACK BIT(1)

#define MP_MAX_DATA 32

/* Probe I2C addresses (app_machine_probe.c). */
#define MP_ADDR_TMP112   0x48
#define MP_ADDR_SHT33    0x45
#define MP_ADDR_SHT43    0x44
#define MP_ADDR_OPT3001  0x44
#define MP_ADDR_SI7210   0x32
#define MP_ADDR_LIS2DH12 0x19

enum dev_state {
	ST_IDLE,    /* deselected until the next reset */
	ST_ROM_CMD, /* receiving the ROM command */
	ST_SEARCH,  /* search ROM: bit, complement, direction per ROM bit */
	ST_MATCH,   /* receiving the 64-bit ROM */
	ST_FN_CMD,  /* receiving the function command */
	ST_RX,      /* receiving function data (write scratchpad) */
	ST_TX,      /* sending bits */
	ST_MP_RX,   /* DS28E17: receiving the command parameters */
};

/* I2C parts behind a DS28E17. */
struct probe {
	struct sim_probe_state v;
	uint16_t tmp_config;
	uint8_t tmp_ptr;
	uint16_t opt_config;
	uint8_t opt_ptr;
	bool si_fresh;
	uint8_t acc_reg[0x40];
	float acc_ref[3]; /* high-pass reference, snapped on a REFERENCE read */
};

struct w1_dev {
	bool present;
	bool probe;
	enum sim_w1_fault fault;
	float temperature;
	uint8_t rom[8];
	uint8_t sp[9]; /* scratchpad, sp[8] = CRC */
	enum dev_state state;
	uint8_t rx[3 + MP_MAX_DATA + 3];
	int rx_bits, rx_len;
	uint8_t mp_cmd;
	uint8_t tx[2 + MP_MAX_DATA];
	int tx_pre;         /* leading 0 bits (DS28E17 busy poll: done) */
	int tx_bit, tx_len; /* bits; tx_len < 0: endless 1s (done / powered) */
	int search_bit, search_phase;
	struct probe pm;
};

static struct w1_dev m_dev[SIM_W1_SENSORS];
static bool m_bridge_present = true;
static uint8_t m_ptr = REG_STATUS;
static uint8_t m_status = STATUS_LL | STATUS_RST;
static uint8_t m_config;
static uint8_t m_data;
static uint8_t m_port;
static uint32_t m_resets;
static struct k_spinlock m_lock;

static uint8_t w1_crc(const uint8_t *buf, size_t len)
{
	return crc8(buf, len, 0x8c, 0x00, true); /* reflected 0x31 */
}

static void update_scratchpad(struct w1_dev *d)
{
	int16_t raw = (int16_t)lroundf(CLAMP(d->temperature, -55.0f, 125.0f) * 16.0f);
	int res = 9 + ((d->sp[4] >> 5) & 0x3);

	raw &= ~((1 << (12 - res)) - 1); /* undefined LSBs read as 0 */
	d->sp[0] = (uint8_t)raw;
	d->sp[1] = (uint8_t)((uint16_t)raw >> 8);
	d->sp[5] = 0xff;
	d->sp[6] = 0x0c;
	d->sp[7] = 0x10;
	d->sp[8] = w1_crc(d->sp, 8);
}

/* The scratchpad as the device sends it, with the fault applied. */
static void scratchpad_out(const struct w1_dev *d, uint8_t out[9])
{
	memcpy(out, d->sp, 9);
	switch (d->fault) {
	case SIM_W1_FAULT_NODATA:
		memset(out, 0xff, 9);
		return;
	case SIM_W1_FAULT_POR85:
		out[0] = 0x50;
		out[1] = 0x05;
		break;
	case SIM_W1_FAULT_RANGE:
		out[0] = (uint8_t)(150 * 16);
		out[1] = (uint8_t)((150 * 16) >> 8);
		break;
	default:
		break;
	}
	out[8] = w1_crc(out, 8);
	if (d->fault == SIM_W1_FAULT_CRC) {
		out[8] ^= 0x5a;
	}
}

static void rom_init(struct w1_dev *d, int i)
{
	d->rom[0] = d->probe ? FAMILY_DS28E17 : FAMILY_DS18B20;
	/* Serial "STK" + index (+ 0x19 for a probe), readable in a ROM dump. */
	d->rom[1] = 0x01 + i;
	d->rom[2] = d->probe ? FAMILY_DS28E17 : 0x00;
	d->rom[3] = 'K';
	d->rom[4] = 'T';
	d->rom[5] = 'S';
	d->rom[6] = 0x00;
	d->rom[7] = w1_crc(d->rom, 7);
}

static void probe_init(struct probe *p)
{
	memset(p, 0, sizeof(*p));
	p->v.temperature = 24.0f;
	p->v.humidity = 50.0f;
	p->v.temperature_aux = 25.0f;
	p->v.lux = 100.0f;
	p->v.mt = 1.0f;
	p->v.accel[2] = 9.81f;
	p->tmp_config = 0x60a0; /* TMP112 power-on config */
	p->opt_config = 0xc810; /* OPT3001 power-on config */
}

static void dev_init(int i)
{
	struct w1_dev *d = &m_dev[i];

	rom_init(d, i);
	probe_init(&d->pm);
	d->sp[2] = 0x4b; /* TH, TL, config: power-on defaults, 12 bit */
	d->sp[3] = 0x46;
	d->sp[4] = 0x7f;
	d->sp[0] = 0x50; /* +85 °C power-on reading */
	d->sp[1] = 0x05;
	d->sp[5] = 0xff;
	d->sp[6] = 0x0c;
	d->sp[7] = 0x10;
	d->sp[8] = w1_crc(d->sp, 8);
}

static void dev_send(struct w1_dev *d, const uint8_t *buf, int len)
{
	memcpy(d->tx, buf, len);
	d->tx_pre = 0;
	d->tx_bit = 0;
	d->tx_len = len * 8;
	d->state = ST_TX;
}

static void dev_send_ones(struct w1_dev *d)
{
	d->tx_pre = 0;
	d->tx_bit = 0;
	d->tx_len = -1;
	d->state = ST_TX;
}

static void dev_rx_start(struct w1_dev *d, enum dev_state state, int len)
{
	d->state = state;
	d->rx_bits = 0;
	d->rx_len = len;
	memset(d->rx, 0, sizeof(d->rx));
}

/* ---- machine probe: I2C parts ------------------------------------------ */

static uint8_t sht_crc(const uint8_t *buf)
{
	return crc8(buf, 2, 0x31, 0xff, false);
}

static void sht_word(uint8_t *out, uint16_t word, bool bad)
{
	out[0] = word >> 8;
	out[1] = word & 0xff;
	out[2] = sht_crc(out) ^ (bad ? 0xa5 : 0);
}

static uint16_t raw_u16(float x)
{
	return (uint16_t)CLAMP(lroundf(x), 0, 65535);
}

static void lis2dh_sample(struct probe *p)
{
	for (int i = 0; i < 3; i++) {
		/* +-4 g, left-justified: 8192 LSB/g as the firmware scales it. */
		int16_t raw = (int16_t)CLAMP(lroundf(p->v.accel[i] / 9.80665f * 8192.0f), -32768,
					     32767);

		raw &= ~0x3f; /* normal mode: 10 bits */
		p->acc_reg[0x28 + 2 * i] = (uint8_t)raw;
		p->acc_reg[0x29 + 2 * i] = (uint8_t)((uint16_t)raw >> 8);
	}
}

/* INT1 with the high-pass filter: compare the change since the REFERENCE read
 * with INT1_THS (FS +-4 g: 32 mg/LSB), OR of the enabled high events. */
static void lis2dh_eval(struct probe *p)
{
	uint8_t cfg = p->acc_reg[0x30];
	float ths = (p->acc_reg[0x32] & 0x7f) * 0.032f * 9.80665f;
	uint8_t src = 0;

	if (!(p->acc_reg[0x22] & BIT(6)) || ths <= 0.0f) {
		return;
	}
	for (int i = 0; i < 3; i++) {
		float a = p->v.accel[i] - ((p->acc_reg[0x21] & BIT(0)) ? p->acc_ref[i] : 0.0f);

		if ((cfg & BIT(2 * i + 1)) && fabsf(a) > ths) {
			src |= BIT(2 * i + 1);
		}
		if ((cfg & BIT(2 * i)) && fabsf(a) <= ths) {
			src |= BIT(2 * i);
		}
	}
	if (src) {
		p->acc_reg[0x31] = BIT(6) | src;
		p->v.tilt_events++;
	}
}

static uint8_t lis2dh_read_reg(struct probe *p, uint8_t reg)
{
	reg &= 0x3f;
	switch (reg) {
	case 0x0f:
		return 0x33; /* WHO_AM_I */
	case 0x26:
		memcpy(p->acc_ref, p->v.accel, sizeof(p->acc_ref));
		return 0;
	case 0x27:
		/* ZYXDA while the ODR is set, unless the part is faulty */
		return ((p->acc_reg[0x20] & 0xf0) && p->v.fault[SIM_PROBE_ACCEL] != SIM_PROBE_BAD)
			       ? 0x0f
			       : 0x00;
	case 0x31: {
		uint8_t v = p->acc_reg[0x31];

		p->acc_reg[0x31] = 0; /* latched, cleared on read */
		return v;
	}
	default:
		return p->acc_reg[reg];
	}
}

static void lis2dh_write_reg(struct probe *p, uint8_t reg, uint8_t val)
{
	reg &= 0x3f;
	if (reg == 0x24 && (val & BIT(7))) {
		/* BOOT: registers back to their defaults */
		memset(p->acc_reg, 0, sizeof(p->acc_reg));
		p->acc_reg[0x20] = 0x07;
		return;
	}
	p->acc_reg[reg] = val;
}

static bool part_acks(const struct probe *p, enum sim_probe_part part)
{
	return p->v.fault[part] != SIM_PROBE_NACK;
}

/* One I2C transaction (optional write, optional read). Returns false on an
 * address NACK; *nack_byte = 1-based index of a NACKed data byte, 0 = none. */
static bool probe_i2c(struct w1_dev *d, uint8_t addr, const uint8_t *w, int wlen, uint8_t *r,
		      int rlen, int *nack_byte)
{
	struct probe *p = &d->pm;
	bool bad;

	*nack_byte = 0;
	memset(r, 0xff, rlen);
	if (d->fault == SIM_W1_FAULT_NODATA) {
		return false;
	}

	if (addr == MP_ADDR_TMP112) {
		if (!part_acks(p, SIM_PROBE_TMP)) {
			return false;
		}
		bad = p->v.fault[SIM_PROBE_TMP] == SIM_PROBE_BAD;
		if (wlen >= 1) {
			p->tmp_ptr = w[0] & 0x03;
		}
		if (wlen >= 3 && p->tmp_ptr == 1) {
			p->tmp_config = sys_get_be16(&w[1]);
		}
		if (rlen) {
			uint16_t v;

			if (p->tmp_ptr == 0) {
				int16_t raw = (int16_t)CLAMP(lroundf(p->v.temperature_aux * 16.0f),
							     -2048, 2047);

				v = (uint16_t)(raw << 4);
			} else {
				/* OS reads 1 once the one-shot conversion is done */
				v = bad ? (p->tmp_config & ~0x8000) : p->tmp_config;
			}
			r[0] = v >> 8;
			if (rlen > 1) {
				r[1] = v & 0xff;
			}
		}
		return true;
	}

	if ((addr == MP_ADDR_SHT33 && !p->v.sht43) || (addr == MP_ADDR_SHT43 && p->v.sht43)) {
		if (!part_acks(p, SIM_PROBE_SHT)) {
			return false;
		}
		bad = p->v.fault[SIM_PROBE_SHT] == SIM_PROBE_BAD;
		uint16_t cmd = wlen >= 2 ? sys_get_be16(w) : (wlen ? w[0] : 0);
		bool serial = p->v.sht43 ? (wlen == 1 && w[0] == 0x89) : (wlen == 2 && cmd == 0x3780);
		bool known = wlen == 0 || serial ||
			     (p->v.sht43 ? (wlen == 1 && (w[0] == 0x94 || w[0] == 0xfd))
					 : (wlen == 2 && (cmd == 0x30a2 || cmd == 0x2400)));

		if (!known) {
			*nack_byte = 1; /* unknown command */
			return true;
		}
		uint8_t out[6];

		if (serial) {
			sht_word(&out[0], 0x5354, false); /* "ST" */
			sht_word(&out[3], 0x4b00 + (d->rom[1] & 0xff), false);
		} else {
			float t = (p->v.temperature + 45.0f) / 175.0f * 65535.0f;
			float h = p->v.sht43 ? (p->v.humidity + 6.0f) / 125.0f * 65535.0f
					     : p->v.humidity / 100.0f * 65535.0f;

			sht_word(&out[0], raw_u16(t), bad);
			sht_word(&out[3], raw_u16(h), false);
		}
		memcpy(r, out, MIN(rlen, 6));
		return true;
	}

	if (addr == MP_ADDR_OPT3001 && !p->v.sht43) {
		if (!part_acks(p, SIM_PROBE_LIGHT)) {
			return false;
		}
		bad = p->v.fault[SIM_PROBE_LIGHT] == SIM_PROBE_BAD;
		if (wlen >= 1) {
			p->opt_ptr = w[0];
		}
		if (wlen >= 3 && p->opt_ptr == 0x01) {
			p->opt_config = sys_get_be16(&w[1]);
		}
		if (rlen) {
			uint16_t v = 0xffff;

			if (p->opt_ptr == 0x00) {
				float m = MAX(p->v.lux, 0.0f) / 0.01f;
				int e = 0;

				while (e < 11 && m > 4095.0f) {
					m /= 2.0f;
					e++;
				}
				v = (uint16_t)((e << 12) | MIN(lroundf(m), 4095));
			} else if (p->opt_ptr == 0x01) {
				/* Single shot done: M back to 00, CRF set */
				v = p->opt_config;
				if (!bad) {
					v = (v & ~0x0600) | 0x0080;
				} else {
					v &= ~0x0080;
				}
			} else if (p->opt_ptr == 0x7e) {
				v = 0x5449;
			}
			r[0] = v >> 8;
			if (rlen > 1) {
				r[1] = v & 0xff;
			}
		}
		return true;
	}

	if (addr == MP_ADDR_SI7210) {
		if (!part_acks(p, SIM_PROBE_MAG)) {
			return false;
		}
		bad = p->v.fault[SIM_PROBE_MAG] == SIM_PROBE_BAD;
		if (wlen >= 2 && w[0] == 0xc4) {
			p->si_fresh = (w[1] & BIT(2)) != 0; /* ONEBURST */
		}
		if (rlen) {
			int raw = CLAMP((int)lroundf(p->v.mt / 0.00125f) + 16384, 0, 32767);
			uint8_t reg = wlen >= 1 ? w[0] : 0;

			if (reg == 0xc1) {
				r[0] = (uint8_t)((raw >> 8) & 0x7f) | ((p->si_fresh && !bad) ? BIT(7) : 0);
			} else if (reg == 0xc2) {
				r[0] = raw & 0xff;
			} else {
				r[0] = 0x00;
			}
		}
		return true;
	}

	if (addr == MP_ADDR_LIS2DH12) {
		if (!part_acks(p, SIM_PROBE_ACCEL)) {
			return false;
		}
		if (wlen >= 1) {
			uint8_t reg = w[0] & 0x7f;
			bool inc = (w[0] & BIT(7)) != 0;

			for (int i = 1; i < wlen; i++) {
				lis2dh_write_reg(p, reg, w[i]);
				reg += inc ? 1 : 0;
			}
			lis2dh_sample(p);
			for (int i = 0; i < rlen; i++) {
				r[i] = lis2dh_read_reg(p, reg);
				reg += inc ? 1 : 0;
			}
		}
		return true;
	}

	return false; /* nobody at this address */
}

/* The DS28E17 command and its parameters are in: run it and queue the reply
 * (busy-poll 0 bit, status, write status, read data). */
static void probe_exec(struct w1_dev *d, int n)
{
	uint8_t hdr[1 + sizeof(d->rx)];
	uint8_t addr = d->rx[0] >> 1;
	int wlen = 0, rlen = 0;
	const uint8_t *w = NULL;
	uint8_t out[2 + MP_MAX_DATA];
	int out_len = 0;
	uint8_t status = 0, wstatus = 0;

	hdr[0] = d->mp_cmd;
	memcpy(&hdr[1], d->rx, n - 2);
	if ((uint16_t)~w1_crc16(W1_CRC16_SEED, hdr, n - 1) != sys_get_le16(&d->rx[n - 2]) ||
	    d->fault == SIM_W1_FAULT_CRC) {
		status = MP_STATUS_CRC;
	}

	switch (d->mp_cmd) {
	case MP_WRITE_STOP:
		wlen = d->rx[1];
		w = &d->rx[2];
		break;
	case MP_READ_STOP:
		rlen = d->rx[1];
		break;
	default: /* MP_WRITE_READ_STOP */
		wlen = d->rx[1];
		w = &d->rx[2];
		rlen = d->rx[2 + wlen];
		break;
	}
	rlen = MIN(rlen, MP_MAX_DATA);

	if (!status) {
		int nack_byte;

		if (!probe_i2c(d, addr, w, wlen, &out[2], rlen, &nack_byte)) {
			status = MP_STATUS_NACK;
		} else if (nack_byte) {
			wstatus = nack_byte;
		}
	}

	out[out_len++] = status;
	if (d->mp_cmd != MP_READ_STOP) {
		out[out_len++] = wstatus;
	}
	if (!status && !wstatus && rlen) {
		memmove(&out[out_len], &out[2], rlen);
		out_len += rlen;
	}
	dev_send(d, out, out_len);
	d->tx_pre = 1;
}

/* Parameter bytes a DS28E17 command needs (CRC included); 0 = not known yet. */
static int probe_need(const struct w1_dev *d, int n)
{
	switch (d->mp_cmd) {
	case MP_WRITE_STOP:
		return n >= 2 ? 2 + d->rx[1] + 2 : 0;
	case MP_READ_STOP:
		return 4;
	case MP_WRITE_READ_STOP:
		return n >= 2 ? 2 + d->rx[1] + 1 + 2 : 0;
	default: /* MP_WRITE_CONFIG */
		return 1;
	}
}

static void probe_rx_byte(struct w1_dev *d)
{
	int n = d->rx_bits / 8;
	int need = probe_need(d, n);

	if (n >= 2 && d->mp_cmd != MP_READ_STOP && d->mp_cmd != MP_WRITE_CONFIG &&
	    (d->rx[1] < 1 || d->rx[1] > MP_MAX_DATA)) {
		d->state = ST_IDLE; /* length the bridge (and this model) rejects */
		return;
	}
	if (!need || n < need) {
		return;
	}
	if (d->mp_cmd == MP_WRITE_CONFIG) {
		d->state = ST_IDLE;
		return;
	}
	probe_exec(d, n);
}

/* One whole byte received in a receiving state. */
static void dev_rx_done(struct w1_dev *d)
{
	switch (d->state) {
	case ST_ROM_CMD:
		switch (d->rx[0]) {
		case ROM_READ:
			dev_send(d, d->rom, 8);
			break;
		case ROM_SKIP:
			dev_rx_start(d, ST_FN_CMD, 1);
			break;
		case ROM_MATCH:
			dev_rx_start(d, ST_MATCH, 8);
			break;
		case ROM_SEARCH:
			d->state = ST_SEARCH;
			d->search_bit = 0;
			d->search_phase = 0;
			break;
		default: /* alarm search (no alarms) and the rest */
			d->state = ST_IDLE;
			break;
		}
		break;
	case ST_MATCH:
		if (memcmp(d->rx, d->rom, 8) == 0) {
			dev_rx_start(d, ST_FN_CMD, 1);
		} else {
			d->state = ST_IDLE;
		}
		break;
	case ST_FN_CMD:
		if (d->probe) {
			switch (d->rx[0]) {
			case MP_WRITE_STOP:
			case MP_READ_STOP:
			case MP_WRITE_READ_STOP:
			case MP_WRITE_CONFIG:
				d->mp_cmd = d->rx[0];
				dev_rx_start(d, ST_MP_RX, 0);
				break;
			default: /* enable sleep and the rest */
				d->state = ST_IDLE;
				break;
			}
			break;
		}
		switch (d->rx[0]) {
		case FN_CONVERT_T:
			update_scratchpad(d);
			dev_send_ones(d); /* conversion done */
			break;
		case FN_READ_SP: {
			uint8_t sp[9];

			scratchpad_out(d, sp);
			dev_send(d, sp, 9);
			break;
		}
		case FN_WRITE_SP:
			dev_rx_start(d, ST_RX, 3);
			break;
		case FN_RECALL:
		case FN_READ_POWER: /* externally powered */
		case FN_COPY_SP:
			dev_send_ones(d);
			break;
		default:
			d->state = ST_IDLE;
			break;
		}
		break;
	case ST_RX:
		memcpy(&d->sp[2], d->rx, 3);
		d->sp[8] = w1_crc(d->sp, 8);
		d->state = ST_IDLE;
		break;
	default:
		break;
	}
}

/* The bit a device drives in this slot: 0 or 1, or -1 when it only samples. */
static int dev_drive(struct w1_dev *d)
{
	if (d->state == ST_TX) {
		if (d->tx_pre > 0) {
			return 0;
		}
		if (d->tx_len < 0) {
			return 1;
		}
		return d->tx_bit < d->tx_len ? (d->tx[d->tx_bit / 8] >> (d->tx_bit % 8)) & 1 : 1;
	}
	if (d->state == ST_SEARCH && d->search_phase < 2) {
		int bit = (d->rom[d->search_bit / 8] >> (d->search_bit % 8)) & 1;

		return d->search_phase == 0 ? bit : !bit;
	}

	return -1;
}

/* End of the slot: the device sees the bus level. */
static void dev_sample(struct w1_dev *d, int bus)
{
	switch (d->state) {
	case ST_TX:
		if (d->tx_pre > 0) {
			d->tx_pre--;
			break;
		}
		if (d->tx_len >= 0 && ++d->tx_bit >= d->tx_len) {
			d->state = ST_IDLE;
		}
		break;
	case ST_SEARCH:
		if (d->search_phase < 2) {
			d->search_phase++;
			break;
		}
		if (bus != ((d->rom[d->search_bit / 8] >> (d->search_bit % 8)) & 1)) {
			d->state = ST_IDLE; /* the master went the other way */
			break;
		}
		d->search_phase = 0;
		if (++d->search_bit == 64) {
			dev_rx_start(d, ST_FN_CMD, 1);
		}
		break;
	case ST_ROM_CMD:
	case ST_MATCH:
	case ST_FN_CMD:
	case ST_RX:
		d->rx[d->rx_bits / 8] |= bus << (d->rx_bits % 8);
		if (++d->rx_bits == d->rx_len * 8) {
			dev_rx_done(d);
		}
		break;
	case ST_MP_RX:
		if (d->rx_bits >= (int)sizeof(d->rx) * 8) {
			d->state = ST_IDLE;
			break;
		}
		d->rx[d->rx_bits / 8] |= bus << (d->rx_bits % 8);
		if (++d->rx_bits % 8 == 0) {
			probe_rx_byte(d);
		}
		break;
	default:
		break;
	}
}

static bool bus_reset(void)
{
	bool presence = false;

	m_resets++;
	for (int i = 0; i < SIM_W1_SENSORS; i++) {
		if (m_dev[i].present) {
			dev_rx_start(&m_dev[i], ST_ROM_CMD, 1);
			presence = true;
		} else {
			m_dev[i].state = ST_IDLE;
		}
	}

	return presence;
}

static int bus_slot(int master)
{
	int bus = master;

	for (int i = 0; i < SIM_W1_SENSORS; i++) {
		if (m_dev[i].present) {
			int bit = dev_drive(&m_dev[i]);

			if (bit == 0) {
				bus = 0;
			}
		}
	}
	for (int i = 0; i < SIM_W1_SENSORS; i++) {
		if (m_dev[i].present) {
			dev_sample(&m_dev[i], bus);
		}
	}

	return bus;
}

static uint8_t bus_byte(uint8_t out)
{
	uint8_t in = 0;

	for (int b = 0; b < 8; b++) {
		in |= bus_slot((out >> b) & 1) << b;
	}

	return in;
}

static void bridge_command(uint8_t cmd, const uint8_t *arg, int arg_len)
{
	m_ptr = REG_STATUS;

	switch (cmd) {
	case CMD_DRST:
		m_config = 0;
		m_status = STATUS_LL | STATUS_RST;
		break;
	case CMD_SRP:
		if (arg_len) {
			m_ptr = arg[0];
		}
		break;
	case CMD_WCFG:
		/* Upper nibble must be the complement of the lower one. */
		if (arg_len && ((arg[0] >> 4) ^ (arg[0] & 0x0f)) == 0x0f) {
			m_config = arg[0] & 0x0f;
			m_status &= ~STATUS_RST;
		}
		m_ptr = REG_CONFIG;
		break;
	case CMD_ADJP:
		if (arg_len) {
			m_port = arg[0];
		}
		m_ptr = REG_PORT;
		break;
	case CMD_1WRS:
		m_status = (m_status & ~(STATUS_PPD | STATUS_RST)) | (bus_reset() ? STATUS_PPD : 0);
		break;
	case CMD_1WSB: {
		int bit = bus_slot(arg_len && (arg[0] & BIT(7)));

		m_status = (m_status & ~STATUS_SBR) | (bit ? STATUS_SBR : 0);
		break;
	}
	case CMD_1WWB:
		if (arg_len) {
			(void)bus_byte(arg[0]);
		}
		break;
	case CMD_1WRB:
		m_data = bus_byte(0xff);
		break;
	case CMD_1WT: {
		int id = bus_slot(1);
		int cmp = bus_slot(1);
		int dir = (id != cmp) ? id : (arg_len && (arg[0] & BIT(7)));

		(void)bus_slot(dir);
		m_status = (m_status & ~(STATUS_SBR | STATUS_TSB | STATUS_DIR)) |
			   (id ? STATUS_SBR : 0) | (cmp ? STATUS_TSB : 0) | (dir ? STATUS_DIR : 0);
		break;
	}
	default:
		break;
	}
}

static uint8_t bridge_read(void)
{
	switch (m_ptr) {
	case REG_DATA:
		return m_data;
	case REG_CONFIG:
		return m_config;
	case REG_PORT:
		return m_port;
	default:
		return m_status;
	}
}

void sim_w1_set(int index, float temperature)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		m_dev[index].temperature = temperature;
	}
}

void sim_w1_set_present(int index, bool present)
{
	K_SPINLOCK(&m_lock) {
		if (index < 0) {
			m_bridge_present = present;
		} else if (index < SIM_W1_SENSORS) {
			m_dev[index].present = present;
			m_dev[index].state = ST_IDLE;
		}
	}
}

void sim_w1_set_probe(int index, bool probe)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		struct w1_dev *d = &m_dev[index];

		if (d->probe != probe) {
			d->probe = probe;
			rom_init(d, index);
			probe_init(&d->pm);
		}
		d->state = ST_IDLE;
	}
}

void sim_w1_set_fault(int index, enum sim_w1_fault fault)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		m_dev[index].fault = fault;
	}
}

void sim_w1_get_kind(int index, bool *probe, enum sim_w1_fault *fault)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		*probe = m_dev[index].probe;
		*fault = m_dev[index].fault;
	}
}

void sim_probe_set(int index, enum sim_probe_part part, const float *values)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		struct probe *p = &m_dev[index].pm;

		switch (part) {
		case SIM_PROBE_SHT:
			p->v.temperature = values[0];
			p->v.humidity = values[1];
			break;
		case SIM_PROBE_TMP:
			p->v.temperature_aux = values[0];
			break;
		case SIM_PROBE_LIGHT:
			p->v.lux = values[0];
			break;
		case SIM_PROBE_MAG:
			p->v.mt = values[0];
			break;
		case SIM_PROBE_ACCEL:
			memcpy(p->v.accel, values, sizeof(p->v.accel));
			lis2dh_sample(p);
			lis2dh_eval(p);
			break;
		default:
			break;
		}
	}
}

void sim_probe_set_fault(int index, enum sim_probe_part part, enum sim_probe_fault fault)
{
	if (index < 0 || index >= SIM_W1_SENSORS || part >= SIM_PROBE_PARTS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		m_dev[index].pm.v.fault[part] = fault;
	}
}

void sim_probe_set_sht43(int index, bool sht43)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		m_dev[index].pm.v.sht43 = sht43;
	}
}

void sim_probe_get(int index, struct sim_probe_state *state)
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		*state = m_dev[index].pm.v;
	}
}

void sim_w1_get(int index, float *temperature, bool *present, uint8_t rom[8])
{
	if (index < 0 || index >= SIM_W1_SENSORS) {
		return;
	}
	K_SPINLOCK(&m_lock) {
		*temperature = m_dev[index].temperature;
		*present = m_dev[index].present;
		memcpy(rom, m_dev[index].rom, 8);
	}
}

void sim_w1_bus(bool *present, uint32_t *resets)
{
	K_SPINLOCK(&m_lock) {
		*present = m_bridge_present;
		*resets = m_resets;
	}
}

static int emul_ds2484_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				int addr)
{
	ARG_UNUSED(target);
	ARG_UNUSED(addr);
	int ret = 0;

	K_SPINLOCK(&m_lock) {
		if (!m_bridge_present) {
			ret = -EIO;
			K_SPINLOCK_BREAK;
		}
		for (int i = 0; i < num_msgs; i++) {
			struct i2c_msg *msg = &msgs[i];

			if (msg->flags & I2C_MSG_READ) {
				for (uint32_t j = 0; j < msg->len; j++) {
					msg->buf[j] = bridge_read();
				}
			} else if (msg->len > 0) {
				bridge_command(msg->buf[0], &msg->buf[1], msg->len - 1);
			}
		}
	}

	return ret;
}

static const struct i2c_emul_api emul_ds2484_api = {
	.transfer = emul_ds2484_transfer,
};

static int emul_ds2484_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	for (int i = 0; i < SIM_W1_SENSORS; i++) {
		dev_init(i);
		m_dev[i].temperature = 20.0f + i;
		m_dev[i].present = true;
	}

	return 0;
}

EMUL_DT_INST_DEFINE(0, emul_ds2484_init, NULL, NULL, &emul_ds2484_api, NULL);
