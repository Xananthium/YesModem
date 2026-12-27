/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Raw-SPI SX1262: RSSI + CW only. V3 map: SCK 9 MOSI 10 MISO 11 NSS 8 RST 12 BUSY 13
 * (high while busy) VEXT 36 active low; TCXO on DIO3 1.8 V, RF switch on DIO2. Opcodes
 * from the Semtech SX1261/2 datasheet ch. 13. No range fences: the FRF write is the
 * experiment (chip measurably tunes 90-6000 MHz; cal bytes saturate ~1 GHz, writes pass). */

#include <errno.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "sdr_os.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"

#include "sx1262.h"

#define SX1262_PIN_NSS   8
#define SX1262_PIN_SCK   9
#define SX1262_PIN_MOSI 10
#define SX1262_PIN_MISO 11
#define SX1262_PIN_RST   12
#define SX1262_PIN_BUSY  13
#define SX1262_PIN_VEXT  36

#define SX1262_SPI_CLOCK_HZ (1 * 1000 * 1000)

/* SX126x opcodes (datasheet ch. 13.4) */
#define OP_NOP                 0x00
#define OP_SET_STANDBY         0x80
#define OP_SET_RX              0x82
#define OP_CALIBRATE           0x89
#define OP_CALIBRATE_IMG       0x98
#define OP_SET_DIO2_RF_SWITCH  0x9D
#define OP_SET_DIO3_TCXO       0x97
#define OP_SET_PACKET_TYPE     0x8A
#define OP_SET_RF_FREQUENCY    0x86
#define OP_SET_MOD_PARAMS      0x8B
#define OP_SET_PKT_PARAMS      0x8C
#define OP_SET_TX              0x83
#define OP_SET_TX_PARAMS       0x8E
#define OP_SET_PA_CONFIG       0x95
#define OP_WRITE_REG           0x0D
#define OP_GET_STATUS          0xC0
#define OP_GET_VERSION         0x10
#define OP_GET_RSSI_INST       0x15
#define OP_SET_DIO_IRQ_PARAMS  0x08
#define OP_GET_IRQ_STATUS      0x12
#define OP_CLEAR_IRQ_STATUS    0x02
#define OP_READ_REG            0x1D
#define OP_SET_DIO3_AS_TCXO    OP_SET_DIO3_TCXO
#define OP_SET_REG_MODE        0x96
#define OP_SET_DIO2_RF_SWITCH  0x9D

static spi_device_handle_t dev;
static int32_t *raw_edges;
static size_t raw_n, raw_capacity;
static uint32_t raw_rate_khz;

/* Bench experiment, set from console 'y[,khz,dbm,VARIANT]' before tx_cw: bit 1 = DIO2 is NOT
 * the RF switch (leave the switch in its passive default), bit 2 = VEXT at 1 not 0.
 * If a flipped polarity is what this board wants, the bloom shows on esp_sdr. No guesswork
 * about which chip pin drives what: we flip and listen. */
unsigned sx1262_tx_variant;

/* NSS framed by hand: one low pulse per command; a bare NSS pulse wakes the chip. */
static void nss_low(void)  { gpio_set_level(SX1262_PIN_NSS, 0); }
static void nss_high(void) { gpio_set_level(SX1262_PIN_NSS, 1); }

static void nss_wake(void)
{
	nss_low();
	spi_transaction_t t = {.length = 8, .cmd = OP_NOP};
	(void)spi_device_polling_transmit(dev, &t);
	nss_high();
}

static int xfer(const uint8_t *tx, uint8_t *rx, unsigned bits)
{
	spi_transaction_t t = {0};
	t.length = bits;
	t.tx_buffer = tx;
	t.rx_buffer = rx;
	return spi_device_polling_transmit(dev, &t) == ESP_OK ? 0 : -EIO;
}

static int cmd_write(uint8_t op, const uint8_t *args, unsigned nbytes)
{
	uint8_t buf[1 + 12];
	buf[0] = op;
	for (unsigned i = 0; i < nbytes; i++) buf[1 + i] = args[i];
	nss_low();
	const int rc = xfer(buf, NULL, 8u * (1u + nbytes));
	nss_high();
	return rc;
}

/* One read frame: opcode clocks out the previous command's status, then status + nbytes. */
static int cmd_read(uint8_t op, uint8_t *out, unsigned nbytes, uint8_t *rx_status)
{
	const uint8_t opcode = op;
	uint8_t rb[1 + 4] = {0};
	nss_low();
	int rc = xfer(&opcode, NULL, 8);
	if (rc == 0) rc = xfer(NULL, rb, 8u * (1u + nbytes));
	nss_high();
	if (rc != 0) return rc;
	if (rx_status) *rx_status = rb[0];
	for (unsigned i = 0; i < nbytes; i++) out[i] = rb[1 + i];
	return 0;
}

static int wait_busy(uint32_t timeout_ms)
{
	for (uint32_t waited = 0; waited < timeout_ms; waited += 2) {
		if (gpio_get_level(SX1262_PIN_BUSY) == 0) return 0;
		vTaskDelay(pdMS_TO_TICKS(2));
	}
	return -ETIMEDOUT;
}

/* GetStatus 0xC0: take the byte carrying a valid mode nibble (2-7); absent chip reads 00/FF. */
static int get_status(uint8_t *status)
{
	const uint8_t op = OP_GET_STATUS;
	uint8_t rb[2] = {0, 0};
	nss_low();
	int rc = xfer(&op, rb, 8);
	if (rc == 0) { uint8_t r2; rc = xfer(NULL, &r2, 8); if (rc == 0) rb[1] = r2; }
	nss_high();
	const unsigned n = rb[1] >> 4;
	*status = (n >= 2 && n <= 7) ? rb[1] : rb[0];
	return rc;
}

static int standby_rc(void)
{
	const uint8_t mode = 0x00;
	const int rc = cmd_write(OP_SET_STANDBY, &mode, 1);
	return rc == 0 ? wait_busy(50) : rc;
}

static int wr_reg(uint16_t addr, uint8_t val)
{
	const uint8_t args[3] = { (uint8_t)(addr >> 8), (uint8_t)addr, val };
	return cmd_write(OP_WRITE_REG, args, 3);
}

int sx1262_begin(unsigned *status, unsigned *version)
{
	gpio_config_t io = {
		.pin_bit_mask = (1ULL << SX1262_PIN_NSS) | (1ULL << SX1262_PIN_RST) | (1ULL << SX1262_PIN_VEXT),
		.mode = GPIO_MODE_OUTPUT,
	};
	gpio_config_t ib = { .pin_bit_mask = 1ULL << SX1262_PIN_BUSY, .mode = GPIO_MODE_INPUT, .pull_down_en = GPIO_PULLDOWN_ENABLE };
	if (gpio_config(&io) != ESP_OK || gpio_config(&ib) != ESP_OK) return -EIO;
	gpio_set_level(SX1262_PIN_NSS, 1);
	gpio_set_level(SX1262_PIN_VEXT, 0);
	gpio_set_level(SX1262_PIN_RST, 1);

	/* Bus + device persist once built: a second begin per boot must not re-init the bus
	 * (INVALID_STATE). The reset/wake/identity path below re-links it every time. */
	if (!dev) {
		spi_bus_config_t bus = {
			.mosi_io_num = SX1262_PIN_MOSI, .miso_io_num = SX1262_PIN_MISO, .sclk_io_num = SX1262_PIN_SCK,
			.quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 32,
		};
		if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return -EIO;
		const spi_device_interface_config_t dc = {
			.mode = 0, .clock_speed_hz = SX1262_SPI_CLOCK_HZ, .spics_io_num = -1, .queue_size = 1,
		};
		if (spi_bus_add_device(SPI2_HOST, &dc, &dev) != ESP_OK) return -EIO;
	}

	gpio_set_level(SX1262_PIN_RST, 0);
	vTaskDelay(pdMS_TO_TICKS(2));
	gpio_set_level(SX1262_PIN_RST, 1);
	vTaskDelay(pdMS_TO_TICKS(10));

	nss_wake();
	vTaskDelay(pdMS_TO_TICKS(2));   /* wake busy + TCXO ramp */
	(void)wait_busy(100);
	const int rc0 = standby_rc();
	if (rc0 != 0) return rc0;

	uint8_t st = 0;
	get_status(&st);
	if (status) *status = st;
	uint8_t ver = 0;
	(void)cmd_read(OP_GET_VERSION, &ver, 1, NULL);
	if (version) *version = ver;

	/* Identity = hardware truth: a valid mode nibble after Standby means the SX126x answers. */
	const unsigned n = st >> 4;
	if (n < 2 || n > 6) return SX1262_CHIP_UNKNOWN;

	/* DIO3 = TCXO 1.8 V (10 ms timeout in 10 us steps); DIO2 = RF switch, RX fallback. */
	static const uint8_t tcxo[4] = { 0x02, 0x00, 0x03, 0xE8 };
	(void)cmd_write(OP_SET_DIO3_TCXO, tcxo, 4);
	vTaskDelay(pdMS_TO_TICKS(12));
	(void)wait_busy(20);
	static const uint8_t sw_on = 0x01;
	(void)cmd_write(OP_SET_DIO2_RF_SWITCH, &sw_on, 1);

	static const uint8_t cal_all = 0x3F;   /* every cal block (image re-run per tune) */
	(void)cmd_write(OP_CALIBRATE, &cal_all, 1);
	vTaskDelay(pdMS_TO_TICKS(3));
	(void)wait_busy(50);

	static const uint8_t ptype[2] = { 0x00, 0x00 };   /* GFSK */
	(void)cmd_write(OP_SET_PACKET_TYPE, ptype, 2);

	/* FSK modem for RSSI, raw = hz * 2^25 / 32 MHz: 4.8 kbps (5033), dev 5 kHz (5242),
	 * BT 0.5 = 0x09, BW 156.25 kHz = 0x1A. Set once here; tx_cw relies on it. */
	static const uint8_t modp[8] = { 0x00, 0x13, 0xA9, 0x09, 0x1A, 0x00, 0x14, 0x7A };
	(void)cmd_write(OP_SET_MOD_PARAMS, modp, 8);

	/* FSK packet params: never received, RSSI only (fixed len, payload 0, CRC/whitening off). */
	static const uint8_t pktp[9] = { 0x00, 0x08, 0x05, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00 };
	(void)cmd_write(OP_SET_PKT_PARAMS, pktp, 9);
	(void)wr_reg(0x089B, 0x14);   /* RSSI average window 8: fewer, longer samples */
	return SX1262_CHIP_SX126X;
}

/* CalibrateImage band pair fs = odd((f-5)/4 MHz), pa = odd((f+5)/4 MHz). Bytes saturate past
 * ~1 GHz but the write always succeeds, so every tune runs it. */
static void calibrate_image(unsigned khz)
{
	const unsigned f0 = khz / 1000U > 5U ? khz / 1000U : 6U;   /* no unsigned underflow below 6 MHz */
	uint8_t fs = (uint8_t)((f0 - 5U) / 4U), pa = (uint8_t)((f0 + 5U) / 4U);
	if (!(fs & 1U) && fs > 1U) fs--;
	if (!(pa & 1U)) pa++;
	const uint8_t img[2] = { fs, pa };
	(void)cmd_write(OP_CALIBRATE_IMG, img, 2);
	(void)wait_busy(25);
}

/* FRF = f_hz * 2^25 / 32 MHz, 25-bit write (datasheet 13.4.8). Whole chip range. */
static void set_frf(unsigned khz)
{
	const uint64_t frf = ((uint64_t)khz * 1000ULL * (1ULL << 25)) / 32000000ULL;
	const uint8_t freq[4] = { (uint8_t)(frf >> 24), (uint8_t)(frf >> 16), (uint8_t)(frf >> 8), (uint8_t)frf };
	(void)cmd_write(OP_SET_RF_FREQUENCY, freq, 4);
	(void)wait_busy(20);
}

int sx1262_rssi_khz(unsigned khz, unsigned *status, int *rssi_dbm10)
{
	if (!dev && sx1262_begin(NULL, NULL) <= 0) return -EINVAL;

	calibrate_image(khz);
	set_frf(khz);
	static const uint8_t rx_to[3] = { 0xFF, 0xFF, 0xFF };   /* RX continuous (64 us steps) */
	if (cmd_write(OP_SET_RX, rx_to, 3) != 0) return -EIO;
	(void)wait_busy(25);
	vTaskDelay(pdMS_TO_TICKS(6));   /* let the RSSI average settle after the tune */

	/* GetRssiInst answers Status then RssiInst; if the status nibble is in the first byte
	 * instead, swap. Quiet chip returns 0 in RssiInst. dBm = -RssiInst/2. */
	uint8_t out[3], st = 0;
	const int rc = cmd_read(OP_GET_RSSI_INST, out, 3, &st);
	if (rc != 0) return rc;
	const unsigned ns = st >> 4, no = out[0] >> 4;
	uint8_t raw = out[0];
	if (!(ns >= 2 && ns <= 7) && no >= 2 && no <= 7) { raw = st; st = out[0]; }
	*rssi_dbm10 = -5 * (int)raw;
	get_status(&st);
	if (status) *status = st;

	(void)standby_rc();
	return 0;
}

int sx1262_tx_cw(unsigned khz, int pout_dbm)
{
	if (!dev && sx1262_begin(NULL, NULL) <= 0) return -EINVAL;

	const int rc0 = standby_rc();   /* PA config is a Standby-mode command */
	if (rc0 != 0) return rc0;
	if (sx1262_tx_variant & 1U) {
		const uint8_t d2 = 0x00;   /* DIO2 back to plain DIO2: RF switch never asserted */
		(void)cmd_write(OP_SET_DIO2_RF_SWITCH, &d2, 1);
	}
	if (sx1262_tx_variant & 2U) gpio_set_level(SX1262_PIN_VEXT, 1);
	static const uint8_t pac[4] = { 0x04, 0x07, 0x00, 0x01 };   /* vendor SX1262: duty max, hpMax, SX1262, LUT1 */
	(void)cmd_write(OP_SET_PA_CONFIG, pac, 4);
	(void)wait_busy(25);   /* datasheet ambiguous on 0x95 BUSY: no-op if low, saves the power write if not */
	const uint8_t txp[2] = { (uint8_t)(int8_t)pout_dbm, 0x00 };   /* dBm straight into the twos-complement byte; no clamp, PA saturates */
	(void)cmd_write(OP_SET_TX_PARAMS, txp, 2);
	calibrate_image(khz);
	set_frf(khz);
	static const uint8_t tx_to[3] = { 0x00, 0x00, 0x00 };   /* timeout 0: TX holds until the next mode command */
	if (cmd_write(OP_SET_TX, tx_to, 3) != 0) return -EIO;
	(void)wait_busy(50);
	return 0;
}

/* Raw OOK: DIO1 receives the demodulated stream (RX) and DIO2 drives the GFSK modulator (TX).
 * Edges are signed microseconds; ISR only timestamps, no dynamic allocation in the radio interrupt. */
static void IRAM_ATTR raw_rx_edge(void *arg)
{
	(void)arg;
	static int64_t previous;
	const int64_t now = esp_timer_get_time();
	const int level = gpio_get_level(14);
	if (previous == 0) { previous = now; return; }
	const int64_t delta = now - previous;
	if (delta > 0 && raw_n < raw_capacity) {
		const int32_t d = delta > INT32_MAX ? INT32_MAX : (int32_t)delta;
		raw_edges[raw_n++] = level ? -d : d;
	}
	previous = now;
}

static void raw_upload(void)
{
	sdr_console_printf("SUB %u %u\n", (unsigned)raw_rate_khz, (unsigned)raw_n);
	for (size_t i = 0; i < raw_n; i++) {
		sdr_console_printf("%s%ld", i % 16 ? " " : "RAW ", (long)raw_edges[i]);
		if (i % 16 == 15 || i + 1 == raw_n) sdr_console_write("\n", 1);
	}
	sdr_console_printf("SUB END %ld\n", (long)raw_n);
}

int sx1262_raw_record(unsigned khz, unsigned max_edges, uint32_t timeout_ms)
{
	if (!dev || !max_edges || !timeout_ms) return -EINVAL;
	free(raw_edges); raw_edges = NULL; raw_n = 0;
	raw_edges = heap_caps_malloc(max_edges * sizeof(*raw_edges), MALLOC_CAP_8BIT);
	if (!raw_edges) return -ENOMEM;
	raw_capacity = max_edges; raw_rate_khz = khz;
	(void)sx1262_rssi_khz(khz, &(unsigned){0}, &(int){0});
	static const uint8_t irq[8] = { 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0 };
	(void)cmd_write(OP_SET_DIO_IRQ_PARAMS, irq, sizeof irq);
	const gpio_config_t in = { .pin_bit_mask = 1ULL << 14, .mode = GPIO_MODE_INPUT };
	if (gpio_config(&in) != ESP_OK || gpio_set_intr_type(14, GPIO_INTR_ANYEDGE) != ESP_OK ||
	    gpio_install_isr_service(0) != ESP_OK) {
		/* Already-installed ISR service is okay; the new handler is still added below. */
	}
	(void)gpio_isr_handler_add(14, raw_rx_edge, NULL);
	gpio_intr_enable(14);
	const int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
	while (esp_timer_get_time() < end && raw_n < raw_capacity && sdr_console_getc() != 3) vTaskDelay(pdMS_TO_TICKS(5));
	gpio_intr_disable(14); gpio_isr_handler_remove(14);
	(void)standby_rc(); raw_upload();
	return 0;
}

int sx1262_raw_replay(unsigned khz, unsigned repeat)
{
	if (!dev || !raw_n || !repeat) return -EINVAL;
	/* Direct DIO2 modulation requires the board RF switch held in TX, not automatic DIO2 control.
	 * The existing board-specific tx_cw setup is the tested PA/antenna path. */
	(void)sx1262_tx_cw(khz, 17);
	for (unsigned r = 0; r < repeat; r++) {
		for (size_t i = 0; i < raw_n; i++) {
			if (sdr_console_getc() == 3) break;
			const uint32_t duration = raw_edges[i] < 0 ? (uint32_t)-raw_edges[i] : (uint32_t)raw_edges[i];
			gpio_set_level(14, raw_edges[i] > 0);
			const int64_t until = esp_timer_get_time() + duration;
			while (esp_timer_get_time() < until) {}
		}
	}
	gpio_set_level(14, 0);
	(void)sx1262_tx_stop();
	sdr_console_printf("EVT subghz_replay,done,edges=%u\n", (unsigned)raw_n);
	return 0;
}

int sx1262_tx_stop(void)
{
	if (!dev && sx1262_begin(NULL, NULL) <= 0) return -EINVAL;
	const int rc0 = standby_rc();
	if (rc0 != 0) return rc0;
	static const uint8_t rx_to[3] = { 0xFF, 0xFF, 0xFF };   /* back to idle-RX for a later retune */
	if (cmd_write(OP_SET_RX, rx_to, 3) != 0) return -EIO;
	(void)wait_busy(25);
	return 0;
}
