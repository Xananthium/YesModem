/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Minimal raw-SPI driver for the SX1262 (possibly SX1276) on the Heltec-clone ESP32-S3 dev board,
 * for RSSI sweeps at sub-GHz. Written against the Semtech SX1261/2 datasheet command set; no
 * third-party radio library. */

#pragma once
#include <stdint.h>


enum sx1262_chip {
	SX1262_CHIP_UNKNOWN = 0,
	SX1262_CHIP_SX126X = 1,   /* GetStatus 0xC0 shows a valid chip-mode nibble */
	SX1262_CHIP_SX127X = 2,   /* SX127x-style VERSION register 0x42 read = 0x12 */
};

/* Wake, reset-if-wired, TCXO/DIO2 setup, GFSK modem. Returns an enum sx1262_chip, or negative on
 * SPI/GPIO failure. Identity details land in *status (last GetStatus byte) and *version (the byte
 * read back from 0x10 on SX126x / from reg 0x42 on the SX127x guess). */
int sx1262_begin(unsigned *status, unsigned *version);

/* Tune to khz (e.g. 631350 for n71's 631.35 MHz anchor), idle-RX, read GetRssiInst.
 * *status gets the SX1262 status byte, *rssi_dbm10 the RSSI in dBm x 10 (datasheet: dBm = -RssiInst/2).
 * Returns 0 or a negative errno. */
int sx1262_rssi_khz(unsigned khz, unsigned *status, int *rssi_dbm10);

/* Unmodulated-carrier TX at khz / pout_dbm (power byte raw, no clamp): SetStandby(RC) ->
 * SetPaConfig {0x04,0x07,SX1262,LUT} -> SetTxParams(power dBm) -> CalibrateImage -> SetRfFrequency ->
 * SetModulationParams(GFSK) -> SetTx(timeout 0 = hold forever). The chip keeps TX until tx_stop.
 * Returns 0 or a negative errno. */
int sx1262_tx_cw(unsigned khz, int pout_dbm);

/* Set before tx_cw to experiment with the RF path: bit1 = leave the DIO2 RF switch alone
 * (chip default, never asserted), bit2 = VEXT high instead of low. 0 = the normal path. */
extern unsigned sx1262_tx_variant;

/* End TX: SetStandby(RC) then SetRx(continuous), returning the chip to the idle-RX state a later
 * RSSI tune expects. Returns 0 or a negative errno. */
int sx1262_tx_stop(void);

/* Flipper-style raw OOK through DIO2 direct GFSK modulation. Positive edges = high, negative = low.
 * Recording uses the demodulated bit stream; replay holds the switch in TX. All durations are microseconds. */
int sx1262_raw_record(unsigned khz, unsigned max_edges, uint32_t timeout_ms);
int sx1262_raw_replay(unsigned khz, unsigned repeat);
unsigned sx1262_raw_count(void);
