/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "sdr_os.h"
#include "esp_wifi.h"

struct wifi_line { char text[1176]; uint32_t sequence; };
int wifi_radio_start(int channel);
int wifi_radio_harvest(int channel, uint32_t milliseconds);
int wifi_radio_scan(void);
int wifi_deauth(const char *ap, const char *client, unsigned count);
void wifi_radio_stop(void);
bool wifi_line_next(struct wifi_line *line, uint32_t timeout_ms);
void wifi_radio_cli(void);
