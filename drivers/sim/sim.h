/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STICKER_DRIVERS_SIM_SIM_H_
#define STICKER_DRIVERS_SIM_SIM_H_

/* STICKER simulator: what the emulated peripherals report. Set from the `sim`
 * shell command (sim_shell.c) or by a test harness through it. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ADC pin voltage of one channel, mV (sim_adc.c). */
void sim_adc_set_mv(uint8_t channel, int32_t mv);
int32_t sim_adc_get_mv(uint8_t channel);

/* SHT4x reading; present=false makes the sensor stop answering (emul_sht4x.c). */
void sim_sht4x_set(float temperature, float humidity);
void sim_sht4x_set_present(bool present);
void sim_sht4x_get(float *temperature, float *humidity, bool *present);

/* OPT3001 illuminance in lux (emul_opt3001.c). */
void sim_opt3001_set(float lux);
void sim_opt3001_set_present(bool present);
void sim_opt3001_get(float *lux, bool *present);

/* MPL3115A2 pressure (hPa; altitude derives from it) and temperature
 * (emul_mpl3115a2.c). */
void sim_mpl3115a2_set(float pressure_hpa, float temperature);
void sim_mpl3115a2_set_present(bool present);
void sim_mpl3115a2_get(float *pressure_hpa, float *temperature, bool *present);

/* LIS2DH12 acceleration in m/s^2; a change is evaluated against the armed
 * interrupt generators. events = INT1/INT2 events so far (emul_lis2dh.c). */
void sim_lis2dh_set(float x, float y, float z);
void sim_lis2dh_set_present(bool present);
void sim_lis2dh_get(float accel[3], bool *present, uint32_t events[2]);

/* 1-Wire devices on the DS2484 bus (emul_ds2484.c): each is a DS18B20
 * thermometer (family 0x28) or a machine probe (DS28E17 1-Wire-to-I2C bridge,
 * family 0x19, with SHT33 or SHT43, TMP112, OPT3001, Si7210 and LIS2DH12 behind
 * it). Index -1 in set_present is the bridge itself. */
#define SIM_W1_SENSORS 4

/* Whole-device fault. DS18B20: NODATA = scratchpad reads all 0xff, CRC = bad
 * scratchpad CRC, POR85 = +85 °C power-on value, RANGE = 150 °C (out of the
 * part's range). Probe: NODATA = no I2C part answers, CRC = the DS28E17 reports
 * a CRC error for every command; POR85/RANGE do not apply. */
enum sim_w1_fault {
	SIM_W1_FAULT_NONE,
	SIM_W1_FAULT_NODATA,
	SIM_W1_FAULT_CRC,
	SIM_W1_FAULT_POR85,
	SIM_W1_FAULT_RANGE,
};

void sim_w1_set(int index, float temperature);
void sim_w1_set_present(int index, bool present);
void sim_w1_set_probe(int index, bool probe);
void sim_w1_set_fault(int index, enum sim_w1_fault fault);
void sim_w1_get(int index, float *temperature, bool *present, uint8_t rom[8]);
void sim_w1_get_kind(int index, bool *probe, enum sim_w1_fault *fault);
void sim_w1_bus(bool *present, uint32_t *resets);

/* Machine-probe parts. */
enum sim_probe_part {
	SIM_PROBE_SHT,   /* SHT33 @0x45 or SHT43 @0x44: temperature, humidity */
	SIM_PROBE_TMP,   /* TMP112 @0x48: temperature-aux */
	SIM_PROBE_LIGHT, /* OPT3001 @0x44 (absent with an SHT43: same address) */
	SIM_PROBE_MAG,   /* Si7210 @0x32: magnetic field */
	SIM_PROBE_ACCEL, /* LIS2DH12 @0x19: acceleration, tilt interrupt */
	SIM_PROBE_PARTS,
};

/* Part fault: NACK = the part does not acknowledge its address; BAD = it
 * answers with data the firmware rejects (SHT: CRC, TMP112: conversion not
 * done, OPT3001: conversion not ready, Si7210: result not fresh, LIS2DH12: no
 * new sample). */
enum sim_probe_fault {
	SIM_PROBE_OK,
	SIM_PROBE_NACK,
	SIM_PROBE_BAD,
};

struct sim_probe_state {
	bool sht43;
	float temperature, humidity; /* SHT */
	float temperature_aux;      /* TMP112 */
	float lux;                  /* OPT3001 */
	float mt;                   /* Si7210, mT */
	float accel[3];             /* LIS2DH12, m/s^2 */
	enum sim_probe_fault fault[SIM_PROBE_PARTS];
	uint32_t tilt_events;       /* INT1 (tilt) events latched so far */
};

/* values: SHT {°C, %RH}, TMP {°C}, LIGHT {lux}, MAG {mT}, ACCEL {x, y, z}. */
void sim_probe_set(int index, enum sim_probe_part part, const float *values);
void sim_probe_set_fault(int index, enum sim_probe_part part, enum sim_probe_fault fault);
void sim_probe_set_sht43(int index, bool sht43);
void sim_probe_get(int index, struct sim_probe_state *state);

/* Drive an input of a hardwario,sim-gpio port (sim_gpio.c). */
struct device;
int sim_gpio_input_set(const struct device *port, uint8_t pin, int level);

/* SX1262 emulator state (emul_sx126x.c); mode = status-byte chip mode. */
void sim_sx126x_status(uint32_t *freq_hz, uint8_t *mode, uint32_t *tx, uint32_t *rx, bool *peer);

/* ST25DV emulator (emul_st25dv.c): RF field on/off and the chip state. */
void sim_st25dv_field(bool on);
void sim_st25dv_status(bool *field, bool *vcc, uint8_t *mb_ctrl, uint8_t *gpo_dyn,
		       uint32_t *rf_puts, uint32_t *host_puts);

#ifdef __cplusplus
}
#endif

#endif /* STICKER_DRIVERS_SIM_SIM_H_ */
