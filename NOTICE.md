# YesModem sources and credits

YesModem combines original integration work with code and ideas from these projects:

- **[ESP32 radio research lineage](https://github.com/jonathanmuller/NoModem)** (license history only): portions of the S3 raw SDR, LTE PHY/security, and mini-EPC implementation carry the original AGPL-3.0-or-later license. These are implementation foundations, not the YesModem product name or a visual/branding relationship.
- **[ChipCell](https://github.com/whstudio123/ChipCell)**: the cloned CellSite implementation, vendored at commit `7e934e4a6901b243a9d4ccabe1f371c827599d0b` in `cellsite-s31/`. Its single-chip ESP32-S31 LTE random-access, registration, bearer, and lwIP HTTP implementation provides YesModem's CellSite-S31 profile. ChipCell uses GPL-3.0-or-later and is compatible with YesModem's overall AGPL-3.0-or-later distribution. See its own `README.md` and `NOTICE.md` for waveform, ESP-SDR, and srsRAN attribution.
- **[ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr)**: raw ESP32 Wi-Fi radio receive/transmit foundations, GPL-3.0-or-later.
- **srsRAN 4G**, **Onomondo UICC**, **ESP-DSP**, **ESP-IDF**, **NimBLE**, and **lwIP**: respective upstream source notices and licenses remain with their vendored source or SDK dependencies.

The YesModem name, local FastAPI console, SX1262 record/replay integration, Wi-Fi capture controls, ADB workbench, CellSite-S3 payload work, and suite integration are not affiliated with Flipper Devices, Lowe's, T-Mobile, Espressif, Semtech, or the upstream projects. All trademarks belong to their owners.
