/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include <stdint.h>
int ble_radio_start(uint32_t seconds);
void ble_radio_stop(void);
void ble_radio_pause(void);
