/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Named clips (waveform/blob slots) for the radio daemon, per the DAEMON-PROTO "Clips" section: a slot
 * table in PSRAM (DRAM fallback, small cap) with a human-readable CLIP manifest line per clip --
 * Flipper .sub in spirit: manifest plus raw blob, the manifest line is the contract's. */

#ifndef RADIO_HOST_CLIPS_H_
#define RADIO_HOST_CLIPS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { CLIP_SLOTS = 8, CLIP_ID_MAX = 12, CLIP_NOTE_MAX = 48 };

/* fmt: u32 = packed raw radio/DAC words (what the capture banks and the TX banks hold),
 * i16 = host-order interleaved signed 16-bit I/Q samples (what a host waveform file holds). */
enum clip_fmt { CLIP_U32, CLIP_I16 };

struct clip {
	char id[CLIP_ID_MAX];
	uint8_t *buf;
	size_t cap, len;              /* cap = bytes at reserve; len = bytes of content so far */
	uint32_t crc, rate_msps, mhz; /* crc over the content; the rate label MSPS; the carrier it belongs to */
	enum clip_fmt fmt;
	char note[CLIP_NOTE_MAX];
	int64_t last_use;             /* sdr_uptime_ms of the last touch: allocation evicts the LRU */
	bool used;
};

extern struct clip clips[CLIP_SLOTS];
extern bool clips_in_psram;

void clips_init(void);              /* picks the store (PSRAM or DRAM) and the budget; prints it */
struct clip *clip_find(const char *id);
/* A len-byte slot named id: an old clip of the same id is replaced, the least-recently-used clips are
 * evicted until it fits. NULL: -ENOMEM (over budget, nothing evictable) or a bad id. */
struct clip *clip_reserve(const char *id, size_t len, enum clip_fmt fmt, const char *note);
void clip_drop(struct clip *c);
/* Print the contract's manifest line: CLIP <id> len=<n> rate=<m> fmt=<i16|u32> crc=<crc32> note="..." */
void clip_manifest(const struct clip *c);

/* CRC-32, the standard reflected ISO-HDLC one (zlib, PNG): the crc the manifest carries. */
uint32_t crc32_upd(uint32_t crc, const void *p, size_t n);

/* RFC 4648 base32 (no padding in the protocol): the value 0..31 of c, -1 when c is no base32 digit. */
int b32_val(char c);

#endif /* RADIO_HOST_CLIPS_H_ */
