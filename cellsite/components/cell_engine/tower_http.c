/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "tower_http.h"

#include <stdio.h>
#include <string.h>

/* A self-contained payload: the phone needs no Internet, DNS forwarder or host. */
static const char response[] =
	"HTTP/1.0 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
	"<!doctype html><meta name=viewport content=\"width=device-width\">"
	"<title>YesModem CellSite</title><h1>Welcome to YesModem.</h1>"
	"<p>This page came over LTE from an ESP32-S3.</p>"
	"<p>Your phone is attached. The radio is wide open.</p>"
	"<p><a href=\"http://10.45.0.1/\">YesModem CellSite</a></p>";

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static unsigned checksum(const uint8_t *p, size_t size, uint32_t sum)
{
	for (; size > 1; p += 2, size -= 2) sum += (unsigned)p[0] << 8 | p[1];
	if (size) sum += (uint32_t)p[0] << 8;
	while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
	return ~sum & 0xffffU;
}

void tower_http_log(const char *event)
{
	printf("YesModem CellSite event=%s\n", event);
}

/* tcp points at the header; the source and destination have not yet swapped.
 * A SYN, a short GET, a retransmission and the remaining response chunks fit
 * the existing bearer queue without lwIP or a second task. */
int tower_http_segment(struct tower_http *h, uint8_t *tcp, size_t size,
		       uint32_t pseudo, size_t capacity)
{
	enum { header = 20, syn = 2, ack = 16, fin = 1 };
	if (size < header || (tcp[12] >> 4) != 5 || tcp[13] & 4) return 0;
	const uint32_t seq = be32(tcp + 4), acknowledged = be32(tcp + 8);
	const size_t payload = size - header;
	uint8_t *out = tcp + header;
	size_t n = 0;
	h->ack_only = 0;

	if (!h->phase) {
		if (!(tcp[13] & syn)) return 0;
		h->next = seq + 1U;
		h->at = 1; /* Server ISN 0, SYN consumes one sequence number. */
		h->phase = 1;
		h->at = h->left = 0;
		h->ack_only = 0;
		tower_http_log("http_syn");
	} else if (h->phase == 1) {
		if (!(tcp[13] & ack) || acknowledged != h->next || seq != h->next || payload) return -1;
		h->phase = 2;
		h->next++;
		tower_http_log("http_connected");
		h->ack_only = 1;
	} else if (h->phase == 2) {
		if (!(tcp[13] & ack) || acknowledged != h->next || seq + 1U != h->next ||
		    payload < 4 || memcmp(out, "GET ", 4)) return -1;
		h->phase = 3;
		h->next = seq + (uint32_t)payload;
		tower_http_log("http_get");
	} else if (h->phase == 3) {
		if (!(tcp[13] & ack) || seq != h->next || payload ||
		    acknowledged - h->at > h->left) return -1;
		h->left -= (uint16_t)(acknowledged - h->at);
		h->at = ack;
		h->ack_only = 1;
	}

	put32(tcp + 4, h->next);
	put32(tcp + 8, h->at);
	tcp[12] = 5 << 4;
	tcp[13] = ack | (h->phase == 1 ? syn : 0);
	tcp[16] = tcp[17] = 0;
	if (h->phase == 3 && h->left && capacity >= header + 96) {
		const size_t room = capacity - header, left = sizeof(response) - 1 - h->left;
		n = left < room ? left : room;
		memcpy(out, response + sizeof(response) - 1 - h->left, n);
		h->at += (uint32_t)n;
		h->left -= (uint16_t)n;
		if (!h->left) tcp[13] |= fin;
		h->ack_only = 0;
	}
	if (h->ack_only) return 1;
	const size_t total = header + n;
	tcp[16] = tcp[17] = 0;
	const unsigned sum = checksum(tcp, total, pseudo - (uint32_t)size + (uint32_t)total);
	tcp[16] = (uint8_t)(sum >> 8); tcp[17] = (uint8_t)sum;
	return (int)total;
}
