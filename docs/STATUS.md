# Verification status

| Component | Check |
|---|---|
| Host unit tests | **8 passed**: base32, event parsing, Flipper `.sub`, edge compression, EAPOL 1/2 extraction, PCAP, web replay/API validation |
| ESP-IDF build | Integrated ESP32-S3 + Wi-Fi + NimBLE + raw SDR, ~839 KB application; linker asserts all three fixed radio banks are clear |
| Existing NOMODEM SDR | RX, DAC-bank TX, noise/echo and frequency tuning carried into YesModem |
| SX1262 | Live `chip=1`, 433.92 MHz RSSI, **−9 dBm TX carrier on/off**; direct-OOK is newly integrated |
| Live board | `help`, `report`, `sx_info`, `sx_rssi`, 4096-word raw I/Q capture, BLE discovery, Wi-Fi monitor and 50 ms raw jam responded |
| Wi-Fi capture | Real channel-6 beacon and probe-response frames received; bounded monitor buffers avoid queue allocation failure |
| BLE/Wi-Fi transition | Final hardware sequence `ble_scan → wifi_mon → ble_scan`: real BLE advertisements, Wi-Fi allocated both receive buffers and captured frames, BLE restarted successfully |
| First-use SX1262 | `sx_rssi`, `sx_cw`, `sx_stop` initialize the radio automatically; no `sx_info` prerequisite |
| ADB phone | Pixel 10a, Android 17, locked production build; carrier config/public references readable; no root; private modem/SIM key extraction requires privileged access |
| Web server | Local FastAPI console; UI and `/api/state` return 200; 8-test suite includes replay endpoint |
| CellSite-S3 | Independent Airframe/CellEngine component tree; band-2 beacon verified on the connected board; measured timing advance, all advertised preambles, DNS `yesmodem.lab`, and local TCP/80 payload integrated |
| CellSite-S31 | Complete ChipCell clone vendored with its registration/bearer/HTTP engine and source notices; YesModem payload and open-ended broadcast configured |
| Pixel 10a experiment | Initial quiet-cell run transmitted but the no-PSRAM fallback disabled full attach setup. Follow-up uses QIO flash + octal PSRAM at 40 MHz and the 16 MB clone's measured 12-cycle read latency; close-range echo/reselection test is the next evidence point |
| Research presentation | Independent YesModem identity and architecture, ChipCell featured credit, authorized-research and spectrum-responsibility disclaimer; no public remote yet |

## Direct-mode caveat

The Heltec board connects DIO2 to its RF switch. A direct-GFSK OOK stream needs that switch deliberately configured for TX while a second ESP32 GPIO supplies the modulation input, or an equivalent external switch path. The driver exposes this new path; validate against a second receiver before calling a particular Lowe's remote replay proven.

## Separate ADB workbench

The public tool and documentation distinguish host ADB RSA authentication, phone authorized-host public keys, APK signing certificates, carrier public-key configuration, and protected SIM/modem/core credentials. No private phone identifier or carrier secret is published.
