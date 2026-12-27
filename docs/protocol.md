# Radio protocol

USB-UART: 115200 8N1 on the Heltec console (GPIO43 TX / GPIO44 RX). Native USB-Serial/JTAG is supported by the default build.

Commands are UTF-8/ASCII lines. `RSP OK` ends a successful command; `RSP ERR -<errno> <name>` ends an error. Events can arrive between commands: `EVT <uptime_ms>,<type>,<fields>`. Wi-Fi frame lines are `wifi <channel> <type> <src> <dst> <rssi> <length> [eapol!] <hex>`.

## SDR

- `set_freq <MHz>`, `get_freq`, `set_rate <16|40|80>`
- `rx_cap <MHz> <words>`: capture into a named clip
- `clip_put <id> <bytes> <crc32> [u32|i16]`, then lowercase RFC4648 base32 lines
- `clip_get <id> [offset] [length]`, `clip_list`, `clip_del <id>`
- `play <id> [once|loop <seconds>] [gain <index>]`
- `jam <MHz> <milliseconds> <noise|echo> [gain]`
- `jam_sweep <start> <stop> <step-MHz> <dwell-ms>`
- `echo_run <MHz> <milliseconds> [duty-percent]`
- `init_sweep <start> <stop> <step-MHz> <dwell-ms>`, `sweep_run [passes]`

RX words pack Q[9:0] | I[19:10]; TX packs I[9:0] | Q[19:10]. No maximum-frequency software gate: out-of-window PLL status is returned after hardware tuning.

## SX1262

- `sx_info`
- `sx_rssi <kHz>`
- `sx_cw <kHz> <dBm>`
- `sx_stop`
- `sx_raw <frequency-Hz> rec [max-edges] [timeout-ms]`: capture demodulated edges into the on-device RAW buffer; output is `SUB`/`RAW` lines.
- `sx_raw <frequency-Hz> play [repeat]`: replay those signed microsecond timings through the direct modulation path. Positive is mark, negative is space. Designed for Flipper RAW `.sub` files. See hardware notes for direct-mode RF-switch configuration.

## Wi-Fi / BLE

- `wifi_scan`
- `wifi_mon <channel> <milliseconds>`: management frames and EAPOL-Key data
- `deauth <AP-MAC> <client-MAC> [bursts]`: both directions, reason 2
- `ble_scan [seconds]`: passive advertisement events

`stop` cancels the current job. There is no transmit enable prerequisite.
