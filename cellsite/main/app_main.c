/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* CellSite: the ESP32-S3 as an LTE cell tower (eNB). A band-2, 10 MHz cell: PSS/SSS, CRS, the PBCH with the MIB
 * (50 PRB, 2 antenna ports) and SIB2 in subframe 0, SIB1 (TAC 1, the PLMN of the first test card on the boot line) in
 * subframe 5. In between it hears the random access and the uplink of the cards' UEs and attaches them (enb_m4.h).
 * Cards are optional on the boot line: they name the tower's PLMN and make attach possible, but the tower
 * transmits with zero cards and with a card the enb layer refuses (its rc is printed, never a gate).
 * Radio parameters take console arguments after the key, comma-separated: key[<ppb>][,<v1>,<v2>...].
 *
 * The radio and its DAC staging run on a dedicated pinned core, like the UE apps. */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "enb_stream.h"
#include "enb_m4.h"
#include "enb_beacon.h"
#include "tower_core.h"
#include "s3_lte_sec.h"
#include "board_xtal.h"
#include "esp_sdr/esp_sdr.h"
#include "esp_sdr/esp_sdr_tx.h"
#include "esp_sdr/esp_sdr_rx.h"
#include "sdr_os.h"
#include "sx1262.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"

#define LTE_RADIO_CORE  1
#define LTE_STACK_BYTES 12288U   /* measured high-water mark leaves ~9 KB of 16 KB free; 12 KB keeps ~4.9 KB margin */
#define LTE_TASK_PRIO   (SDR_TASK_PRIO_BASE - SDR_TASK_PRIO_RADIO)

/* Band 2 downlink, EARFCN 900 (T-Mobile's PCS): the DAC-rate images at TOWER_DL_MHZ +/- 40 MHz land at 1920 and
 * 2000 MHz, outside the band's downlink (1930-1995 MHz), so a phone cannot camp on an image and send its uplink
 * 40 MHz off. Band 2 is the only T-Mobile LTE band whose pairs both sit inside what this radio can tune. */
#define TOWER_DL_MHZ 1960U
#define M4_UL_MHZ    (TOWER_DL_MHZ - 80U)    /* band 2 duplex spacing: 1880 MHz (EARFCN 2150, uplink 1850-1910) */
#define M4_RX_GAIN   20
#ifndef TOWER_CRS_SF
#define TOWER_CRS_SF 0x200    /* the cell's CRS-only subframes (bits 4, 9): 9. Without it a phone's time and frequency
			       * loops run free, and it is lost 2 us (10 s) after each attach. 4 needs heap and staging time */
#endif
#define TOWER_PEAK   500         /* DAC amplitude of the strongest sample (<= 511) */
#define TOWER_GAIN   17          /* TX power ladder 0..17 */

/* The carrier comes from this board's crystal correction (board_xtal NVS, as cell_scan measures and stores it): a
 * commercial UE only takes a carrier within ~4 ppm of its reference, which follows the last cell it camped on, even
 * over a modem reset, so never tune it against one modem alone.
 * The board is silent until its boot line: 'x' followed by ppb stores a correction measured another way (e.g.
 * "x-5000": the stream's slot count against the PC's NTP clock), 'x' alone shows it; 'r' starts the tower (enb_m4.h;
 * test cards optional) for STREAM_SECONDS or its <sec> argument; 'j' jams the NR carriers between beacon bursts
 * first: a camped UE with a suitable NR cell never full-scans (the band priorities in NR SIB24 point it home), so
 * the only way onto this cell without touching the phone is to take its NR away. */
#define STREAM_SECONDS 1800U   /* default; 'r'/'j' take a <sec> argument, no cap but the 32-bit counter */

/* The jam burst: full-amplitude random I/Q over each NR carrier the target's real cells sit on (cell_scan measured
 * 2510.55 and 2600.55 here). At 40 MS/s the noise spans ~20 MHz each side, covering each cell's SSB raster. The TX
 * LO takes one carrier at a time, so they alternate; between bursts the LTE beacon plays, which is the cell a
 * searching phone finds while NR stays noisy. */
#define TOWER_JAM_MHZ_A  2510U
#define TOWER_JAM_MHZ_B  2600U
#define JAM_OPEN_MS      12000U   /* continuous jam on the serving carrier: no re-sync window at all */
#define JAM_BEACON_S     20U      /* pure-beacon camp/attach window of each forcing cycle */
#define JAM_CYCLES       3U       /* cycles before the tower leaves NR alone (cycle length 33 s) */

static uint32_t g_jam_rand;

/* 'e': opt-in vendor test-tone TX bring-up (esp_sdr_tx_cal_bringup, the sequence espiq keys its TX
 * with) run before the NR camp stream and the tx-leak stream. Off by default: every other path is
 * untouched. Rounds 17-20: our own blast reads flat at the phone on n41 -- the PA/band path may be
 * exactly what the vendor tone path calibrates and our DAC-replay path never runs. */
static bool g_tx_cal = true;   /* ON by default: the vendor PA bring-up is the good stuff they left out */

static void jam_fill(uint32_t *b, size_t n)
{
	for (size_t k = 0; k < n; k++) {
		g_jam_rand ^= g_jam_rand << 13;
		g_jam_rand ^= g_jam_rand >> 17;
		g_jam_rand ^= g_jam_rand << 5;
		b[k] = esp_sdr_tx_word((int16_t)((int32_t)(g_jam_rand & 0x3ffU) - 511),
				      (int16_t)((int32_t)((g_jam_rand >> 10) & 0x3ffU) - 511));
	}
}

/* The cellular-deauth form of a jam (Cassidy, 2026-12-25: the interference "has to look like genuinely bad
 * responses from where it's listening"): noise on the carrier only INFLATES the energy an idle UE measures from
 * its cell and keeps it camped; what makes a phone leave a cell is that cell's own signal coming back broken.
 * So: capture a millisecond of the serving carrier on the RX chain, then retransmit it on that same carrier.
 * The waveform arrives again 2-4 ms late into its own future -- the phone's serving cell still sounds like
 * itself, its frame boundary and SFN now collide with a copy of itself, and sync, paging and measurements fail
 * the way they do on a dying network. For seconds seconds, then the RX is handed back to the LTE uplink. */
/* Both NR carriers degraded at once (round 10). Round 9: echoing one carrier demoted it and the phone simply
 * re-homed to the clean sibling -- same site (PCI 954), ARFCN 520110 -- NR outranks LTE in band priority, so the
 * re-home beat any LTE camp. Alternating the capture-echo between the two carriers at ~ms cadence means no NR
 * carrier is ever quiet long enough to win a reselection contest (SSB periodicity is 20 ms; a 2.5 ms hop between
 * them reads as continuous grief on both), and the only clean network air left for the modem to fall back to is
 * the LTE beacon that follows. One radio: strict capture -> echo alternation, retuning each hop.
 * Sweeping jam (Cassidy 2026-12-26: "bounce around... ride up and down where you are"): a parked full-amplitude
 * tone is a beacon, not a jam, and a fully blacked carrier lets the target cell-select away. Each successive
 * burst for a carrier retunes carrier + off, where off walks the triangle path 0,+step,+2*step,...,+span,
 * -step,-2*step,...,-span and wraps back up -- span 25 / step 1 hops across ~50 MHz of a 100 MHz NR channel.
 * Each carrier keeps its own sweep counter; span 0 (or step 0) parks it: byte-for-byte the legacy jam. */
static int tower_echo_blackout_pair(unsigned mhz_a, unsigned mhz_b, unsigned seconds, unsigned reset_ul,
				    unsigned span, unsigned step)
{
	const uint64_t t_end = sdr_cycles64() + (uint64_t)seconds * 240000000ULL;
	uint64_t t_tx_end = sdr_cycles64();
	const unsigned carriers[2] = { mhz_a, mhz_b };
	unsigned k = 0;
	unsigned swept[2] = { 0, 0 };   /* bursts played per carrier: drives that carrier's triangle */
	while ((int64_t)(t_end - sdr_cycles64()) > 0) {
		const unsigned ci = k++ & 1;
		const unsigned mhz = carriers[ci];
		/* Triangle offset for this burst: 0,+step,...,+span,-step,...,-span, then wrap. */
		int off = 0;
		if (span && step) {
			const unsigned m = span / step;
			const unsigned idx = swept[ci] % (2U * m + 1U);
			off = idx <= m ? (int)idx * (int)step : -((int)(idx - m) * (int)step);
		}
		swept[ci]++;
		const unsigned f = (unsigned)((int)mhz + off);
		(void)esp_sdr_set_freq(f);
		uint64_t at = t_tx_end + sdr_us_to_cycles(300);
		const uint64_t soonest = sdr_cycles64() + sdr_us_to_cycles(100);
		if (at < soonest) at = soonest;
		struct esp_sdr_rx_burst b = {0};
		const int rc = esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, 15360, &b, at, 8000, NULL);
		if (rc != 0 || !b.words || b.count < 512) { t_tx_end = sdr_cycles64(); continue; }
		if (esp_sdr_tx_loop_begin_on(ESP_SDR_RATE_40MSPS, f) != 0) break;
		esp_sdr_tx_cpu_own();
		size_t counts[3];
		for (int i = 0; i < 3; i++) {
			size_t nw = 0;
			uint32_t *dst = esp_sdr_tx_loop_buf(i, &nw);
			size_t n = b.count < nw ? b.count : nw;
			if (n > ESP_SDR_SAMPLES_MAX) n = ESP_SDR_SAMPLES_MAX;
			for (size_t j = 0; j < n; j++) {
				const uint32_t w = b.words[j];   /* RX word (Q 9:0, I 19:10) -> TX word (I 9:0, Q 19:10) */
				dst[j] = ((w >> 10) & 0x3ffU) | ((w & 0x3ffU) << 10);
			}
			counts[i] = n;
		}
		const uint64_t fire = sdr_cycles64() + sdr_us_to_cycles(500);
		(void)esp_sdr_tx_fire_frame(counts, (uint32_t)fire);
		esp_sdr_tx_loop_end();
		const size_t total = counts[0] + counts[1] + counts[2];
		t_tx_end = fire + (uint64_t)total * 6ULL;
	}
	(void)esp_sdr_set_freq(reset_ul);   /* back to the uplink for the beacon phase */
	return 0;
}

/* ---- NR downlink playback: become the cell the target loves (the camp test's transmitter) ----
 * The Mac generator emits one radio period at 40 MSPS (20 ms = 800000 samples) as TX-packed u32 words
 * (I 9:0, Q 19:10). Its real center is 2510.55 MHz; our LO tunes integer MHz, so the blob's baseband carries
 * a +550 kHz shift -- scratch/nr_dl_gen.py's nr_cell42.u32 ships exactly that for LO 2510, words stored verbatim.
 * The blob lives in PSRAM (fallback: the DAC banks themselves), and playback runs it as a CAMP STREAM: the
 * fire_stream engine plays the banks back to back forever (seams of 84 cycles = 0.06% air), bank pattern
 * repeating [blob slot0 part A][part B][jam noise]. Round 13-14 lesson: 1.23 ms bursts every 20 ms never
 * disturbed the macro -- an idle UE re-evaluates its own carrier only when the serving cell fails S-criterion,
 * so nothing was ever measured (every RSRP log line byte-identical for 104 s). The stream instead holds the
 * serving carrier at ESP32-close noise for the whole window: the macro's SSB SINR collapses (we sit tens of
 * dB over it), the UE declares the macro unsuitable, runs its own selection scan -- and finds PCI 954 / TAC
 * 11468 / PLMN 310-260 sitting -40 dBm right there. Knock and clone in one waveform, over the air only.
 * The blob only needs the campable chain (slot 0 = first 20000 samples): banks 0-1 hold it, bank 2 is jam. */
#define NR_DL_MHZ   2510U          /* 2511 is the sibling choice; the blob's shift must match the LO used */
#define NR_PLAY_S   30U
#define NR_BLOB_MAX 800000U        /* one 20 ms period at 40 MSPS, 3.2 MB of words */
/* No blob RAM at all without PSRAM: the window lives IN the DAC banks. They are three fixed contiguous
 * 64 KB banks (radio_guard.ld keeps .bss out of them), 16380 usable words each. The camp stream needs only
 * the campable chain: slot 0 (SSB+CORESET0+PDCCH+SIB1 PDSCH) = 20000 samples, fits in two banks; bank 2 is
 * reserved for the jam-noise knock. So the upload caps at two banks -- half the bytes, half the upload. */
#define NR_BANKS_ADDR 0x3fcb0000U
#define NR_BANK_CAP   (2U * 16380U)
static uint32_t *g_nr_blob;
static uint32_t g_nr_cap, g_nr_len;

static uint32_t crc32_le(const uint8_t *p, uint32_t n)   /* the standard reflected CRC-32 (zlib's value) */
{
	uint32_t crc = 0xFFFFFFFFU;
	while (n--) {
		crc ^= *p++;
		for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320U & -(int)(crc & 1U));
	}
	return ~crc;
}

/* Read the blob over the console: hex words (8 digits each, whitespace between anywhere), terminated by '.'
 * followed by 8 hex digits of its CRC-32. Allocates the buffer first, before esp_sdr_init() fragments the
 * heap. 0 when g_nr_blob holds a verified g_nr_len-sample waveform. */
static int tower_nr_upload(void)
{
	if (!g_nr_blob) {
		int psram_blob;
		g_nr_cap = NR_BLOB_MAX;
		g_nr_blob = heap_caps_malloc((size_t)g_nr_cap * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
		psram_blob = g_nr_blob != NULL;
		if (!g_nr_blob) {
			g_nr_cap = NR_BLOB_MAX / 4U;   /* one SSB window: 5 ms + margin */
			g_nr_blob = heap_caps_malloc((size_t)g_nr_cap * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
			psram_blob = g_nr_blob != NULL;
			/* In-RAM window = the DAC banks themselves (esp_sdr_init ran before this call). */
			g_nr_blob = (uint32_t *)NR_BANKS_ADDR;
			g_nr_cap = NR_BANK_CAP;
		}
		if (!g_nr_blob) {
			sdr_console_printf("nr: NO blob buffer: heap_int_free=%u largest=%u\n",
					   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
					   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
			return -ENOMEM;
		}
		sdr_console_printf("nr: blob buffer %u samples of %s RAM (psram_free=%u)\n", (unsigned)g_nr_cap,
				   psram_blob ? "PSRAM" : "internal",
				   (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
	}
	sdr_console_printf("nr: upload: up to %u words as hex, 8 digits per word; end with . then the crc32 hex.\n", (unsigned)g_nr_cap);
	uint32_t nwords = 0, cur = 0;
	int nib = 0, over = 0;
	for (int idle = 0;;) {
		const int c = sdr_console_getc();
		if (c < 0) { vTaskDelay(pdMS_TO_TICKS(10)); if (++idle > 3000) return -ETIMEDOUT; continue; }
		idle = 0;
		int v;
		if (c >= '0' && c <= '9') v = c - '0';
		else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
		else if (c == '.') break;
		else continue;
		cur = (cur << 4) | (uint32_t)v;
		if (++nib == 8) {
			nib = 0;
			if (nwords < g_nr_cap) g_nr_blob[nwords] = cur; else over = 1;
			cur = 0;
			if (++nwords % 100000U == 0) { sdr_console_printf("nr: got %u words\r\n", (unsigned)nwords); sdr_console_sync(); }
		}
	}
	uint32_t want = 0;
	for (int got = 0; got < 8;) {
		const int c = sdr_console_getc();
		if (c < 0) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
		int v;
		if (c >= '0' && c <= '9') v = c - '0';
		else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
		else continue;
		want = (want << 4) | (uint32_t)v;
		got++;
	}
	const uint32_t crc_n = nwords <= g_nr_cap ? nwords : g_nr_cap;
	const uint32_t have = crc32_le((const uint8_t *)g_nr_blob, crc_n * 4U);
	g_nr_len = (over || nwords == 0 || have != want) ? 0 : nwords;
	sdr_console_printf("nr: %u words, crc %08x %s\n", (unsigned)nwords, (unsigned)have,
			   g_nr_len ? "OK" : over ? "OVER CAP or MISMATCH: send fewer" : ": MISMATCH, re-send");
	sdr_console_sync();
	return g_nr_len ? 0 : -EIO;
}

/* ---- RX band probe: is the front end deaf at the NR bands, or only the phone ignoring us? ----
 * Rounds 12-16 are clean on the air (valid continuous stream, the carrier the phone is ON, ladder
 * rung 17, a PCI the network never listed) and the Pixel reacted to none of it. Before cutting the
 * waveform apart, measure the channel: receive wide at each band and print the energy the antenna
 * actually couples there. RX and TX share this antenna, so a band that is quiet to the receiver is
 * equally quiet going out -- the cheap decisive check between "our RF never gets there" and
 * "an idle UE structurally ignores unlisted same-carrier cells no matter the power." */
static void tower_rx_probe(int rxgain)
{
	if (esp_sdr_init() != 0) {
		sdr_console_printf("probe: esp_sdr_init failed\n");
		sdr_console_sync();
		return;
	}
	esp_sdr_rx_set_lpf(ESP_SDR_RX_LPF_AUTO);
	if (esp_sdr_rx_set_gain(rxgain) != 0) esp_sdr_rx_set_gain(ESP_SDR_RX_GAIN_AUTO);
	static const struct { unsigned mhz; const char *what; } probe[] = {
		{ 20U, "noise floor" },      /* far below any band: internal noise reference */
		{ 625U, "n71 DL" }, { 700U, "b12 DL" }, { 850U, "b5/26 DL" }, { 900U, "b17/13 DL" },
		{ 1740U, "b66 DL" }, { 1842U, "b66 DL" }, { 1930U, "b2 DL" }, { 2100U, "b1 DL?" },
		{ 2450U, "b7 DL" }, { 2510U, "n41 502110" }, { 2600U, "n41 520110" },
	};
	for (unsigned i = 0; i < sizeof(probe) / sizeof(probe[0]); i++) {
		const int tune = esp_sdr_set_freq(probe[i].mhz);
		struct esp_sdr_rx_burst b;
		const int rc = esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, 8192, &b, 0, 100000, NULL);
		unsigned long long sum = 0;
		int peak = 0;
		if (rc == 0) {
			for (size_t k = 0; k < b.count; k++) {
				const int ii = esp_sdr_rx_i(b.words[k]), qq = esp_sdr_rx_q(b.words[k]);
				sum += (unsigned long long)(ii * ii + qq * qq);
				const int a = ii < 0 ? -ii : ii, q2 = qq < 0 ? -qq : qq;
				if (a > peak) peak = a;
				if (q2 > peak) peak = q2;
			}
		}
		sdr_console_printf("probe %4u %-13s tune %d cap %d n %u pwr %llu peak %d%s\n", probe[i].mhz, probe[i].what,
				   tune, rc, rc == 0 ? (unsigned)b.count : 0u, rc == 0 ? sum / (b.count ? b.count : 1) : 0ULL, peak,
				   rc != 0 ? " CAP-FAIL" : "");
		sdr_console_sync();
		vTaskDelay(pdMS_TO_TICKS(20));
	}
}

/* ---- sub-GHz RSSI probe on the board's LoRa transceiver ('s') ----
 * The esp_sdr front end proved deaf-ish below ~1.7 GHz on the band probe; the LoRa chip (believed
 * SX1262, 150-960 MHz, wired to the S3 over SPI, see sx1262.c and scratch/sx1262-notes.md) is the
 * dedicated sub-GHz arm for watching n71 (T-Mobile's DL anchor 631.35 MHz, PCI 703) and, later,
 * narrow noise jam there. RX RSSI only: no TX yet, nothing to fall on the air. The chip is polled
 * (GetRssiInst), so DIO1 is never needed; pins assume the V3 map, printed with every line set. */
static void tower_sx1262_probe(void)
{
	unsigned status = 0, version = 0;
	const int chip = sx1262_begin(&status, &version);
	sdr_console_printf("sx1262 probe: pins SCK 9 MOSI 10 MISO 11 CS 8 RST 12 BUSY 13 (DIO1 14 unused), Vext 36 active low, TCXO=DIO3 1.8V, rf-switch=DIO2\n");
	sdr_console_printf("sx1262 identity: status %02X version %02X -> %s\n", status, version,
			   chip == SX1262_CHIP_SX126X ? "SX126x alive"
			   : chip == SX1262_CHIP_SX127X ? "looks like SX127x (version reg = 0x12): RSSI sweep skipped"
			   : chip < 0 ? "SPI/GPIO init failed" : "no reply: wrong chip or unpowered");
	sdr_console_sync();
	if (chip != SX1262_CHIP_SX126X) return;
	static const struct { unsigned khz; const char *what; } sweep[] = {
		{ 150000, "low sanity" },     { 617000, "b71/n71 low" },
		{ 631350, "n71 DL 703" },     { 698000, "b12/13/71 edge" },
		{ 700000, "b12 DL" },         { 728000, "b13 DL" },
		{ 791000, "b26/n71 DL" },     { 814000, "b26 DL" },
		{ 881000, "b5 DL" },          { 915000, "915 ISM mid" },
	};
	for (unsigned i = 0; i < sizeof(sweep) / sizeof(sweep[0]); i++) {
		unsigned st = 0;
		int rssi10 = 0;
		const int rc = sx1262_rssi_khz(sweep[i].khz, &st, &rssi10);
		if (rc != 0) {
			sdr_console_printf("sx1262 %3u.%02u %-14s FAIL %d\n", sweep[i].khz / 1000u,
					   (sweep[i].khz % 1000u) / 10u, sweep[i].what, rc);
		} else {
			const int a = rssi10 < 0 ? -rssi10 : rssi10;
			sdr_console_printf("sx1262 %3u.%02u %-14s status %02X rssi -%d.%d dBm\n", sweep[i].khz / 1000u,
					   (sweep[i].khz % 1000u) / 10u, sweep[i].what, st, a / 10, a % 10);
		}
		sdr_console_sync();
		vTaskDelay(pdMS_TO_TICKS(20));
	}
}

/* ---- 'z': the LoRa chip over ITS whole wanted range, 1 MHz steps ----
 * 's' answers "what's on these ten spots"; 'z' answers "what does this chip actually
 * see", 90-1000 MHz, no band fence: the datasheet's 150-960 is a spec, the register
 * write is the experiment. ~100 ms per point (CalibrateImage+SetRF+RX 6 ms+read),
 * so ~910 points in a couple of minutes. Print every row: flat floors are a result. */
static void tower_sx1262_sweep(unsigned stop_khz, unsigned step_khz)
{
	unsigned status = 0, version = 0;
	const int chip = sx1262_begin(&status, &version);
	sdr_console_printf("sx1262 sweep: 90-%u MHz step %u kHz (identity %d)\n", stop_khz / 1000u, step_khz, chip);
	sdr_console_sync();
	if (chip != SX1262_CHIP_SX126X) return;
	unsigned fail = 0;
	int floor10 = 0, ceil10 = 0;
	unsigned floor_khz = 0, ceil_khz = 0;
	/* 90 MHz up: the datasheet's 150-960 is a spec sheet fence, not a register one.
	 * FRF is a plain 25-bit write; past ~1 GHz the front end is expected to fold and
	 * alias, and that IS the experiment (Cassidy: this may be our TX-to-RX path). */
	for (unsigned khz = 90000U; khz <= stop_khz; khz += step_khz) {
		unsigned st = 0;
		int rssi10 = 0;
		if (sx1262_rssi_khz(khz, &st, &rssi10) != 0) {
			fail++;
			continue;
		}
		sdr_console_printf("sx1262 sw %4u.%03u status %02X rssi -%d.%d dBm\n", khz / 1000u,
				   khz % 1000u, st, (rssi10 < 0 ? -rssi10 : rssi10) / 10,
				   (rssi10 < 0 ? -rssi10 : rssi10) % 10);
		if (!fail && floor_khz == 0) { floor10 = rssi10; floor_khz = khz; ceil10 = rssi10; ceil_khz = khz; }
		else if (rssi10 > ceil10) { ceil10 = rssi10; ceil_khz = khz; }
		else if (rssi10 < floor10) { floor10 = rssi10; floor_khz = khz; }
		sdr_console_sync();
		if ((khz % 100000U) == 0U) vTaskDelay(pdMS_TO_TICKS(20));   /* breathe once per 100 rows */
	}
	sdr_console_printf("sx1262 sweep done: %u fails; floor -%d.%d @ %u.%03u, ceil -%d.%d @ %u.%03u dBm\n",
			   fail, (floor10 < 0 ? -floor10 : floor10) / 10, (floor10 < 0 ? -floor10 : floor10) % 10,
			   floor_khz / 1000u, floor_khz % 1000u,
			   (ceil10 < 0 ? -ceil10 : ceil10) / 10, (ceil10 < 0 ? -ceil10 : ceil10) % 10,
			   ceil_khz / 1000u, ceil_khz % 1000u);
	sdr_console_sync();
}

/* ---- sub-GHz TX carrier-wave smoke test ('y') - now a LATCH, not a 10 s blast ----
 * The transmit arm of the LoRa chip, opposite of 's': an unmodulated 631.35 MHz carrier
 * at +17 dBm (sx1262_tx_cw: SetPaConfig/SetTxParams per the vendor SX1262 defaults, SetTx
 * timeout 0 so the chip holds TX). v1 auto-stopped after 10 s so "s still works" - but the
 * chip cannot RSSI-sweep itself meaningfully (every GetRssi row retunes and cancels TX), so
 * self-proof was structurally impossible. Latched CW instead: first 'y' turns it on and
 * HOLDS (console re-arms underneath), second 'y' stops it. Proof comes from the OTHER radio:
 * run 'v' (esp_sdr) mid-latch and 630/640 should jump off the sub-G floor. Any SX1262 RX
 * retune ('s','z') also drops the carrier as a side effect - that is the chip's own rule,
 * not ours. 'y' not 'x': 'x' is the crystal key. */
static bool g_cw_on;
static unsigned g_cw_khz = 631350U;   /* defaults; 'y[,<khz>[,<dbm>]]' overrides for the ON latch */
static int g_cw_dbm = 22;
static void tower_sx1262_cw(unsigned khz, int dbm)
{
	if (g_cw_on) {
		const int rc2 = sx1262_tx_stop();
		g_cw_on = false;
		sdr_console_printf("sx1262 cw %u.%02u OFF t %lld ms rc %d (latch cleared)\n",
				   g_cw_khz / 1000u, g_cw_khz % 1000u, (long long)(esp_timer_get_time() / 1000), rc2);
		sdr_console_sync();
		return;
	}
	g_cw_khz = khz;
	g_cw_dbm = dbm;
	unsigned status = 0, version = 0;
	const int chip = sx1262_begin(&status, &version);
	sdr_console_printf("sx1262 cw: identity: status %02X version %02X -> %s\n", status, version,
			   chip == SX1262_CHIP_SX126X ? "SX126x alive"
			   : chip == SX1262_CHIP_SX127X ? "looks like SX127x: CW skipped"
			   : chip < 0 ? "SPI/GPIO init failed" : "no reply: wrong chip or unpowered");
	sdr_console_sync();
	if (chip != SX1262_CHIP_SX126X) return;
	const int rc = sx1262_tx_cw(khz, dbm);
	if (rc == 0) g_cw_on = true;
	sdr_console_printf("sx1262 cw %u.%02u ON t %lld ms rc %d (%u.%02u MHz %+d dBm LATCHED - "
			   "'v' hears it on esp_sdr; second 'y' stops it)\n",
			   khz / 1000u, khz % 1000u, (long long)(esp_timer_get_time() / 1000), rc,
			   khz / 1000u, khz % 1000u, dbm);
	sdr_console_sync();
}

static uint32_t g_nr_slots_max;   /* the camp stream stops at this slot index */

/* Slot k plays bank k % 3 as loaded. No bank is refilled mid-stream (there is no RAM to refill from):
 * banks 0-1 carry the slot-0 window, bank 2 the jam. Stop by COUNTING slots, not by a wall-clock
 * deadline: CCOUNT32 wraps every 17.9 s at 240 MHz, so the jam's absolute-deadline trick reads as
 * already-past for a 30 s window (round 15b: "1 slots played" then silent). */
static enum esp_sdr_tx_slot nr_stream_slot(void *user, uint32_t k, uint32_t deadline)
{
	(void)user; (void)deadline;
	return k >= g_nr_slots_max ? ESP_SDR_TX_SLOT_STOP : ESP_SDR_TX_SLOT_PLAY;
}

/* Camp stream: continuous TX for `seconds` -- slot-0 burst, slot-0 tail, jam noise, repeating at ~2.46 ms.
 * The jam is what an idle UE has to react to (serving S-criterion fails, own-carrier scan starts); the
 * burst is what its scan finds, at full gain -- the LTE beacon path runs the ladder at 17 and moved the
 * PCell with it (round 9); rounds 12-14 ran the NR path at the DEFAULT rung 0, ~200 dB units down the
 * vendor ladder. That is the leading reason the NR cell never registered an event: it was whispering. */
static int tower_nr_play(unsigned mhz, unsigned seconds, int txgain)
{
	if (!g_nr_blob || g_nr_len < 1024U) return -EINVAL;
	if (g_tx_cal) {   /* vendor test-tone bring-up of the TX chain/PA before our replay (key 'e') */
		const int cal = esp_sdr_tx_cal_bringup(mhz, 20000);
		sdr_console_printf("nr: tone-cal rc %d\n", cal);
		sdr_console_sync();
	}
	const int rcg = esp_sdr_tx_set_gain(txgain);
	int rc = esp_sdr_set_freq(mhz);
	if (rc != 0) return rc;
	if (esp_sdr_tx_loop_begin_on(ESP_SDR_RATE_40MSPS, mhz) != 0) return -EIO;
	size_t counts[3];
	uint32_t *bank[3];
	for (int k = 0; k < 3; k++) {
		bank[k] = esp_sdr_tx_loop_buf(k, &counts[k]);
		if (counts[k] > ESP_SDR_SAMPLES_MAX) counts[k] = ESP_SDR_SAMPLES_MAX;
	}
	if (!bank[0] || !bank[1] || !bank[2]) {
		esp_sdr_tx_loop_end();
		return -ENOMEM;
	}
	esp_sdr_tx_cpu_own();
	for (int k = 0; k < 2; k++) {
		const uint32_t off = (uint32_t)k * ESP_SDR_SAMPLES_MAX;
		const uint32_t avail = g_nr_len > off ? g_nr_len - off : 0;
		const uint32_t take = avail < (uint32_t)counts[k] ? avail : (uint32_t)counts[k];
		/* memmove, not memcpy: in the bank-direct window the banks hold the blob contiguously and
		 * bank n's physical base sits 4 words past its logical start -- the regions overlap. */
		if (take && g_nr_blob + off != bank[k]) memmove(bank[k], g_nr_blob + off, take * 4);
		if (take < (uint32_t)counts[k]) memset(bank[k] + take, 0, ((uint32_t)counts[k] - take) * 4);
	}
	if (!g_jam_rand) g_jam_rand = (uint32_t)esp_timer_get_time() | 1U;
	jam_fill(bank[2], counts[2]);   /* the knock, full-scale random I/Q on the serving carrier */
	/* one stream slot = a full bank of samples + the arm seam; ~2440 slots per second at 40 MS/s */
	g_nr_slots_max = (uint32_t)((uint64_t)seconds * 240000000ULL / (ESP_SDR_SAMPLES_MAX * 6ULL + ESP_SDR_SEAM_CYCLES));
	const uint32_t t = (uint32_t)(sdr_cycles64() + sdr_us_to_cycles(5000));
	struct esp_sdr_tx_stream_stats st;
	rc = esp_sdr_tx_fire_stream(counts, t, nr_stream_slot, NULL, &st);
	sdr_console_printf("nr: %u MHz camp stream done (%d): %u slots played, %u skipped, %u late, gain rc %d\n",
			   mhz, rc, (unsigned)st.played, (unsigned)st.skipped, (unsigned)st.late, rcg);
	sdr_console_sync();
	esp_sdr_tx_loop_end();
	return rc;
}

/* TX selftest ('t'): does our TX even exist at n41? Round 17 proved the receiver hears 2510/2600
 * fine, but the FEM's TX path (PA + its own filtering) is a separate arm never yet validated at
 * 2.6 GHz -- and round 18's 60 %-duty full-scale jam ON THE SERVING CARRIER left the Pixel's
 * ssRsrp unmoved by a single dB (-91 through every poll), while the LTE rounds at PCS moved the
 * PCell outright. The driver schedules RX at an absolute CPU cycle, so we can capture WHILE the
 * stream fires: near-field from our own feed should blow the ambient reading away (PCS reference:
 * TX proven there). Same units as the band probe; compare rows to each other, not to dBm. */
/* v2: the helper task must do the RX, not the TX -- v1 fired the stream from a helper and it played
 * ZERO slots (st stayed zero: the fire hit the DAC-ownership guard held by the task that called
 * esp_sdr_tx_cpu_own). So the owner (tower) task fires the stream; the helper only waits on an
 * absolute cycle and captures ~40 ms inside the stream. */
static struct {
	volatile uint32_t done; int rc; unsigned long long pwr; int peak; uint32_t at;
} g_rxjob;

static unsigned long long burst_power(const struct esp_sdr_rx_burst *b, int *peak);
static unsigned long long tower_tx_leak(unsigned mhz, int txgain, unsigned long long *on_pwr, int *on_pk, int *on_rc,
					int *txrc, int *tune, int *gainrc, int *off_pk);

static void tower_rx_job_task(void *arg)
{
	(void)arg;
	struct esp_sdr_rx_burst b;
	g_rxjob.rc = esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, 8192, &b, g_rxjob.at, 900000, NULL);
	g_rxjob.pwr = g_rxjob.rc == 0 ? burst_power(&b, &g_rxjob.peak) : 0ULL;
	g_rxjob.done = 0xC0FFEEU;
	vTaskDelete(NULL);
}

static unsigned long long burst_power(const struct esp_sdr_rx_burst *b, int *peak)
{
	unsigned long long sum = 0;
	*peak = 0;
	for (size_t k = 0; k < b->count; k++) {
		const int ii = esp_sdr_rx_i(b->words[k]), qq = esp_sdr_rx_q(b->words[k]);
		sum += (unsigned long long)(ii * ii + qq * qq);
		const int a = ii < 0 ? -ii : ii, q2 = qq < 0 ? -qq : qq;
		if (a > *peak) *peak = a;
		if (q2 > *peak) *peak = q2;
	}
	return b->count ? sum / b->count : 0ULL;
}

static void tower_tx_selftest(int rxgain, int txgain)
{
	if (esp_sdr_init() != 0) {
		sdr_console_printf("selftest: esp_sdr_init failed\n");
		sdr_console_sync();
		return;
	}
	esp_sdr_rx_set_lpf(ESP_SDR_RX_LPF_AUTO);
	if (esp_sdr_rx_set_gain(rxgain) != 0) esp_sdr_rx_set_gain(ESP_SDR_RX_GAIN_AUTO);
	static const struct { unsigned mhz; const char *what; } tst[] = {
		{ 1930U, "PCS ref TX-proven" }, { 2510U, "n41 502110" }, { 2600U, "n41 520110" },
	};
	for (unsigned i = 0; i < sizeof(tst) / sizeof(tst[0]); i++) {
		int on_rc = -1, on_pk = 0, txrc = -EIO, tune = -1, rcg = -1;
		unsigned long long on_pwr = 0ULL;
		int off_pk = 0;
		const unsigned long long off_pwr = tower_tx_leak(tst[i].mhz, txgain, &on_pwr, &on_pk, &on_rc, &txrc, &tune, &rcg, &off_pk);
		sdr_console_printf("selftest %4u %-18s ambient pwr %llu peak %d | DURING TX cap %d pwr %llu peak %d | txslots %d gain %d tune %d\n",
				   tst[i].mhz, tst[i].what, off_pwr, off_pk, on_rc, on_pwr, on_pk, txrc, rcg, tune);
		sdr_console_sync();
		vTaskDelay(pdMS_TO_TICKS(50));
	}
}

/* One band: capture ambient, fire ~1 s of full-scale noise jam, capture mid-stream. Returns ambient
 * power; fills the on-TX results. -ERANGE tunes too: the VCO-window bit is hardware truth, not a
 * reason to stay silent -- whether an out-of-window tune puts energy out is what these rows are for. */
static unsigned long long tower_tx_leak(unsigned mhz, int txgain, unsigned long long *on_pwr, int *on_pk, int *on_rc,
					int *txrc, int *tune, int *gainrc, int *off_pk)
{
	int pk = 0;
	struct esp_sdr_rx_burst rb;
	const int rr = esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, 8192, &rb, 0, 100000, NULL);
	const unsigned long long off_pwr = rr == 0 ? burst_power(&rb, &pk) : 0ULL;
	*off_pk = pk;
	*on_rc = -1; *on_pk = 0; *on_pwr = 0ULL; *txrc = -EIO;

	if (g_tx_cal) {   /* same vendor bring-up before the TX half; ambient was measured without it */
		const int cal = esp_sdr_tx_cal_bringup(mhz, 20000);
		sdr_console_printf("tx-leak %u: tone-cal rc %d\n", mhz, cal);
		sdr_console_sync();
	}
	*gainrc = esp_sdr_tx_set_gain(txgain);
	*tune = esp_sdr_set_freq(mhz);
	if ((*tune == 0 || *tune == -ERANGE) && esp_sdr_tx_loop_begin_on(ESP_SDR_RATE_40MSPS, mhz) == 0) {
		size_t counts[3];
		uint32_t *bank[3];
		for (int k = 0; k < 3; k++) {
			bank[k] = esp_sdr_tx_loop_buf(k, &counts[k]);
			if (counts[k] > ESP_SDR_SAMPLES_MAX) counts[k] = ESP_SDR_SAMPLES_MAX;
		}
		if (bank[0] && bank[1] && bank[2]) {
			esp_sdr_tx_cpu_own();
			for (int k = 0; k < 3; k++) jam_fill(bank[k], counts[k]);   /* full-scale noise everywhere */
			g_nr_slots_max = (uint32_t)(240000000ULL / (ESP_SDR_SAMPLES_MAX * 6ULL + ESP_SDR_SEAM_CYCLES)); /* ~1 s */
			const uint32_t start = (uint32_t)(sdr_cycles64() + sdr_us_to_cycles(20000));
			g_rxjob.done = 0;
			g_rxjob.at = start + 2400000U;   /* ~10 ms inside the stream */
			xTaskCreate(tower_rx_job_task, "rxjob", 4096, NULL, 10, NULL);
			struct esp_sdr_tx_stream_stats st;
			(void)esp_sdr_tx_fire_stream(counts, start, nr_stream_slot, NULL, &st);
			esp_sdr_tx_loop_end();
			while (g_rxjob.done != 0xC0FFEEU) vTaskDelay(pdMS_TO_TICKS(50));
			*on_rc = g_rxjob.rc;
			*on_pwr = g_rxjob.pwr;
			*on_pk = g_rxjob.peak;
			*txrc = (int)st.played;
		} else {
			esp_sdr_tx_loop_end();
		}
	}
	return off_pwr;
}

/* 'u': where does our TX die, if anywhere? espiq's docs limit classic-ESP32 TX to the 2412-2472
 * "PLL limits" and zsdr bench-verifies C6 TX only to 2500 while our map is closer to C6 -- but the
 * same zsdr bench-verifies S3 on-air TX 1817-2793 with OUR front-end sequence. If our curve runs
 * smooth through 2600, the phone's indifference at n41 is modem logic (B), not the band path (C);
 * a cliff near 2500 means the PA/switch arm needs espiq's tone-calibration bring-up. One sweep
 * ends the argument. */
static void tower_tx_sweep(int rxgain, int txgain)
{
	if (esp_sdr_init() != 0) {
		sdr_console_printf("sweep: esp_sdr_init failed\n");
		sdr_console_sync();
		return;
	}
	esp_sdr_rx_set_lpf(ESP_SDR_RX_LPF_AUTO);
	if (esp_sdr_rx_set_gain(rxgain) != 0) esp_sdr_rx_set_gain(ESP_SDR_RX_GAIN_AUTO);
	for (unsigned mhz = 1850U; mhz <= 2800U; mhz += 50U) {
		int on_rc = -1, on_pk = 0, txrc = -EIO, tune = -1, rcg = -1, off_pk = 0;
		unsigned long long on_pwr = 0ULL;
		const unsigned long long off_pwr = tower_tx_leak(mhz, txgain, &on_pwr, &on_pk, &on_rc, &txrc, &tune, &rcg, &off_pk);
		sdr_console_printf("sweep %4u amb %llu/%d | TX pwr %llu peak %d cap %d | slots %d gain %d tune %d\n",
				   mhz, off_pwr, off_pk, on_pwr, on_pk, on_rc, txrc, rcg, tune);
		sdr_console_sync();
		vTaskDelay(pdMS_TO_TICKS(30));
	}
}

/* 'v': hunt for OTHER phones nearby, receive-only. A phone transmits in scheduled bursts (TDMA /
 * SR cycles: energy present in some tens-of-ms windows, absent in others) while a real base station
 * transmits continuously, so at each frequency take 4 back-to-back 8192-sample captures ~50 ms
 * apart and print all four powers/peaks plus the spread across them: bursty variance = candidate
 * phone, flat = background. Same raw units as the 'u' sweep; the four windows are what separates a
 * burst from the noise, never the absolute level. No TX anywhere here -- RX calls only, so the
 * esp_sdr_tx_cpu_own model is untouched. Tune acceptance follows tower_tx_leak: a -ERANGE tune is
 * hardware truth about the VCO window, keep scanning; the rc rides on the line as-is. */
static void tower_rf_scan(int rxgain)
{
	if (esp_sdr_init() != 0) {
		sdr_console_printf("scan: esp_sdr_init failed\n");
		sdr_console_sync();
		return;
	}
	esp_sdr_rx_set_lpf(ESP_SDR_RX_LPF_AUTO);
	if (esp_sdr_rx_set_gain(rxgain) != 0) esp_sdr_rx_set_gain(ESP_SDR_RX_GAIN_AUTO);
	static const struct { unsigned from, to, step; const char *what; } bands[] = {
		/* 90-6000 MHz at 10 MHz steps, no gaps: Cassidy's grid, period. The tune-status
		 * flag is informational only (see esp_sdr_set_freq: every request hits hardware). */
		{ 90U, 1000U, 10U, "sub-G full" },
		{ 1010U, 1840U, 10U, "mid gap" },
		{ 1850U, 2700U, 10U, "n2+B2+n41" },
		{ 2710U, 6000U, 10U, "above n41" },
		{ 2412U, 2467U, 5U, "WiFi context" },
	};
	for (unsigned b = 0; b < sizeof(bands) / sizeof(bands[0]); b++) {
		sdr_console_printf("scan: band %s %u-%u step %u\n", bands[b].what, bands[b].from, bands[b].to,
				   bands[b].step);
		sdr_console_sync();
		for (unsigned mhz = bands[b].from; mhz <= bands[b].to; mhz += bands[b].step) {
			const int tune = esp_sdr_set_freq(mhz);
			unsigned long long pwr[4] = { 0, 0, 0, 0 };
			int peak[4] = { 0, 0, 0, 0 };
			int crcap[4] = { 0, 0, 0, 0 };
			for (int c = 0; c < 4; c++) {
				struct esp_sdr_rx_burst rb;
				crcap[c] = esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, 8192, &rb, 0, 100000, NULL);
				if (crcap[c] == 0) pwr[c] = burst_power(&rb, &peak[c]);
				/* ~50 ms window-to-window: the phone-burst scale; at_cycle 0 = capture at once */
				if (c < 3) vTaskDelay(pdMS_TO_TICKS(50));
			}
			unsigned long long lo = pwr[0], hi = pwr[0];
			for (int c = 1; c < 4; c++) {
				if (pwr[c] < lo) lo = pwr[c];
				if (pwr[c] > hi) hi = pwr[c];
			}
			char note[32] = "";
			if (tune) snprintf(note, sizeof(note), " tune %d", tune);   /* rc as-is: -ERANGE is VCO truth, keep going */
			sdr_console_printf("scan %4u c0 %llu/%d c1 %llu/%d c2 %llu/%d c3 %llu/%d spread %llu%s%s\n",
					   mhz, pwr[0], peak[0], pwr[1], peak[1], pwr[2], peak[2], pwr[3], peak[3],
					   hi - lo, note,
					   (crcap[0] | crcap[1] | crcap[2] | crcap[3]) ? " cap-fail" : "");
			sdr_console_sync();
		}
	}
	(void)esp_sdr_set_freq(M4_UL_MHZ);   /* leave the LO where the LTE uplink expects it */
}

/* ---- 'b': BLE advertising scan on the S3's own Bluetooth LE ----
 * A ~20 s active GAP scan (ble_gap_disc: observer role, and SCAN_REQs so scan-response names come in)
 * on NimBLE, brought up at the 'b' press and torn down at the end of the scan. Coexistence with esp_sdr:
 * esp_sdr_init powers the radio's PHY up in Wi-Fi modem mode by hand (no Wi-Fi driver), and 'b' only
 * runs while the tower is idle (no TX/RX session holds the LO) -- NimBLE's own controller init comes up
 * the same PHY in BT mode, and nimble_port_deinit() gives the radio fully back afterwards, so the next
 * radio key sees exactly what it saw before. One press per scan; roles are observer-only in
 * sdkconfig.defaults, so there is no GATT server, no connections and the image stays small.
 * Line format: "ble <mac> rssi <dBm> name <name-or-len0>". Dedup per address: print the first sighting;
 * a repeat prints only when its RSSI moved by >= 6 dB. */
#define BLE_SCAN_SECONDS 20U
#define BLE_SCAN_SEEN_MAX 96U
#define BLE_SCAN_RSSI_STEP 6

static struct {
	uint8_t addr[6];   /* as received (ble_addr_t.val, LSB first): printed reversed */
	int8_t rssi;
} g_ble_seen[BLE_SCAN_SEEN_MAX];
static unsigned g_ble_found;
static volatile bool g_ble_stack_up;
static volatile bool g_ble_scan_over;

static void ble_scan_line(const ble_addr_t *a, int8_t rssi, const char *name)
{
	sdr_console_printf("ble %02x:%02x:%02x:%02x:%02x:%02x rssi %d name %s\n",
			   a->val[5], a->val[4], a->val[3], a->val[2], a->val[1], a->val[0], rssi, name);
	sdr_console_sync();
}

static int ble_gap_disc_event(struct ble_gap_event *ev, void *arg)
{
	char nb[31 + 1];
	(void)arg;
	if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
		g_ble_scan_over = true;
		return 0;
	}
	if (ev->type != BLE_GAP_EVENT_DISC) return 0;
	const struct ble_gap_disc_desc *d = &ev->disc;
	const char *name = "len0";
	struct ble_hs_adv_fields f;
	memset(&f, 0, sizeof(f));
	if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) == 0 && f.name_len) {
		const unsigned n = f.name_len < (unsigned)sizeof(nb) - 1U ? f.name_len : (unsigned)sizeof(nb) - 1U;
		memcpy(nb, f.name, n);
		nb[n] = 0;
		name = nb;
	}
	for (unsigned k = 0; k < g_ble_found; k++) {
		if (memcmp(g_ble_seen[k].addr, d->addr.val, 6) != 0) continue;
		const int delta = (int)d->rssi - (int)g_ble_seen[k].rssi;
		if (delta >= BLE_SCAN_RSSI_STEP || -delta >= BLE_SCAN_RSSI_STEP) {
			g_ble_seen[k].rssi = d->rssi;
			ble_scan_line(&d->addr, d->rssi, name);   /* a real RSSI move: refresh the line */
		}
		return 0;
	}
	if (g_ble_found < BLE_SCAN_SEEN_MAX) {
		memcpy(g_ble_seen[g_ble_found].addr, d->addr.val, 6);
		g_ble_seen[g_ble_found].rssi = d->rssi;
		g_ble_found++;
		ble_scan_line(&d->addr, d->rssi, name);   /* first sighting */
	}
	return 0;
}

static void ble_stack_sync(void) { g_ble_stack_up = true; }

static void ble_host_task(void *param)
{
	(void)param;
	nimble_port_run();   /* returns only once nimble_port_stop() has run */
	nimble_port_freertos_deinit();
}

static void tower_ble_scan(void)
{
	g_ble_found = 0;
	g_ble_stack_up = false;
	g_ble_scan_over = false;
	sdr_console_printf("ble: NimBLE up, scanning %u s (watching 2.4 GHz; the tower is idle)\n", BLE_SCAN_SECONDS);
	sdr_console_sync();
	if (nimble_port_init() != ESP_OK) {
		sdr_console_printf("ble: nimble_port_init failed: no BLE (heap_int_free=%u largest=%u)\n",
				   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
				   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
		sdr_console_sync();
		return;
	}
	ble_hs_cfg.sync_cb = ble_stack_sync;
	nimble_port_freertos_init(ble_host_task);
	for (unsigned t = 0; t < 40U && !g_ble_stack_up; t++) vTaskDelay(pdMS_TO_TICKS(50));
	if (g_ble_stack_up) {
		struct ble_gap_disc_params p;
		memset(&p, 0, sizeof(p));
		p.itvl = 160;     /* 0.625 ms units: a 100 ms window in a 100 ms interval: no gaps */
		p.window = 160;
		/* active (passive=0: SEND SCAN_REQs) and no controller dup-filter: the per-address RSSI rule
		 * needs to see repeats. duration ends the scan on its own: DISC_COMPLETE sets the flag. */
		const int rc = ble_gap_disc(BLE_ADDR_PUBLIC, (int32_t)BLE_SCAN_SECONDS * 1000, &p,
					    ble_gap_disc_event, NULL);
		if (rc != 0) {
			sdr_console_printf("ble: disc start failed %d\n", rc);
		} else {
			for (unsigned t = 0; t < (BLE_SCAN_SECONDS + 3U) * 4U && !g_ble_scan_over; t++)
				vTaskDelay(pdMS_TO_TICKS(250));
			if (!g_ble_scan_over) (void)ble_gap_disc_cancel();
		}
	} else {
		sdr_console_printf("ble: stack never synced with controller (heap_int_free=%u largest=%u)\n",
				   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
				   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
	}
	nimble_port_stop();
	nimble_port_deinit();   /* controller down: the radio is esp_sdr's again for the next key */
	sdr_console_printf("ble: scan over: %u advertisers seen (heap_int_free=%u min=%u)\n", g_ble_found,
			   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
			   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
	sdr_console_sync();
}

/* Console argument slot i of the current key, or its default: key[<ppb>][,<v1>,<v2>...] with a comma between the
 * radio parameters (slot 0 stays the ppb correction). Bare key = the macro defaults, byte-identical. */
#define ARG(i, d) ((supplied & (1U << (i))) ? argv[i] : (long)(d))

/* Parse 32 hex characters into 16 bytes. 0 or -1. */
static int hex16(const char *s, uint8_t out[16])
{
	for (int i = 0; i < 16; i++) {
		unsigned b;
		if (sscanf(s + 2 * i, "%2x", &b) != 1) return -1;
		out[i] = (uint8_t)b;
	}
	return 0;
}

static void tower_task(void *arg)
{
	(void)arg;
	/* Re-arming console: the task used to end EVERY action in vTaskDelete(NULL), so
	 * the console was one-key-per-boot (measured 2026-12-26: s,s,s = 1 run, 2 dead).
	 * The BLE branch's own comment says the radio returns to esp_sdr "for the next
	 * key": multi-key boots were always the intent, the suicide line broke it.
	 * 'r'/'j'/'n'/'m'/'d' streams run until they end; then the console lives again. */
wait_key:
	;
	int key = -1;
	for (unsigned idle = 0;; key = sdr_console_getc()) {
		if (key == 'e') {   /* toggle the opt-in vendor TX tone-cal (see g_tx_cal) */
			g_tx_cal = !g_tx_cal;
			sdr_console_printf("CellSite: tx tone-cal %s\n", g_tx_cal ? "ON" : "OFF");
			sdr_console_sync();
			idle = 0;
			continue;
		}
		if (key == 'x' || key == 'r' || key == 'j' || key == 'n' || key == 'm' || key == 'p' ||
		    key == 'd' || key == 't' || key == 'u' || key == 's' || key == 'z' || key == 'v' || key == 'b' || key == 'y')
			break;
		if (key >= 0) continue;
		if (idle++ == 0)   /* ONE banner per console arm: the every-5 s repeat fought the console drains */
			sdr_console_printf("CellSite: armed. Args after a key are comma-separated numbers. r[-<ppb>][,<dl>,<ul>,<txgain>,<m4gain>,<sec>] <IMSI> <K> <OPc>; j the same plus [,<jamA>,<jamB>,<openS>,<beaconS>,<cycles>,<spanMhz>,<stepMhz>]; crystal: x[<ppb>]; NR cell: n[,<mhz>,<sec>,<gain>] (2510) / m (2600) / d[,<a>,<b>,<sec>,<gain>]; sub-GHz LoRa RSSI sweep: s; sub-G CW: y[,<khz>,<dbm>] (631.35 +22); LoRa sweep: z[,<stop_khz>,<step_hz>]; rx probe: p[,<rxgain>]; tx selftest: t[,<rxgain>,<txgain>]; tx sweep: u[,<rxgain>,<txgain>]; rf scan: v[,<rxgain>]; tx tone-cal: e [%s]; BLE ad scan: b\n",
					   g_tx_cal ? "ON" : "OFF");
		vTaskDelay(pdMS_TO_TICKS(250));
	}
	int subs = 0;
	struct tower_sub sub;
	/* Arguments after the key: slot 0 is the crystal correction in ppb for this run ("r-5000": overrides the
	 * stored one, as before), slots 1.. are radio parameters, comma-separated ("r-5000,1960,1880,17,20,3600").
	 * A bare key, or anything non-numeric after it, leaves the defaults untouched and the character consumed
	 * exactly as before (card lines and blob uploads see what they saw). */
	int32_t ppb = 0;
	const int stored = board_xtal_load(&ppb) == 0;
	(void)nvs_flash_deinit();   /* its page cache: the M4 receive path needs the heap */
	long argv[16];
	unsigned supplied = 0;
	for (int t = 0; t < 16; t++) {
		char num[12];
		int n = 0, sep = -1;
		for (int c, idle = 0; n < (int)sizeof(num) - 1 && idle < 4;) {
			c = sdr_console_getc();
			if (c < 0) { vTaskDelay(pdMS_TO_TICKS(50)); idle++; continue; }
			if (c != '-' && (c < '0' || c > '9')) { sep = c; break; }
			num[n++] = (char)c;
		}
		num[n] = 0;
		if (!n) {
			/* empty slot 0 before a comma ("n,2600", "y,915000"): means keep the stored
			 * ppb correction, not "no args" - continue into the radio slots. */
			if (t == 0 && sep == ',') continue;
			break;
		}
		argv[t] = strtol(num, NULL, 10);
		supplied |= 1U << t;
		if (sep != ',') break;
	}
	if (supplied & 1U) ppb = (int32_t)argv[0];
	/* Test cards on the boot line after the ppb ("r<ppb> <IMSI> <K hex> <OPc hex>", then a second card the same
	 * way): piped in, never echoed or printed. RAM only, no NVS. Milenage AMF 0x8000, SQN starts at 32 (IND room;
	 * the AUTS resync corrects a stale value). */
	if (key == 'r' || key == 'j') {
		char line[200], imsi[20], kh[40], oh[40];
		int sl = 0, used = 0, bad = 0;
		for (int c, idle = 0; sl < (int)sizeof(line) - 1 && idle < 20;) {
			c = sdr_console_getc();
			if (c < 0) { vTaskDelay(pdMS_TO_TICKS(50)); idle++; continue; }
			if (c == '\r' || c == '\n') break;
			line[sl++] = (char)c;
		}
		line[sl] = 0;
		const char *p = line;
		for (; !bad && sscanf(p, "%19s %39s %39s%n", imsi, kh, oh, &used) == 3; p += used) {
			memset(&sub, 0, sizeof(sub));
			strncpy(sub.imsi, imsi, sizeof(sub.imsi) - 1);
			sub.amf[0] = 0x80;
			sub.sqn = 32;
			bad = strlen(imsi) > 15 || strlen(kh) != 32 || strlen(oh) != 32 || hex16(kh, sub.key) || hex16(oh, sub.opc) ?
				      -EINVAL : enb_m4_set_sub(&sub);
			subs++;
		}
		if (!bad && p[strspn(p, " ")]) bad = -EINVAL, subs++;   /* a rest that is no card */
		wipe(line, sizeof(line));
		wipe(imsi, sizeof(imsi));
		wipe(kh, sizeof(kh));
		wipe(oh, sizeof(oh));
		wipe(&sub, sizeof(sub));
		/* No card referee: enb_m4_set_sub was called anyway, its rc is printed, the console is not blocked
		 * and the tower transmits regardless -- a refused card just means no attach for it. */
		if (bad) {   /* the card's number and rc, never its content; set_sub never refuses now, only malformed stays */
			sdr_console_printf("CellSite: card %d rc %d -- transmitting anyway\n", subs, bad);
			sdr_console_sync();
		}
	}
	if (key == 'x') {
		const int ok = (supplied & 1U) && labs((long)ppb) <= ESP_SDR_FREQ_CORR_MAX_PPB && board_xtal_store(ppb) == 0;
		sdr_console_printf("CellSite: crystal %ld ppb %s\n", (long)ppb,
				   ok ? "stored" : (supplied & 1U) ? "NOT stored (bad value or NVS)" : stored ? "(stored)" : "(none stored)");
		sdr_console_sync();
		goto wait_key;
	}
	if (key == 'p') {   /* RX probe (see tower_rx_probe): measure what the antenna couples per band. */
		tower_rx_probe((int)ARG(1, 24));
		goto wait_key;
	}
	if (key == 's') {   /* sub-GHz RSSI sweep on the LoRa chip (see tower_sx1262_probe), RX only. */
		tower_sx1262_probe();
		goto wait_key;
	}
	if (key == 'z') {   /* LoRa chip sweep up from 90 MHz (see tower_sx1262_sweep): stop/step args. */
		tower_sx1262_sweep((unsigned)ARG(1, 6000000U), (unsigned)ARG(2, 1000U));
		goto wait_key;
	}
	if (key == 't') {   /* TX selftest (see tower_tx_selftest): hear our own blast mid-stream. */
		tower_tx_selftest((int)ARG(1, 24), (int)ARG(2, 17));
		goto wait_key;
	}
	if (key == 'u') {   /* TX-vs-frequency sweep: find where the band path dies, if anywhere. */
		tower_tx_sweep((int)ARG(1, 24), (int)ARG(2, 17));
		goto wait_key;
	}
	if (key == 'v') {   /* RF burst scan (see tower_rf_scan): hear nearby phones' uplink bursts. RX only, no TX. */
		tower_rf_scan((int)ARG(1, 24));
		goto wait_key;
	}
	if (key == 'b') {   /* BLE advertising scan (see tower_ble_scan): NimBLE GAP observer scan, ~20 s, then the
			       * stack is fully deinited: the idle radio belongs to esp_sdr again. */
		tower_ble_scan();
		goto wait_key;
	}
	if (key == 'y') {   /* sub-GHz CW latch on the LoRa chip (see tower_sx1262_cw): unmodulated carrier,
			       * khz/dbm/variant args (default 631350 / +22 / 0), second 'y' stops it. dbm is
			       * UNLIMITED: whatever byte the chip swallows, it owns. The esp_sdr radio is
			       * untouched: the SX1262 is a separate chip. */
		sx1262_tx_variant = (unsigned)ARG(3, 0);
		tower_sx1262_cw((unsigned)ARG(1, 631350U), (int)ARG(2, 22));
		goto wait_key;
	}
	if (key == 'n' || key == 'm' || key == 'd') {   /* the camp test's transmitter: an NR cell of our own, waveform coming
			       * from the Mac's blob -- no LTE stack, no card: the modem's own reselection is the
			       * instrument. The upload is minutes of hex over the console, and that is fine: it reruns
			       * per generated waveform, not per flash -- the firmware stops being the experiment.
			       * 'n' = carrier ARFCN 502110 (2510.55, LO 2510), 'm' = 520110 (2600.55, LO 2600): the
			       * blob carries the same +550 kHz shift for either, so the carrier choice is one byte
			       * -- and round 15c showed WHICH one is the instrument: stream the carrier the phone
			       * is camped on, or the blast is weather. */
		const unsigned nr_mhz = (unsigned)ARG(1, key == 'm' ? 2600U : NR_DL_MHZ);
		const unsigned play_s = (unsigned)ARG(2, NR_PLAY_S);
		const int nr_gain = (int)ARG(3, TOWER_GAIN);
		int rc = esp_sdr_init();   /* banks first: with no PSRAM the uploaded window lands in them */
		if (rc == 0 && ppb) rc = esp_sdr_set_freq_corr_ppb(ppb);
		if (rc == 0) rc = tower_nr_upload();
		/* 'd' = dual carrier: upload once, hammer 2510 then 2600. The minutes-long upload is a race
		 * against the phone's own wandering (round 16: we picked the carrier at upload time, and
		 * round 17 proved both n41 carriers couple fine -- so the null is WHICH carrier it sat on
		 * when the blast started). The blob is the same waveform at either LO (+550 kHz shift
		 * covers both ARFCNs), so banks stay loaded and only the LO moves between legs. */
		if (rc == 0 && key == 'd') {   /* 'd' args: <a-mhz>,<b-mhz>,<sec>,<gain> */
			const unsigned ds = (unsigned)ARG(3, 15U);
			const int dg = (int)ARG(4, TOWER_GAIN);
			rc = tower_nr_play((unsigned)ARG(1, NR_DL_MHZ), ds, dg);
			const int rc2 = tower_nr_play((unsigned)ARG(2, 2600U), ds, dg);
			if (rc == 0) rc = rc2;
		} else if (rc == 0) {
			rc = tower_nr_play(nr_mhz, play_s, nr_gain);
		}
		sdr_console_printf("CellSite: nr play ended (%d, heap_int_free=%u min=%u)\n", rc,
				   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
				   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
		sdr_console_sync();
		goto wait_key;
	}
	/* No zero-card gate: with no boot line the tower still transmits (broadcast only, nobody attaches). */
	/* Radio parameters from the argument slots, defaults = the macros above: dl, ul, tx rung, M4 rx gain, seconds. */
	const unsigned dl = (unsigned)ARG(1, TOWER_DL_MHZ);
	const unsigned ul = (unsigned)ARG(2, dl - 80U);   /* band 2 duplex spacing unless given */
	const int txgain = (int)ARG(3, TOWER_GAIN);
	const int m4gain = (int)ARG(4, M4_RX_GAIN);
	const uint32_t stream_s = (uint32_t)ARG(5, STREAM_SECONDS);
	enb_beacon_sib1_info.band = 2;        /* T-Mobile's PCS cell, matching the default TOWER_DL_MHZ */
	enb_beacon_sib1_info.tac = 11468;     /* the TAC this phone's real n41 cell uses: a camped UE's TAUs then need no extra procedure */
	sdr_console_printf("YesModem CellSite idf %s reset=%d core=%d ppb=%ld (%s), %d test cards (RAM), PLMN %03d-%02d\n", IDF_VER,
			   (int)esp_reset_reason(), LTE_RADIO_CORE, (long)ppb,
			   (supplied & 1U) ? "boot line" : stored ? "stored" : "NONE STORED: boot key x<ppb>",
			   subs, enb_beacon_sib1_info.mcc, enb_beacon_sib1_info.mnc);

	/* Build the beacon BEFORE esp_sdr_init(): the radio bring-up fragments the internal heap. */
	struct enb_cell cell = {.pci = ENB_PCI, .peak = TOWER_PEAK};
	const int64_t t0 = esp_timer_get_time();
	unsigned crs_mask = TOWER_CRS_SF;
	const bool nops = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) == 0U;
	/* The RAR/Msg4 pair m4_setup mallocs (~5.4 KB, freed only in enb_m4_init) stays off the heap DURING the
	 * build on a no-PSRAM board: subframe 0 with its CRS needs that room. Nothing in the no-PSRAM beacon reads
	 * it (setup only feeds SIB2 via cell->ra_preambles, and SIB2 is not built there), so setup simply runs
	 * right after the build (bench 2026-12-26). PSRAM boards keep setup first -- the order they shipped with. */
	int m4rc = nops ? 0 : enb_m4_setup(&cell);
	if (nops) crs_mask = 0U;   /* no-PSRAM board: an
		* extra CRS-only subframe (11 KB of runs + its 11.5 KB of piece scratch) cannot coexist with the two
		* full subframes; UE measurements use the CRS baked into subframes 0 and 5. */
	if (nops) {
		sdr_console_printf("CellSite: no PSRAM: live5 staging off\n");
		/* no-PSRAM boards: the attach staging (live5's 8.6 KB ctrl + dense SF-5 span, the RAR/Msg4 DCIs'
		 * baked symbols) does not fit with the beacon in the ~88 KB internal heap (measured 2026-12-26:
		 * the build dies at "no memory for the control region"). Broadcast-only sizing: the tower still
		 * camps phones; Msg3/Msg4 attach waits for a PSRAM module (enb_stream also stores a static
		 * PBCH there instead of the live one). */
		enb_stream_set_sf5_live(0, 0, 0);
		enb_stream_set_more(NULL, NULL, NULL);
	}
	if (m4rc != 0 || enb_stream_build(&cell, crs_mask, 1024) != 0) {
		sdr_console_printf("CellSite: beacon build failed (heap_int_free=%u largest=%u)\n",
				   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
				   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
		sdr_console_sync();
		goto wait_key;
	}
	sdr_console_printf("CellSite: beacon built in %lld ms, heap_int_free=%u largest=%u\n",
			   (long long)((esp_timer_get_time() - t0) / 1000),
			   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
			   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

	if (nops && (m4rc = enb_m4_setup(&cell)) != 0)   /* the deferred pair (see the build block) */
		sdr_console_printf("CellSite: no memory for m4 setup: attach off\n");
	int ret = esp_sdr_init();
	if (ret == 0) ret = esp_sdr_tx_set_lpf(0, 0);
	if (ret == 0 && ppb != 0) ret = esp_sdr_set_freq_corr_ppb(ppb);
	if (ret == 0 && m4rc == 0) ret = enb_m4_init(dl, ul, m4gain);
	if (ret != 0) {
		sdr_console_printf("CellSite: radio start failed (%d, heap_int_free=%u largest=%u)\n", ret,
				   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
				   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
		enb_m4_off();   /* a half-started m4 (PRACH blocks, detect task) must come back down */
		sdr_console_sync();
		goto wait_key;
	}
	sdr_console_printf("CellSite: PCI=%d DL=%u MHz gain=%d -- transmitting (heap_int_free=%u largest=%u min=%u)\n",
			   ENB_PCI, dl, txgain, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
			   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
			   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
	sdr_console_sync();

	if (key == 'j') {   /* forcing cycles: the beacon is what the scanning phone finds, the jam is what makes it
			     * scan. Round-4 lesson: short blackouts only re-arm NR by priority -- RLF detection and the
			     * band scan outlive 5 s, and the beacon is down (shared LO) during a jam. So start with one
			     * blackout long enough to leave the modem "no service" (9 s per carrier, no beacon), then
			     * bring the beacon up: the out-of-service modem's selection retry finds NR healthy but LTE
			     * present, and camps on the only cell whose SIBs name no NR neighbor (36.304 keeps it). */
		/* Rounds 5-7 lesson: an IDLE camped UE has no T310/N310 -- it re-syncs in any gap and stays "camped",
		 * and jam noise INFLATES its serving-cell RSRP sample, the very quantity lower-priority reselection to
		 * LTE watches. So duty-cycled jam structurally cannot hop it: the blackout must be unbroken on the
		 * serving carrier (no resync window, long enough for the serving cell to fail S-criterion outright),
		 * then a long pure-beacon window for the selection scan and the attach, and the cycle repeats. */
		const unsigned jamA = (unsigned)ARG(6, TOWER_JAM_MHZ_A);
		const unsigned jamB = (unsigned)ARG(7, TOWER_JAM_MHZ_B);
		const unsigned openS = (unsigned)ARG(8, JAM_OPEN_MS / 1000U);
		const unsigned beaconS = (unsigned)ARG(9, JAM_BEACON_S);
		const unsigned cycles = (unsigned)ARG(10, JAM_CYCLES);
		/* Sweep the LO triangle around each jam carrier (see tower_echo_blackout_pair): a parked tone
		 * is a beacon and a fully blacked carrier cell-selects away; the open/beacon phases stay put. */
		const unsigned sweepSpanMhz = (unsigned)ARG(11, 25U);
		const unsigned sweepStepMhz = (unsigned)ARG(12, 1U);
		for (unsigned c = 0; c < cycles; c++) {
			tower_echo_blackout_pair(jamA, jamB, openS, ul, sweepSpanMhz, sweepStepMhz);
			/* both NR carriers at once: round 9 showed the phone just re-homes to whichever sibling stays clean */
			enb_stream_run(dl, txgain, beaconS);
			sdr_console_printf("CellSite: force cycle %u: NR killed %u s, beacon %u s -- camp/attach window\n",
					   c, openS + 1U, beaconS);
			sdr_console_sync();
		}
		const uint32_t spent = cycles * (beaconS + openS + 1U);
		ret = enb_stream_run(dl, txgain, stream_s > spent ? stream_s - spent : 0U);   /* 0: run until a fault */
	} else {
		ret = enb_stream_run(dl, txgain, stream_s);
	}
	sdr_console_printf("CellSite: stream ended (%d) heap_int_free=%u min=%u\n", ret,
			   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
			   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
	enb_m4_off();   /* PRACH's ~20 KB and the detect task: the next key's build needs the heap back */
	goto wait_key;
}
#undef ARG

void app_main(void)
{
	sdr_os_init();
	if (xTaskCreatePinnedToCore(tower_task, "tower", LTE_STACK_BYTES, NULL, LTE_TASK_PRIO, NULL,
				    LTE_RADIO_CORE) != pdPASS)
		sdr_console_printf("CellSite: no memory for the tower task\n");
}
