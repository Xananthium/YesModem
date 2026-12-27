/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* NimBLE passive advertisement discovery. TX spoofing uses the same controller; raw 2.4 GHz jobs
 * pause it when the shared SDR needs the front end. */
#include "ble_radio.h"
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include "esp_log.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "services/gap/ble_svc_gap.h"
#include "sdr_os.h"
#include "esp_wifi.h"

static bool running;
static bool paused_by_wifi;
static int ble_event(struct ble_gap_event *event, void *arg)
{
  (void)arg;
  if (event->type != BLE_GAP_EVENT_DISC) return 0;
  const struct ble_gap_disc_desc *d = &event->disc;
  char payload[62]; unsigned n = d->length_data > 31 ? 31 : d->length_data;
  for (unsigned i = 0; i < n; i++) sprintf(payload + i * 2, "%02x", d->data[i]);
  payload[n * 2] = 0;
  sdr_console_printf("EVT ble,%02x:%02x:%02x:%02x:%02x:%02x,%d,%u,%s\n",
    d->addr.val[5], d->addr.val[4], d->addr.val[3], d->addr.val[2], d->addr.val[1], d->addr.val[0], d->rssi, d->event_type, payload);
  return 0;
}

static void ble_scan(void)
{
  struct ble_gap_disc_params params = {.passive = 1, .filter_duplicates = 0};
  if (ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params, ble_event, NULL) != 0)
    sdr_console_printf("EVT ble_error,scan_start\n");
}
static void ble_sync(void) { ble_scan(); }
static void ble_reset(int reason) { sdr_console_printf("EVT ble_reset,%d\n", reason); }
static void ble_task(void *arg) { (void)arg; nimble_port_run(); nimble_port_freertos_deinit(); }

int ble_radio_start(uint32_t seconds)
{
  (void)seconds;
  if (running) {
    if (paused_by_wifi) { ble_scan(); paused_by_wifi = false; }
    return 0;
  }
  int rc = nimble_port_init();
  if (rc != 0) return -EIO;
  ble_hs_cfg.sync_cb = ble_sync; ble_hs_cfg.reset_cb = ble_reset;
  /* Observer/broadcaster-only builds need no local GAP/GATT service. */
  nimble_port_freertos_init(ble_task);
  running = true;
  return 0;
}

void ble_radio_pause(void)
{
  if (!running) return;
  if (nimble_port_stop() == 0) nimble_port_deinit();
  paused_by_wifi = true;
  running = false;
  vTaskDelay(pdMS_TO_TICKS(100));
}

void ble_radio_stop(void)
{
  if (!running) return;
  if (nimble_port_stop() == 0) nimble_port_deinit();
  running = false;
}
