/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "clips.h"
#include "sdr_os.h"

struct clip clips[CLIP_SLOTS];
bool clips_in_psram;
static size_t g_used, g_budget;

void clips_init(void)
{
	if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) >= (1u << 20)) {
		clips_in_psram = true;
		g_budget = 4u << 20; /* 8 MB octal module: leave PSRAM for everything else */
		const size_t free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
		if (free > (64u << 10) && free - (64u << 10) < g_budget) g_budget = free - (64u << 10);
	} else {
		clips_in_psram = false;
		g_budget = 512u << 10; /* no PSRAM: internal RAM keeps its own caps, clips get this small cap */
	}
	sdr_console_printf("radio_host: clips: %s budget %u KB, %d slots\n", clips_in_psram ? "PSRAM" : "DRAM",
			   (unsigned)(g_budget / 1024), CLIP_SLOTS);
}

struct clip *clip_find(const char *id)
{
	for (int i = 0; i < CLIP_SLOTS; i++)
		if (clips[i].used && !strcmp(clips[i].id, id)) return &clips[i];
	return NULL;
}

void clip_drop(struct clip *c)
{
	if (!c || !c->used) return;
	g_used -= c->cap;
	heap_caps_free(c->buf);
	c->buf = NULL;
	c->used = false;
}

/* The used clip that has slept longest, -1 when the table is empty. */
static int clip_lru(void)
{
	int best = -1;
	for (int i = 0; i < CLIP_SLOTS; i++)
		if (clips[i].used && (best < 0 || clips[i].last_use < clips[best].last_use)) best = i;
	return best;
}

struct clip *clip_reserve(const char *id, size_t len, enum clip_fmt fmt, const char *note)
{
	if (!id || !len || len > g_budget || strlen(id) >= CLIP_ID_MAX) return NULL;
	clip_drop(clip_find(id));
	while (g_used + len > g_budget) {
		const int v = clip_lru();
		if (v < 0) return NULL;
		clip_drop(&clips[v]);
	}
	int slot = -1;
	for (int i = 0; i < CLIP_SLOTS; i++)
		if (!clips[i].used) { slot = i; break; }
	if (slot < 0) return NULL;

	size_t caps = MALLOC_CAP_8BIT | (clips_in_psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
	uint8_t *buf = heap_caps_malloc(len, caps);
	if (!buf) buf = heap_caps_malloc(len, MALLOC_CAP_8BIT); /* PSRAM promised but tight: DRAM fallback */
	if (!buf) return NULL;

	struct clip *c = &clips[slot];
	memset(c, 0, sizeof *c);
	c->used = true;
	memcpy(c->id, id, strlen(id));
	c->buf = buf;
	c->cap = len;
	c->fmt = fmt;
	const size_t nn = strlen(note) < CLIP_NOTE_MAX - 1 ? strlen(note) : CLIP_NOTE_MAX - 1;
	memcpy(c->note, note, nn);
	c->last_use = sdr_uptime_ms();
	g_used += len;
	return c;
}

void clip_manifest(const struct clip *c)
{
	sdr_console_printf("CLIP %s len=%u rate=%u fmt=%s crc=%u note=\"%s\"\n", c->id, (unsigned)c->len,
			   (unsigned)c->rate_msps, c->fmt == CLIP_I16 ? "i16" : "u32",
			   (unsigned)c->crc, c->note);
}

uint32_t crc32_upd(uint32_t crc, const void *p, size_t n)
{
	static uint32_t table[256];
	static bool ready;
	if (!ready) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t v = i;
			for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
			table[i] = v;
		}
		ready = true;
	}
	const uint8_t *b = p;
	crc = ~crc;
	while (n--) crc = table[(crc ^ *b++) & 0xff] ^ (crc >> 8);
	return ~crc;
}

int b32_val(char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a';
	if (c >= '2' && c <= '7') return c - '2' + 26;
	return -1;
}
