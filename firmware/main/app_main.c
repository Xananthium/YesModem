/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* radio_host: the general-purpose radio driver daemon for the S3's Wi-Fi modem driven as an SDR (the
 * esp_sdr component). One shared LO for TX and RX means one RF user at a time, so the daemon IS the
 * arbiter: the console, the mode machine and every job run in one task on the radio core, serialized by
 * construction. The host schedules, never steers: commands arrive as lines, timing-critical jobs run
 * entirely on-device, and results come back as `EVT <ms>,<type>,<fields>` event lines plus one `RSP`
 * line per command. The verbs follow libhackrf vocabulary; the contract is scratch/DAEMON-PROTO.md.
 *
 * Modes: OFF is the default and is RX-only -- the legal default state. `arm <secs>` only records a
 * window for report (ARMED while idle, RUNNING while a job holds the radio); expiry gates nothing:
 * TX is always allowed, the way the esp_sdr driver has no upper gain fence and no TX permission window.
 *
 * The job engine reuses the machinery proven in apps/cell_tower: capture-and-replay echo (the eviction
 * primitive), noise jam over a carrier, scheduled capture (esp_sdr_rx_capture_at), staged TX frames
 * (esp_sdr_tx_loop_begin_on / _cpu_own / _tx_loop_buf / _tx_fire_frame / _tx_loop_end) and the RX-word
 * to TX-word repack (RX Q[9:0]|I[19:10] -> TX I[9:0]|Q[19:10]). */

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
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

#include "board_xtal.h"
#include "esp_sdr/esp_sdr.h"
#include "sdr_os.h"

#include "clips.h"
#include "sx1262.h"
#include "wifi_radio.h"
#include "ble_radio.h"

#define RADIO_CORE       1                      /* the radio and its timing live here, as in cell_tower */
#define DAEMON_STACK     16384U
#define DAEMON_PRIO      (SDR_TASK_PRIO_BASE - SDR_TASK_PRIO_RADIO)
#define UPLOAD_IDLE_MS   60000U                 /* generous: console chunk uploads stall between lines */

/* ------------------------------------------------------------------ state */

enum mode { MODE_OFF, MODE_ARMED, MODE_RUNNING };

static enum mode g_mode;                        /* OFF: TX quiesced (RX-only) -- the legal default */
static int64_t g_arm_deadline_ms;               /* the armed window's end, sdr_uptime_ms basis */
static bool g_tx_gate = true;                   /* enable_tx <on|off>: the arbiter gate on top of arm */
static uint32_t g_lo_mhz = 2510;                /* every RF job hands the shared LO back to this */
static enum esp_sdr_rate g_rate = ESP_SDR_RATE_40MSPS;
static int g_tx_gain = 17;                      /* TX power ladder 0..17 */
static bool g_rssi_report = true, g_events = true;
static bool g_radio_up;

static struct { bool set; uint32_t start, stop, step, dwell_ms; } g_sweep; /* init_sweep's profile */

/* job interruption + clip_put upload state */
static char g_ctl_line[16];
static int g_ctl_len;
static struct clip *g_upload;                   /* clip_put in flight: console lines are its base32 chunks */
static size_t g_up_len, g_up_got, g_up_bits_n;
static uint32_t g_up_want_crc, g_up_bits;
static int64_t g_up_last_ms;
static uint32_t g_rand;                         /* xorshift for noise fill and clip notes */

/* The contract's rate label: the dump engine runs 80/40/16 MSPS (no 10, no 20: see set_rate). */
static unsigned rate_msps(enum esp_sdr_rate r)
{
	return r == ESP_SDR_RATE_80MSPS ? 80u : r == ESP_SDR_RATE_40MSPS ? 40u : 16u;
}

/* ------------------------------------------------------------------ output */

static void rsp_ok(const char *fields)
{
	if (fields && *fields) sdr_console_printf("RSP OK %s\n", fields);
	else sdr_console_write("RSP OK\n", 7);
	sdr_console_sync();
}

/* RSP ERR -<errno> <SYMBOL>: the contract shows "-EINVAL"; the number plus the name, so a host parses one
 * and a human reads the other. */
static void rsp_err(int e)
{
	static const struct { int e; const char *n; } names[] = {
		{ EINVAL, "EINVAL" }, { EACCES, "EACCES" }, { ENOMEM, "ENOMEM" }, { ENOENT, "ENOENT" },
		{ ETIMEDOUT, "ETIMEDOUT" }, { EAGAIN, "EAGAIN" }, { ENOTSUP, "ENOTSUP" },
		{ EBADMSG, "EBADMSG" }, { ERANGE, "ERANGE" }, { ECONNABORTED, "ECONNABORTED" },
		{ EBUSY, "EBUSY" }, { EIO, "EIO" }, { EINTR, "EINTR" },
		{ 0, NULL },
	};
	const char *n = "?";
	for (unsigned k = 0; names[k].n; k++)
		if (names[k].e == -e) { n = names[k].n; break; }
	sdr_console_printf("RSP ERR %d %s\n", e, n);
	sdr_console_sync();
}

/* EVT <ms>,<type>,<fields...>: ms is uptime. g_events off mutes them (report events off). */
static void evt(const char *type, const char *fmt, ...)
{
	if (!g_events) return;
	char tail[192];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tail, sizeof tail, fmt, ap);
	va_end(ap);
	if (n < 0) n = 0;
	else if (n >= (int)sizeof tail) n = (int)sizeof tail - 1;
	sdr_console_printf("EVT %lld,%s,%s\n", (long long)sdr_uptime_ms(), type, tail);
}

/* ------------------------------------------------------------------ modes, arbiter gate */

static bool armed(void)
{
	return sdr_uptime_ms() < g_arm_deadline_ms;
}

static void force_off(void)
{
	if (g_mode != MODE_OFF) {
		g_mode = MODE_OFF;
		evt("mode", "off"); /* extension event; suggested addition to the contract */
	}
}

static void mode_settle(void) /* after a job: back to idle */
{
	if (g_mode != MODE_OFF) g_mode = MODE_ARMED;
}

/* No permission window: TX is always allowed; only the radio's own state can refuse. */
static int gate_tx(void)
{
	if (!g_radio_up) return -EAGAIN;
	return 0;
}

static int tx_session_open(uint32_t mhz, int gain)
{
	const int rc = gate_tx();
	if (rc) return rc;
	g_mode = MODE_RUNNING;
	(void)esp_sdr_tx_set_gain(gain >= 0 ? gain : g_tx_gain);
	return esp_sdr_tx_loop_begin_on(g_rate, mhz);
}

/* Shared LO housekeeping: jobs tune it, and at the end hand it back to the console's frequency so the
 * next job starts from a known LO (a retune is a PLL relock, ~ms, counted into duty by the job's own
 * pacing). */
static int lo_set(uint32_t mhz)
{
	const int rc = esp_sdr_set_freq(mhz);
	if (rc == 0) g_lo_mhz = mhz;
	return rc;
}

static void lo_restore(void)
{
	if (g_radio_up && esp_sdr_get_freq() != g_lo_mhz) (void)esp_sdr_set_freq(g_lo_mhz);
}

/* Sample cost of one DAC sample on the 240 MHz CPU: 40 MSPS is exactly 6 cycles; derive the rest from
 * the DAC's own rate. */
static uint32_t cycles_per_sample(void)
{
	const uint32_t hz = esp_sdr_tx_rate_hz(g_rate);
	return hz ? 240000000U / hz : 6U;
}

/* A job reads the console too: stop|off typed while it runs end it (^C = stop); anything else typed is
 * dropped (the radio is busy, nothing is queued). 0 keep going, 1 stop, 2 stop and go OFF now. */
static int job_ctl(void)
{
	int ch = 0, ret = 0;
	while ((ch = sdr_console_getc()) >= 0) {
		if (ch == 3) return 1;
		if (ch == '\r' || ch == '\n') {
			if (g_ctl_len > 0) {
				g_ctl_line[g_ctl_len] = 0;
				if (!strcmp(g_ctl_line, "stop")) ret = 1;
				else if (!strcmp(g_ctl_line, "off")) ret = 2;
				g_ctl_len = 0;
			}
			continue;
		}
		if (g_ctl_len < (int)sizeof g_ctl_line - 1) g_ctl_line[g_ctl_len++] = (char)ch;
	}
	return ret;
}

/* ------------------------------------------------------------------ rx: rssi proxy + captures */

/* 0..511 magnitude proxy of a run of raw RX words: max(|I|,|Q|) averaged. The RSSI every event carries. */
static uint32_t rx_rssi(const uint32_t *w, size_t n)
{
	uint64_t s = 0;
	for (size_t i = 0; i < n; i++) {
		int ai = esp_sdr_rx_i(w[i]), aq = esp_sdr_rx_q(w[i]);
		if (ai < 0) ai = -ai;
		if (aq < 0) aq = -aq;
		s += ai > aq ? (uint32_t)ai : (uint32_t)aq;
	}
	return n ? (uint32_t)(s / n) : 0;
}

/* One RX capture into a fresh auto-id clip slot (rx_cap's "clip id"): burst for one bank, gapless span
 * past it. 0, the driver's error or -ENOMEM. */
static int job_rx_cap(uint32_t mhz, size_t nwords, struct clip **out, uint32_t *rssi)
{
	*out = NULL; *rssi = 0;
	if (!g_radio_up) return -EAGAIN;
	int rc = esp_sdr_set_freq(mhz);
	if (rc != 0) return rc;

	static unsigned capseq;
	char id[CLIP_ID_MAX], note[CLIP_NOTE_MAX];
	snprintf(id, sizeof id, "cap%u", ++capseq);
	snprintf(note, sizeof note, "rx_cap %u MHz %u MSPS", (unsigned)mhz, (unsigned)rate_msps(g_rate));
	struct clip *c = clip_reserve(id, nwords * 4, CLIP_U32, note);
	if (!c) return -ENOMEM;
	c->rate_msps = rate_msps(g_rate);
	c->mhz = mhz;

	const uint64_t at = sdr_cycles64() + sdr_us_to_cycles(200);
	size_t got = 0;
	if (nwords <= ESP_SDR_SAMPLES_MAX) {
		struct esp_sdr_rx_burst b = { 0 };
		rc = esp_sdr_rx_capture_at(g_rate, nwords, &b, at, 8000, NULL);
		if (rc == 0 && b.words) {
			memcpy(c->buf, b.words, b.count * 4);
			got = b.count;
		}
	} else {
		struct esp_sdr_rx_span span = { 0 };
		rc = esp_sdr_rx_capture_span_at(g_rate, nwords, at, 8000, NULL, NULL, &span);
		if (rc == 0 && span.count) {
			esp_sdr_rx_span_copy(&span, 0, span.count, (uint32_t *)c->buf);
			got = span.count;
		}
	}
	if (rc != 0 || !got) { clip_drop(c); return rc != 0 ? rc : -EIO; }

	c->len = got * 4;
	c->crc = crc32_upd(0, c->buf, c->len);
	c->last_use = sdr_uptime_ms();
	*rssi = rx_rssi((const uint32_t *)c->buf, got);
	*out = c;
	return 0;
}

/* ------------------------------------------------------------------ tx jobs: jam, echo, play */

static void noise_fill(uint32_t *b, size_t n) /* full-scale xorshift garbage, the tower_jam generator */
{
	for (size_t k = 0; k < n; k++) {
		g_rand ^= g_rand << 13;
		g_rand ^= g_rand >> 17;
		g_rand ^= g_rand << 5;
		b[k] = esp_sdr_tx_word((int16_t)((int32_t)(g_rand & 0x3ffU) - 511),
				      (int16_t)((int32_t)((g_rand >> 10) & 0x3ffU) - 511));
	}
}

/* Fixed-carrier noise jam: the three banks are refilled with fresh garbage and fired frame by frame.
 * A frame loop (not one fire_stream) so `stop` and `off` land within ~1 ms: an interrupted
 * TX job drains its banks and hands the radio back. Gaps between frames are a few hundred us. */
static int job_jam_noise(uint32_t mhz, unsigned ms, int gain)
{
	const int rc0 = tx_session_open(mhz, gain);
	if (rc0 != 0) return rc0;

	uint32_t *bank[3];
	size_t nword[3], counts[3];
	for (int b = 0; b < 3; b++) {
		bank[b] = esp_sdr_tx_loop_buf(b, &nword[b]);
		if (nword[b] > ESP_SDR_SAMPLES_MAX) nword[b] = ESP_SDR_SAMPLES_MAX; /* bank 16384, fire maxes 16380 */
		if (!bank[b]) { esp_sdr_tx_loop_end(); return -ENOMEM; }
		counts[b] = nword[b];
	}
	if (!g_rand) g_rand = (uint32_t)esp_timer_get_time() | 1U;
	esp_sdr_tx_cpu_own();

	const uint64_t t_end = sdr_cycles64() + (uint64_t)ms * 1000ULL * SDR_CYCLES_PER_US;
	int rc = 0;
	while ((int64_t)(t_end - sdr_cycles64()) > 0) {
		const int ctl = job_ctl();
		if (ctl) { if (ctl == 2) force_off(); break; }
		for (int b = 0; b < 3; b++) noise_fill(bank[b], nword[b]);
		const uint32_t t = (uint32_t)(sdr_cycles64() + 100ULL * SDR_CYCLES_PER_US);
		rc = esp_sdr_tx_fire_frame(counts, t);
		if (rc == -ETIMEDOUT) break; /* a bank did not finish: stop, not a slipped trigger */
	}
	esp_sdr_tx_loop_end();
	return rc == -ETIMEDOUT ? rc : 0;
}

/* capture-and-replay the carrier: hear it for 15360 samples, send the same waveform back on it, for ms
 * total -- cell_tower's echo blackout (tower_echo_blackout) as a verb. duty < 100 adds silence between
 * echoes so TX covers about duty% of the window. */
static int job_echo(uint32_t mhz, unsigned ms, int duty, int gain)
{
	const uint64_t cps = cycles_per_sample();
	const uint64_t t_end = sdr_cycles64() + (uint64_t)ms * 1000ULL * SDR_CYCLES_PER_US;
	uint64_t t_tx_end = sdr_cycles64();
	int rc = 0;

	while ((int64_t)(t_end - sdr_cycles64()) > 0) {
		const int ctl = job_ctl();
		if (ctl) { if (ctl == 2) force_off(); break; }
		/* one radio, half duplex: a capture waits until the previous echo has played out (the LO is
		 * shared: capture on mhz, then TX the words back on the same carrier) */
		(void)esp_sdr_set_freq(mhz);
		uint64_t at = t_tx_end + sdr_us_to_cycles(300);
		const uint64_t soonest = sdr_cycles64() + sdr_us_to_cycles(100);
		if (at < soonest) at = soonest;
		struct esp_sdr_rx_burst b = { 0 };
		rc = esp_sdr_rx_capture_at(g_rate, 15360, &b, at, 8000, NULL);
		if (rc != 0 || !b.words || b.count < 512) { t_tx_end = sdr_cycles64(); continue; } /* a slipped capture costs one cycle */
		if (tx_session_open(mhz, gain) != 0) { rc = -EAGAIN; break; }
		esp_sdr_tx_cpu_own();
		size_t counts[3];
		for (int k = 0; k < 3; k++) {
			size_t nw = 0;
			uint32_t *dst = esp_sdr_tx_loop_buf(k, &nw);
			size_t n = b.count < nw ? b.count : nw;
			if (n > ESP_SDR_SAMPLES_MAX) n = ESP_SDR_SAMPLES_MAX;
			for (size_t i = 0; i < n; i++) {
				const uint32_t w = b.words[i]; /* RX word (Q 9:0, I 19:10) -> TX word (I 9:0, Q 19:10) */
				dst[i] = ((w >> 10) & 0x3ffU) | ((w & 0x3ffU) << 10);
			}
			counts[k] = n;
		}
		const uint32_t fire = (uint32_t)(sdr_cycles64() + sdr_us_to_cycles(500));
		rc = esp_sdr_tx_fire_frame(counts, fire);
		esp_sdr_tx_loop_end();
		if (rc == -ETIMEDOUT) break;
		const size_t total = counts[0] + counts[1] + counts[2];
		t_tx_end = fire + (uint64_t)total * cps;
		if (duty > 0 && duty < 100) t_tx_end += (uint64_t)total * cps * (uint64_t)(100 - duty) / (uint64_t)duty;
		rc = 0;
	}
	lo_restore();
	return rc;
}

/* Play a clip on the current LO at its rate: stream it through the three banks, one round (the whole
 * clip) at a time, `loop <sec>` repeating until the seconds pass. `once` stops at the clip's end. */
static int job_play(struct clip *c, unsigned loop_s, bool once, int gain)
{
	const size_t words = c->len / 4; /* a u32 word and an i16 pair are both 4 bytes */
	const int rc0 = tx_session_open(g_lo_mhz, gain);
	if (rc0 != 0) return rc0;

	uint32_t *bank[3];
	size_t nword[3];
	for (int b = 0; b < 3; b++) {
		bank[b] = esp_sdr_tx_loop_buf(b, &nword[b]);
		if (nword[b] > ESP_SDR_SAMPLES_MAX) nword[b] = ESP_SDR_SAMPLES_MAX;
		if (!bank[b]) { esp_sdr_tx_loop_end(); return -ENOMEM; }
	}
	const uint64_t cps = cycles_per_sample();
	const uint64_t win_end = sdr_cycles64() + (uint64_t)loop_s * 1000000ULL * SDR_CYCLES_PER_US;
	bool stopped = false;
	int rc = 0;

	uint64_t t_tx_end = 0;
	for (unsigned round = 0; !stopped; round++) {
		size_t off = 0;
		while (off < words) {
			const int ctl = job_ctl();
			if (ctl) { if (ctl == 2) force_off(); stopped = true; break; }
			size_t counts[3] = { 0, 0, 0 };
			for (int b = 0; b < 3 && off < words; b++) {
				const size_t n = words - off < nword[b] ? words - off : nword[b];
				if (c->fmt == CLIP_U32)
					memcpy(bank[b], (const uint32_t *)c->buf + off, n * 4);
				else
					for (size_t i = 0; i < n; i++) {
						const uint8_t *p = c->buf + (off + i) * 4;
						bank[b][i] = esp_sdr_tx_word((int16_t)(p[0] | (p[1] << 8)),
									     (int16_t)(p[2] | (p[3] << 8)));
					}
				counts[b] = n;
				off += n;
			}
			const uint64_t t = t_tx_end ? t_tx_end + sdr_us_to_cycles(60)
						    : sdr_cycles64() + sdr_us_to_cycles(2000);
			t_tx_end = t + (uint64_t)(counts[0] + counts[1] + counts[2]) * cps;
			rc = esp_sdr_tx_fire_frame(counts, (uint32_t)t);
			if (rc == -ETIMEDOUT) { stopped = true; break; }
		}
		evt("tx_done", "%s,%u", c->id, round);
		if (stopped || once || (int64_t)(win_end - sdr_cycles64()) <= 0) break;
	}
	esp_sdr_tx_loop_end();
	return rc == -ETIMEDOUT ? rc : 0;
}

/* ------------------------------------------------------------------ upload (clip_put) */

static void upload_end(int e)
{
	if (!g_upload) return;
	clip_drop(g_upload);
	g_upload = NULL;
	g_up_got = 0;
	g_up_bits_n = 0;
	if (e != 0) evt("job_err", "clip_put,%d", e);
	rsp_err(e);
}

static void upload_feed(const char *line)
{
	struct clip *c = g_upload;
	g_up_last_ms = sdr_uptime_ms();
	if (!strcmp(line, ".")) { upload_end(-ECONNABORTED); return; }
	for (const char *p = line; *p; p++) {
		if (*p == ' ' || *p == '\t' || *p == '=') continue;
		const int v = b32_val(*p);
		if (v < 0) { upload_end(-EINVAL); return; }
		g_up_bits = (g_up_bits << 5) | (uint32_t)v;
		g_up_bits_n += 5;
		while (g_up_bits_n >= 8) {
			g_up_bits_n -= 8;
			if (g_up_got >= g_up_len) { upload_end(-EINVAL); return; } /* more bytes than declared */
			c->buf[g_up_got++] = (uint8_t)(g_up_bits >> g_up_bits_n);
			g_up_bits &= (1u << g_up_bits_n) - 1u;
		}
	}
	if (g_up_got < g_up_len) return;

	c->len = g_up_len;
	c->crc = crc32_upd(0, c->buf, c->len);
	c->rate_msps = rate_msps(g_rate);
	c->mhz = g_lo_mhz;
	c->last_use = sdr_uptime_ms();
	if (c->crc != g_up_want_crc) {
		clip_manifest(c); /* say what actually arrived, then fail the crc */
		clip_drop(c);
		g_upload = NULL;
		g_up_got = 0;
		g_up_bits_n = 0;
		evt("job_err", "clip_put,%d", -EBADMSG);
		rsp_err(-EBADMSG);
		return;
	}
	g_upload = NULL;
	clip_manifest(c);
	evt("job_done", "%s,0", c->id);
	char b[96];
	snprintf(b, sizeof b, "clip_put id=%s len=%u crc=%08x", c->id, (unsigned)c->len, (unsigned)c->crc);
	rsp_ok(b);
}

/* base32 encode up to 450 bytes into one console line (600 chars), no padding. */
static size_t b32_chunk(const uint8_t *in, size_t n, char *out)
{
	static const char alpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
	size_t o = 0;
	for (size_t i = 0; i < n; i += 5) {
		uint64_t v = 0;
		unsigned bits = 0;
		for (unsigned k = 0; k < 5 && i + k < n; k++) { v = (v << 8) | in[i + k]; bits += 8; }
		while (bits >= 5) { bits -= 5; out[o++] = alpha[(v >> bits) & 31u]; }
		if (bits) out[o++] = alpha[(v << (5 - bits)) & 31u];
	}
	return o;
}

/* ------------------------------------------------------------------ verbs */

static void cmd_report(char **w, int n)
{
	if (n >= 2 && (!strcmp(w[1], "rssi") || !strcmp(w[1], "events"))) {
		bool *sw = w[1][0] == 'r' ? &g_rssi_report : &g_events;
		if (n == 2) sdr_console_printf("RSP OK report %s=%d\n", w[1], (int)*sw);
		else {
			*sw = !strcmp(w[2], "on");
			rsp_ok(NULL);
		}
		sdr_console_sync();
		return;
	}
	int used = 0;
	for (int i = 0; i < CLIP_SLOTS; i++)
		if (clips[i].used) used++;
	char b[256];
	snprintf(b, sizeof b, "mode=%s armed=%lld lo=%u lo_err=%dHz rate=%u gain=%d tx_en=%d rssi=%d events=%d clips=%d radio=%d heap_int=%u psram=%u reset=%d",
		   g_mode == MODE_OFF ? "off" : g_mode == MODE_ARMED ? "armed" : "running",
		   (long long)(armed() ? (g_arm_deadline_ms - sdr_uptime_ms() + 999) / 1000 : 0),
		   (unsigned)esp_sdr_get_freq(), (int)esp_sdr_get_lo_residual_hz(), rate_msps(g_rate),
		   g_tx_gain, (int)g_tx_gate, (int)g_rssi_report, (int)g_events, used,
		   (int)g_radio_up,
		   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
		   (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
		   (int)esp_reset_reason());
	rsp_ok(b);
}

static void cmd_arm(char **w, int n)
{
	const long secs = n == 2 ? atol(w[1]) : -1;
	if (secs < 0) { rsp_err(-EINVAL); return; } /* any nonnegative duration; expiry gates nothing */
	g_arm_deadline_ms = sdr_uptime_ms() + (int64_t)secs * 1000;
	g_mode = MODE_ARMED;
	char b[48];
	snprintf(b, sizeof b, "armed=%ld", secs);
	rsp_ok(b);
}

static void cmd_set_rate(char **w, int n)
{
	if (n != 2) { rsp_err(-EINVAL); return; }
	enum esp_sdr_rate r;
	if (!strcmp(w[1], "40")) r = ESP_SDR_RATE_40MSPS;
	else if (!strcmp(w[1], "80")) r = ESP_SDR_RATE_80MSPS;
	else if (!strcmp(w[1], "16")) r = ESP_SDR_RATE_16MSPS;
	else { rsp_err(-ENOTSUP); return; } /* this dump engine is 80/40/16 MSPS natively: no 10, no 20 */
	if (esp_sdr_tx_rate_hz(r) == 0) { rsp_err(-ENOTSUP); return; }
	g_rate = r;
	char b[32];
	snprintf(b, sizeof b, "rate=%u", (unsigned)rate_msps(g_rate));
	rsp_ok(b);
}

static void cmd_rx_cap(char **w, int n)
{
	if (n != 3) { rsp_err(-EINVAL); return; }
	const unsigned mhz = (unsigned)atol(w[1]);
	const long nwords = atol(w[2]);
	if (nwords < (long)ESP_SDR_SAMPLES_MIN || nwords > (long)ESP_SDR_RX_SPAN_MAX) { rsp_err(-EINVAL); return; }
	if (g_mode == MODE_RUNNING) { rsp_err(-EBUSY); return; } /* one RF user at a time, and one job */
	if (g_mode == MODE_ARMED) g_mode = MODE_RUNNING; /* a job under arm; the TX gate is untouched */
	struct clip *c;
	uint32_t rssi;
	const int rc = job_rx_cap(mhz, (size_t)nwords, &c, &rssi);
	if (g_mode == MODE_RUNNING) mode_settle();
	lo_restore();
	if (rc != 0) { evt("job_err", "rx_cap,%d", rc); rsp_err(rc); return; }
	clip_manifest(c);
	evt("job_done", "%s,0,rssi=%u", c->id, (unsigned)rssi);
	char b[96];
	snprintf(b, sizeof b, "rx_cap id=%s words=%u rssi=%u", c->id, (unsigned)c->len / 4, (unsigned)rssi);
	rsp_ok(b);
}

static bool parse_sweep(char **w, int n, uint32_t out[4])
{
	if (n != 5) return false;
	out[0] = (uint32_t)atol(w[1]);
	out[1] = (uint32_t)atol(w[2]);
	out[2] = (uint32_t)atol(w[3]);
	out[3] = (uint32_t)atol(w[4]);
	return out[2] > 0 && out[1] >= out[0] && out[3] > 0;
}

static void cmd_sweep_run(char **w, int n)
{
	if (!g_sweep.set) { rsp_err(-EINVAL); return; }
	int passes = n == 2 ? atoi(w[1]) : 1;
	if (passes < 1) { rsp_err(-EINVAL); return; }
	if (g_mode == MODE_RUNNING) { rsp_err(-EBUSY); return; }
	if (g_mode == MODE_ARMED) g_mode = MODE_RUNNING;
	int carriers = 0;
	const size_t cap_words = 16380; /* one burst per carrier; longer dwells idle, they are not capture-limited */
	for (int p = 0; p < passes; p++) {
		for (uint32_t f = g_sweep.start; f <= g_sweep.stop; f += g_sweep.step) {
			if (job_ctl() || !g_radio_up) { rsp_err(-EINTR); mode_settle(); return; }
			(void)esp_sdr_set_freq(f);
			uint32_t dwell_words = (uint32_t)g_sweep.dwell_ms * rate_msps(g_rate) * 1000u;
			if (dwell_words > cap_words) dwell_words = cap_words;
			if (dwell_words < ESP_SDR_SAMPLES_MIN) dwell_words = ESP_SDR_SAMPLES_MIN;
			struct esp_sdr_rx_burst b = { 0 };
			const uint64_t at = sdr_cycles64() + sdr_us_to_cycles(150);
			const int rc = esp_sdr_rx_capture_at(g_rate, dwell_words, &b, at, 8000, NULL);
			if (rc == 0 && b.words && g_rssi_report)
				evt("rssi", "%u,%u,%d", (unsigned)f, (unsigned)rx_rssi(b.words, b.count), p);
			carriers++;
			/* dwell: the LO rests on the carrier; the capture took dwell_words/(kSPS) ms */
			const uint32_t words_per_ms = rate_msps(g_rate) * 1000u;
			const uint32_t spent_ms = (uint32_t)((uint64_t)dwell_words * 1000u / words_per_ms) + 1u;
			if (g_sweep.dwell_ms > spent_ms) sdr_sleep_ms(g_sweep.dwell_ms - spent_ms);
		}
	}
	mode_settle();
	lo_restore();
	char b[48];
	snprintf(b, sizeof b, "sweep passes=%d carriers=%d", passes, carriers);
	rsp_ok(b);
}

static void dispatch(char *text)
{
	char *w[32], *save = NULL;
	int n = 0;
	for (char *t = strtok_r(text, " \t", &save); t && n < 32; t = strtok_r(NULL, " \t", &save)) w[n++] = t;
	if (n == 0) return;
	/* YesModem radio tools: every request acts immediately; there is no arm permission gate. */
	if (!strcmp(w[0], "help") || !strcmp(w[0], "yesmodem")) {
		rsp_ok("YesModem v0.1: set_freq get_freq set_rate rx_cap clip_put clip_get play jam jam_sweep echo_run "
		       "init_sweep sweep_run sx_info sx_rssi sx_cw sx_stop wifi_scan wifi_mon deauth ble_scan stop reset");
		return;
	}
	if (!strcmp(w[0], "sx_info")) {
		unsigned status = 0, version = 0;
		const int chip = sx1262_begin(&status, &version);
		char b[96]; snprintf(b, sizeof b, "chip=%d status=%02x version=%02x", chip, status, version); rsp_ok(b); return;
	}
	if (!strcmp(w[0], "sx_rssi")) {
		if (n != 2) { rsp_err(-EINVAL); return; }
		unsigned status = 0; int rssi = 0;
		const int rc = sx1262_rssi_khz((unsigned)atol(w[1]), &status, &rssi);
		if (rc != 0) { rsp_err(rc); return; }
		char b[80]; snprintf(b, sizeof b, "khz=%s rssi_dbm=%d.%d status=%02x", w[1], rssi / 10, abs(rssi % 10), status); rsp_ok(b); return;
	}
	if (!strcmp(w[0], "sx_cw")) {
		if (n < 3) { rsp_err(-EINVAL); return; }
		const int rc = sx1262_tx_cw((unsigned)atol(w[1]), n > 2 ? atoi(w[2]) : 22);
		if (rc != 0) { rsp_err(rc); return; }
		rsp_ok("sx1262 tx on"); return;
	}
	if (!strcmp(w[0], "sx_stop")) { const int rc = sx1262_tx_stop(); if (rc) rsp_err(rc); else rsp_ok("sx1262 rx"); return; }
	if (!strcmp(w[0], "sx_raw")) {
		if (n < 4) { rsp_err(-EINVAL); return; }
		const unsigned khz = (unsigned)(atol(w[1]) / 1000);
		const int rc = !strcmp(w[2], "rec") ? sx1262_raw_record(khz, n > 3 ? atoi(w[3]) : 2048, n > 4 ? atol(w[4]) : 10000) :
			!strcmp(w[2], "play") ? sx1262_raw_replay(khz, n > 3 ? atoi(w[3]) : 1) : -EINVAL;
		if (rc) rsp_err(rc); else rsp_ok("sx1262 raw"); return;
	}
	if (!strcmp(w[0], "wifi_scan")) { const int rc = wifi_radio_start(1); if (!rc) { wifi_radio_stop(); const int scan_rc = wifi_radio_scan(); if (scan_rc) rsp_err(scan_rc); else rsp_ok(NULL); } else rsp_err(rc); return; }
	if (!strcmp(w[0], "wifi_mon")) {
		const int rc = wifi_radio_harvest(n > 1 ? atoi(w[1]) : 1, n > 2 ? (uint32_t)atol(w[2]) : 60000);
		if (rc) rsp_err(rc); else rsp_ok(NULL); return;
	}
	if (!strcmp(w[0], "deauth")) {
		if (n < 3) { rsp_err(-EINVAL); return; }
		const int rc = wifi_deauth(w[1], w[2], n > 3 ? (unsigned)atoi(w[3]) : 1);
		if (rc) rsp_err(rc); else rsp_ok(NULL); return;
	}
	if (!strcmp(w[0], "ble_scan")) { const int rc = ble_radio_start(n > 1 ? atoi(w[1]) : 0); if (rc) rsp_err(rc); else rsp_ok(NULL); return; }

	/* busy checks that do not need the radio */
	if (!strcmp(w[0], "arm")) cmd_arm(w, n);
	else if (!strcmp(w[0], "off")) {
		g_arm_deadline_ms = 0;
		force_off();
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "stop")) {
		/* between jobs nothing runs: a no-op the contract allows (it kills the current job only) */
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "set_freq")) {
		if (n != 2) { rsp_err(-EINVAL); return; }
		const int rc = lo_set((uint32_t)atol(w[1]));
		if (rc != 0) { rsp_err(rc); return; }
		char b[64];
		snprintf(b, sizeof b, "freq=%u lo_err=%dHz", (unsigned)esp_sdr_get_freq(),
			 (int)esp_sdr_get_lo_residual_hz());
		rsp_ok(b);
	} else if (!strcmp(w[0], "get_freq")) {
		char b[32];
		snprintf(b, sizeof b, "freq=%u", (unsigned)esp_sdr_get_freq());
		rsp_ok(b);
	} else if (!strcmp(w[0], "set_rate")) cmd_set_rate(w, n);
	else if (!strcmp(w[0], "enable_tx")) {
		if (n != 2 || (strcmp(w[1], "on") && strcmp(w[1], "off"))) { rsp_err(-EINVAL); return; }
		g_tx_gate = !strcmp(w[1], "on");
		char b[24];
		snprintf(b, sizeof b, "tx_en=%d", (int)g_tx_gate);
		rsp_ok(b);
	} else if (!strcmp(w[0], "rx_cap")) cmd_rx_cap(w, n);
	else if (!strcmp(w[0], "init_sweep")) {
		uint32_t p[4];
		if (!parse_sweep(w, n, p)) { rsp_err(-EINVAL); return; }
		g_sweep.set = true;
		g_sweep.start = p[0]; g_sweep.stop = p[1]; g_sweep.step = p[2]; g_sweep.dwell_ms = p[3];
		char b[80];
		snprintf(b, sizeof b, "sweep %u..%u step %u dwell %ums", (unsigned)p[0], (unsigned)p[1],
			 (unsigned)p[2], (unsigned)p[3]);
		rsp_ok(b);
	} else if (!strcmp(w[0], "sweep_run")) cmd_sweep_run(w, n);
	else if (!strcmp(w[0], "report")) cmd_report(w, n);
	else if (!strcmp(w[0], "clip_list")) {
		int k = 0;
		for (int i = 0; i < CLIP_SLOTS; i++)
			if (clips[i].used) { clips[i].last_use = sdr_uptime_ms(); clip_manifest(&clips[i]); k++; }
		char b[24];
		snprintf(b, sizeof b, "clips=%d", k);
		rsp_ok(b);
	} else if (!strcmp(w[0], "clip_del")) {
		struct clip *c = n == 2 ? clip_find(w[1]) : NULL;
		if (!c) { rsp_err(-ENOENT); return; }
		clip_drop(c);
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "clip_put")) {
		if (n < 4) { rsp_err(-EINVAL); return; }
		enum clip_fmt fmt = CLIP_U32;
		if (n == 5) {
			if (!strcmp(w[4], "i16")) fmt = CLIP_I16;
			else if (!strcmp(w[4], "u32")) fmt = CLIP_U32;
			else { rsp_err(-EINVAL); return; }
		}
		const size_t len = (size_t)atol(w[2]);
		const uint32_t crc = (uint32_t)strtoul(w[3], NULL, 0);
		struct clip *c = clip_reserve(w[1], len, fmt, "host upload");
		if (!c) { rsp_err(-ENOMEM); return; }
		g_upload = c;
		g_up_len = len;
		g_up_got = 0;
		g_up_bits = 0;
		g_up_bits_n = 0;
		g_up_want_crc = crc;
		g_up_last_ms = sdr_uptime_ms();
		char b[96];
		snprintf(b, sizeof b, "clip_put id=%s len=%u fmt=%s", c->id, (unsigned)len,
			 fmt == CLIP_I16 ? "i16" : "u32");
		rsp_ok(b); /* the host's base32 chunks come on the following lines */
	} else if (!strcmp(w[0], "clip_get")) {
		struct clip *c = n >= 2 ? clip_find(w[1]) : NULL;
		if (!c) { rsp_err(-ENOENT); return; }
		size_t off = n >= 3 ? (size_t)atol(w[2]) : 0;
		size_t len = n >= 4 ? (size_t)atol(w[3]) : c->len - off;
		if (off > c->len || len > c->len - off) { rsp_err(-EINVAL); return; }
		char b[96];
		snprintf(b, sizeof b, "clip_get id=%s len=%u crc=%08x", c->id, (unsigned)len,
			 (unsigned)crc32_upd(0, c->buf + off, len));
		rsp_ok(b);
		static char chunk[601];
		for (size_t done = 0; done < len; ) {
			const size_t take = len - done < 450 ? len - done : 450;
			const size_t o = b32_chunk(c->buf + off + done, take, chunk);
			chunk[o] = 0;
			sdr_console_write(chunk, o);
			sdr_console_write("\n", 1);
			done += take;
			if (job_ctl()) break; /* a big clip: a typed stop ends the download */
		}
		c->last_use = sdr_uptime_ms();
		evt("job_done", "%s,0", c->id);
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "play")) {
		struct clip *c = n >= 2 ? clip_find(w[1]) : NULL;
		if (!c) { rsp_err(-ENOENT); return; }
		bool once = true;
		unsigned loop_s = 10;
		int gain = -1;
		for (int k = 2; k < n; k++) {
			if (!strcmp(w[k], "once")) once = true;
			else if (!strcmp(w[k], "loop")) { once = false; const long v = k + 1 < n ? atol(w[++k]) : 10; if (v < 1) { rsp_err(-EINVAL); return; } loop_s = (unsigned)v; }
			else if (!strcmp(w[k], "gain")) gain = k + 1 < n ? atoi(w[++k]) : -1;
		}
		if (gain < -1 || (!once && loop_s < 1)) { rsp_err(-EINVAL); return; } /* no gain ceiling: the driver has no fence */
		if (c->rate_msps != rate_msps(g_rate)) { rsp_err(-EINVAL); return; } /* clip rate must match set_rate */
		if (c->len < 4 || c->len % 4) { rsp_err(-EINVAL); return; }
		if (g_mode == MODE_RUNNING) { rsp_err(-EBUSY); return; }
		const int rc = job_play(c, once ? 0 : loop_s, once, gain);
		mode_settle();
		if (rc != 0) { evt("job_err", "%s,%d", c->id, rc); rsp_err(rc); return; }
		evt("job_done", "%s,0", c->id);
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "jam")) {
		if (n < 3) { rsp_err(-EINVAL); return; }
		const long mhz_l = atol(w[1]), ms_l = atol(w[2]);
		const bool echo = n >= 4 && !strcmp(w[3], "echo");
		const int gain = n >= 5 ? atoi(w[4]) : -1;
		if (mhz_l <= 0 || ms_l <= 0 || gain < -1) { rsp_err(-EINVAL); return; } /* signed check BEFORE cast: negatives must not wrap to weeks */
		const unsigned mhz = (unsigned)mhz_l, ms = (unsigned)ms_l;
		const int rc = echo ? job_echo(mhz, ms, 100, gain) : job_jam_noise(mhz, ms, gain);
		mode_settle();
		lo_restore();
		if (rc != 0) { evt("job_err", "jam,%d", rc); rsp_err(rc); return; }
		evt("job_done", "jam,0,ms=%u", ms);
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "jam_sweep")) {
		uint32_t p[4];
		if (!parse_sweep(w, n, p)) { rsp_err(-EINVAL); return; }
		int carriers = 0;
		for (uint32_t f = p[0]; f <= p[1]; f += p[2]) {
			if (job_ctl()) break;
			const int rc = job_jam_noise(f, p[3], -1);
			carriers++;
			if (rc != 0) { mode_settle(); lo_restore(); evt("job_err", "jam_sweep,%d", rc); rsp_err(rc); return; }
		}
		mode_settle();
		lo_restore();
		char b[32];
		snprintf(b, sizeof b, "jam_sweep carriers=%d", carriers);
		rsp_ok(b);
	} else if (!strcmp(w[0], "echo_run")) {
		if (n < 3) { rsp_err(-EINVAL); return; }
		const long mhz_l = atol(w[1]), ms_l = atol(w[2]);
		int duty = n >= 4 ? atoi(w[3]) : 100;
		if (mhz_l <= 0 || ms_l <= 0 || duty < 1 || duty > 100) { rsp_err(-EINVAL); return; } /* signed check before cast */
		const unsigned mhz = (unsigned)mhz_l, ms = (unsigned)ms_l;
		const int rc = job_echo(mhz, ms, duty, -1);
		mode_settle();
		if (rc != 0) { evt("job_err", "echo_run,%d", rc); rsp_err(rc); return; }
		evt("job_done", "echo_run,0,ms=%u,duty=%d", ms, duty);
		rsp_ok(NULL);
	} else if (!strcmp(w[0], "xtal")) {
		int32_t stored = 0;
		const bool have = board_xtal_load(&stored) == 0;
		if (n == 1) {
			char b[96];
			snprintf(b, sizeof b, "stored=%d ppb=%d%s in_use=%d", (int)have,
				 (int)(have ? stored : 0), have ? "" : " (none)",
				 (int)esp_sdr_get_freq_corr_ppb());
			rsp_ok(b);
			return;
		}
		const long ppb = atol(w[1]);
		if (labs(ppb) > ESP_SDR_FREQ_CORR_MAX_PPB) { rsp_err(-ERANGE); return; }
		if (board_xtal_store((int32_t)ppb) != 0) { rsp_err(-EIO); return; }
		const int rc = esp_sdr_set_freq_corr_ppb((int32_t)ppb);
		if (rc != 0) { rsp_err(rc); return; }
		char b[40];
		snprintf(b, sizeof b, "xtal=%ld stored", ppb);
		rsp_ok(b);
	} else if (!strcmp(w[0], "reset")) {
		sdr_console_write("radio_host: resetting\n", 20);
		sdr_console_sync();
		vTaskDelay(pdMS_TO_TICKS(20));
		esp_restart();
	} else {
		sdr_console_printf("RSP ERR %d EINVAL %s: no such verb\n", -EINVAL, w[0]);
		sdr_console_sync();
	}
}

/* ------------------------------------------------------------------ boot */

static void daemon_task(void *arg)
{
	(void)arg;
	clips_init();

	int32_t ppb = 0;
	const bool xtal_stored = board_xtal_load(&ppb) == 0;
	int ret = esp_sdr_init(); /* the radio and its banks; safe to repeat */
	if (ret == 0) ret = esp_sdr_tx_set_lpf(0, 0);
	if (ret == 0) (void)esp_sdr_rx_set_gain(ESP_SDR_RX_GAIN_AUTO);
	if (ret == 0 && xtal_stored && ppb != 0) ret = esp_sdr_set_freq_corr_ppb(ppb);
	g_radio_up = ret == 0;
	if (g_radio_up) (void)lo_set(g_lo_mhz);

	sdr_console_printf("YesModem radio idf %s reset=%d core=%d lo=%u rate=%u gain=%d tx_en=%d xtal=%s radio=%d\n",
			   IDF_VER, (int)esp_reset_reason(), RADIO_CORE, (unsigned)g_lo_mhz,
			   (unsigned)rate_msps(g_rate), g_tx_gain, (int)g_tx_gate,
			   xtal_stored ? "stored" : "none: set with 'xtal <ppb>'", (int)g_radio_up);
	if (ret != 0) sdr_console_printf("radio_host: radio start failed (%d): RX jobs answer EAGAIN\n", ret);
	sdr_console_printf("radio_host verbs: arm off stop set_freq get_freq set_rate enable_tx rx_cap "
			   "clip_put clip_get clip_list clip_del play jam jam_sweep echo_run "
			   "init_sweep sweep_run report xtal reset\n");
	sdr_console_sync();

	static char line[512];
	size_t len = 0, recv = 0;
	bool after_cr = false;
	for (;;) {
		const int ch = sdr_console_getc();
		if (ch < 0) {
			/* idle: the upload deadline check */
			if (g_upload && sdr_uptime_ms() - g_up_last_ms > UPLOAD_IDLE_MS) upload_end(-ETIMEDOUT);
			vTaskDelay(pdMS_TO_TICKS(10));
			continue;
		}
		if (ch == '\n' && after_cr) { after_cr = false; continue; }
		after_cr = ch == '\r';
		if (ch == '\r' || ch == '\n') {
			line[len] = 0;
			sdr_console_write("\n", 1);
			if (g_upload) upload_feed(line); /* keep the whole line: spaces and dots are chunk data */
			else if (recv < sizeof line) dispatch(line);
			else rsp_err(-EINVAL);
			memset(line, 0, sizeof line);
			len = recv = 0;
		} else if (ch == 3) { /* ^C */
			memset(line, 0, sizeof line);
			len = recv = 0;
			sdr_console_write("\n", 1);
			if (g_upload) upload_end(-ECONNABORTED);
		} else if (ch >= 0x20 && ch < 0x7f) {
			if (recv < sizeof line - 1) line[len++] = (char)ch;
			recv++;
			const char c = (char)ch;
			sdr_console_write(&c, 1); /* echo: the transcript on the host is the typed session */
		}
	}
}

void app_main(void)
{
	sdr_os_init();
	(void)nvs_flash_init(); /* board_xtal lives here; the console keeps working if it fails */
	if (xTaskCreatePinnedToCore(daemon_task, "radio_host", DAEMON_STACK, NULL, DAEMON_PRIO, NULL,
				    RADIO_CORE) != pdPASS)
		sdr_console_printf("radio_host: no memory for the daemon task\n");
}
