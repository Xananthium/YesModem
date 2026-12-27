/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TOWER_HTTP_H
#define TOWER_HTTP_H

#include <stddef.h>
#include <stdint.h>

/* One phone, one short request at a time. ACKs consume no response queue. */
struct tower_http {
	uint32_t next;
	uint16_t at;
	uint16_t left;
	uint8_t phase;
	uint8_t ack_only;
};

int tower_http_segment(struct tower_http *h, uint8_t *tcp, size_t size,
		       uint32_t pseudo, size_t capacity);
void tower_http_log(const char *event);

#endif
