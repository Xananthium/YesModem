<div align="center">

# YesModem

### A little radio with no interest in behaving.

**Capture. Replay. Jam. Deauth. Become the cell.**

An independent ESP32 radio suite for **Android, Linux, and the browser**.<br>
One USB cable. No account. No cloud. No permission ritual.

</div>

---

## One suite. Three radio personalities.

```mermaid
flowchart LR
    A[Android / Linux<br>YesModem local console] --> B[Multitool · ESP32-S3<br>SX1262 + Wi-Fi + BLE + raw SDR]
    A --> C[CellSite · ESP32-S3<br>LTE identity + router takeover]
    A --> D[CellSite · ESP32-S31<br>LTE registration + local web page]
    C --> E[Phone / cellular router]
    D --> E
    E --> F[Your payload<br>10.45.0.1 / 172.16.0.1]
```

| Profile | Board | The fun part |
|---|---|---|
| **Multitool** | ESP32-S3 + SX1262 | Sub-GHz capture/replay, Wi-Fi handshakes, targeted deauth, BLE, raw I/Q, noise/echo jamming |
| **CellSite-S3** | ESP32-S3 | Band-2 LTE contact, RRC/NAS, identity discovery, DNS/IP and a local HTML payload |
| **CellSite-S31** | ESP32-S31 N16R16 | ChipCell's single-chip B41 LTE cell: lab-SIM authentication, registration, bearer and HTTP |

Start with one S3 board. Add a second board for a dedicated cell while the multitool keeps working. The S31 profile adds ChipCell's newer-chip, high-throughput LTE engine.

## Start transmitting

Hardware: **Heltec WiFi LoRa 32 V3.2** (ESP32-S3 + SX1262), USB cable, and suitable antennas or a shielded/conducted RF setup.

```sh
# Multitool — ESP-IDF 6.1.x
cd firmware
idf.py -D CONSOLE_UART=1 set-target esp32s3
idf.py -D CONSOLE_UART=1 build flash

# Local console — Android/Termux, Linux, or macOS
cd ../host
python3 -m venv .venv && . .venv/bin/activate
pip install -e .
yesmodem --port /dev/ttyUSB0 --http-port 8080
```

Open **http://127.0.0.1:8080**. On macOS the serial device is usually `/dev/cu.usbserial-*`; on Linux `/dev/ttyUSB*` or `/dev/ttyACM*`. Connect an optional second board through the CellSite panel or `--cell-port` when launching the host.

**TX is wide open from boot.** No arm sequence, region lock, artificial power ceiling, passive-only mode, account, or fixed broadcast deadline. `stop` is an emergency control, not a gate. Use frequencies and equipment you are authorized to test.

## The toolbox

| Tool | What you get |
|---|---|
| **Sub-GHz / Flipper** | RSSI, direct OOK edge capture, Flipper `.sub` import/export, replay, CW, modulated jamming |
| **Lowe's buttons** | Record the actual announcement remote and replay its measured timings at its measured frequency—not a hard-coded store ID |
| **Wi-Fi** | AP scan, monitor mode, EAPOL messages 1–4, PMKID extraction, PCAP export, targeted bidirectional deauth |
| **Raw SDR** | Raw I/Q RX/TX, short captures, noise jamming, store-and-forward echo, sweeps |
| **BLE** | Passive discovery, NimBLE advertising/spoofing |
| **Cellular** | Carrier experiments, full test cell, identity/NAS/RRC steering, local DNS/IP/HTML payload |
| **ADB workbench** | A separate local lab for carrier configuration, signed storage, certificates, and modem behavior—not a YesModem dependency |

### A few commands

```text
sx_rssi 433920
sx_cw 433920 22
sx_raw 433920000 rec 2048 10000
sx_raw 433920000 play 1
wifi_mon 6 60000
deauth aa:bb:cc:dd:ee:ff 11:22:33:44:55:66 3
ble_scan
rx_cap 2510 16380
jam 2442 2000 noise 17
jam 2510 2000 echo 17
stop
```

See the [serial protocol](docs/protocol.md), [hardware guide](docs/hardware.md), and [CellSite/router takeover playbook](docs/router-takeover.md).

## CellSite: your own little network

**CellSite-S3** broadcasts a 10 MHz band-2 test cell at **1960 MHz down / 1880 MHz up**, accepts every advertised random-access preamble, uses measured timing advance, and speaks RRC/NAS. A completed attach assigns **`10.45.0.2`**; the phone can resolve **`yesmodem.lab`**, ping **`10.45.0.1`**, and load the YesModem page over TCP/80. Unknown commercial SIMs may stop at identity or Security Mode Reject; a provisioned lab SIM is the reliable full-attach path.

**CellSite-S31** vendors the complete **[ChipCell](https://github.com/whstudio123/ChipCell)** engine in `cellsite-s31/`: B41, 2500 MHz, 5 MHz TDD, `001/01`, **`172.16.0.1`**. ChipCell's authors demonstrated an iPhone 16 and vivo S17t registering and loading its page. YesModem gives that engine its own payload and an open-ended broadcast. It requires ChipCell's pinned ESP-IDF toolchain and a matching provisioned test SIM; it is not a binary that runs on the S3.

The host displays the evidence rather than hiding it:

```text
connection_request → authenticated → registered
bearer_ready → http_syn → http_connected → http_get
```

## Proof, not promises

- The multitool has run on the connected Heltec S3: real SX1262 RSSI/CW, raw I/Q, BLE advertisements, Wi-Fi management frames, and jamming.
- The S3 CellSite builds and boots on the connected board. The commercial-Pixel attempt is a live experiment; carrier switching alone is not counted as an attach.
- ChipCell's S31 phone registrations and HTTP measurements are **upstream results**, not claimed as new YesModem measurements.
- Eight host/API tests cover the local console, clip codec, `.sub` handling, EAPOL parsing and PCAP generation.
- Direct-OOK capture depends on the SX1262's RF-switch path. Verify a Lowe's remote with a second receiver before relying on replay.

Read the [current status](docs/STATUS.md) for the detailed boundary between measured behavior and work in progress.

## Research use. Respect the spectrum.

YesModem is for **research, education, interoperability, and authorized security testing**. It is not a certified transmitter or a guarantee of compatibility. Wide-open firmware does not exempt anyone from spectrum or interference rules. Use suitable isolation, antennas, power, and permission; test your own equipment; follow local law; do not rely on it for emergencies or important transactions.

**Do not break laws. Do not interrupt networks you do not have permission to test.** The full practical disclaimer is in [Research use and RF responsibility](docs/research-use.md).

## Built to stand alone

YesModem has its own console, firmware profiles, protocol, radio integration, and identity. **ChipCell is the featured CellSite upstream**, vendored with its license and source notices. See [NOTICE.md](NOTICE.md) for ChipCell and the other source/license history. AGPL-3.0-or-later; no affiliation with Flipper Devices, Lowe's, T-Mobile, Espressif, or Semtech.
