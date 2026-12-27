# YesModem

**An ESP32 radio multitool. Wide open, functional, and built to transmit.**

Turn an **ESP32-S3 + SX1262** board into a Flipper-like radio companion for Android and Linux: record/replay sub-GHz remotes, capture Wi-Fi handshakes, deauthenticate your own networks, scan BLE, jam carriers, and explore cellular signals with raw I/Q.

The NOMODEM experiments proved that the ESP32-S3's Wi-Fi modem can be driven as a software-defined radio. YesModem puts that driver and the Heltec board's sub-GHz radio behind one local web console.

## Start here

Hardware: **Heltec WiFi LoRa 32 V3** (ESP32-S3 + SX1262), USB cable, suitable antennas. Other ESP32-S3 boards can use the SDR; an external SX1262 adds sub-GHz.

```sh
# Firmware, with ESP-IDF 6.1.x installed and export.sh sourced
cd firmware
idf.py -D CONSOLE_UART=1 set-target esp32s3
idf.py -D CONSOLE_UART=1 build flash

# Local browser server, Android Linux/Termux or any Linux machine
cd ../host
python3 -m venv .venv && . .venv/bin/activate
pip install -e .
yesmodem --port /dev/ttyUSB0 --http-port 8080
```

Open **http://127.0.0.1:8080**. For another device on the local network, use `--host 0.0.0.0` and the Linux machine's address. No account, cloud relay, mobile app, or internet connection is needed. The Python host works on Linux, macOS, and Android/Termux; a Linux host can serve the page to an Android phone on the same LAN.

On macOS the USB-UART port is typically `/dev/cu.usbserial-*`; on Linux `/dev/ttyUSB*` or `/dev/ttyACM*`. The current Heltec console runs at **115200 baud**.

## The radio toolbox

| Tool | Hardware | What it does |
|---|---|---|
| **Sub-GHz** | SX1262 | RSSI, GFSK/LoRa, direct OOK timing capture, `.sub` files, replay, continuous-wave and modulated jamming |
| **Wi-Fi** | ESP32-S3 | AP scan, promiscuous monitor, EAPOL 4-way capture, PMKID indexing, PCAP export, bidirectional deauth |
| **Raw SDR** | ESP32-S3 Wi-Fi modem | Raw I/Q RX and DAC-bank TX, short clips, capture-and-echo, noise jam, frequency sweeps |
| **BLE** | ESP32-S3 | Passive advertisement discovery; advertising/spoofing through NimBLE |
| **Cellular RF lab** | Raw SDR + separate phone | LTE/NR listening, TX waveforms, serving-carrier echo experiments, phone/modem observation over ADB |
| **NFC / 125 kHz RFID** | Optional front ends | PN532/RC522 and a 125 kHz reader/writer; there is no NFC coil on a stock ESP32 |

### Lowe's announcement buttons

Many store assistance/announcement buttons use a simple sub-GHz OOK/ASK transmission. **Record the actual button**, save the timings, and replay them at the measured frequency—no manufacturer cloud or hard-coded remote ID required. The SX1262's direct DIO2 GFSK mode can approximate OOK by switching its modulation input. Use a suitable antenna and begin at low power. Different stores and generations of equipment vary: YesModem records the signal rather than claiming every Lowe's system is identical.

**TX starts on command, from boot. No arm ritual, region lock, artificial power ceiling, or permission window.** `stop` is the emergency control. Transmit only on frequencies and equipment you are authorized to use; nearby receivers can be affected.

## Host API

The serial line protocol is intentionally simple. One command produces `RSP OK`/`RSP ERR`; asynchronous results are `EVT <uptime-ms>,<type>,<fields>`.

```text
help
sx_info
sx_rssi 433920
sx_cw 433920 22
sx_stop
wifi_scan
wifi_mon 6 60000
deauth aa:bb:cc:dd:ee:ff 11:22:33:44:55:66 3
ble_scan
set_rate 40
rx_cap 2510 16380
clip_get cap1
jam 2442 2000 noise 17
jam 2510 2000 echo 17
init_sweep 2402 2480 1 25
sweep_run
stop
```

`clip_put`/`clip_get` transfer CRC32-protected base32 blobs. Host tools convert Flipper `.sub` files and Wi-Fi captures without needing Scapy or libpcap. See [protocol](docs/protocol.md), [hardware](docs/hardware.md), and [ADB workbench](docs/adb-workbench.md).

## Important hardware truths

- The **SX1262 handles 150–960 MHz**, not the entire Flipper frequency universe. 315/390/433/868/915 MHz depend on board filtering and antenna.
- The ESP32-S3 raw SDR is most useful around **1.84–2.78 GHz**; it is an experimental front end, not a calibrated wideband spectrum analyzer. Its 40 MS/s I/Q is processed on the board, not streamed continuously over full-speed USB.
- The S3's Wi-Fi, BLE, and raw SDR **share one radio**: jobs are serialized. The SX1262 is independent.
- This is **half duplex**, not simultaneous full-band RX/TX. Echo replay is store-and-forward, not bit-level replacement.
- WPA/WPA2 capture observes authentication; it does not magically recover a password. PMKID and handshake material can be exported for your own offline audit. PMF-protected management frames may ignore unprotected deauth.
- BLE advertisements can be discovered and spoofed; arbitrary BLE connections/GATT operations use the normal NimBLE controller.
- ADB is a **separate cellular-hacking workbench**. YesModem needs neither a phone nor ADB. Carrier RSA material, APK signatures, ADB host keys, and SIM authentication keys are different things.

## Status

The ESP-SDR RX/TX path, SX1262 RSSI/CW, and targeted Wi-Fi monitor/deauth derive from tested NOMODEM experiments. The integrated YesModem image and host have their own build/tests; each newly integrated command is verified on hardware before being described as proven. SX1262 direct-OOK capture/replay is the principal new driver surface. NFC, 125 kHz RFID, and continuous full-band cellular operation require the stated extra hardware or additional implementation—not marketing claims.

## License

AGPL-3.0-or-later. Based on NOMODEM and ESPARGOS esp-sdr; see `firmware/third_party/esp-sdr/` and source SPDX headers. No affiliation with Flipper Devices, Lowe's, T-Mobile, Espressif, or Semtech.
