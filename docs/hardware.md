# Heltec WiFi LoRa 32 V3.2 wiring and radio limits

Confirmed for the **Heltec WiFi LoRa 32 V3.2** used by YesModem. The SX1262 is independent of the S3's Wi-Fi/BLE/raw-SDR modem, but the module's memory bus and Vext wiring must be considered together:

| SX1262 | ESP32-S3 GPIO |
|---|---:|
| NSS/CS | 8 |
| SCK | 9 |
| MOSI | 10 |
| MISO | 11 |
| RESET | 12 |
| BUSY | 13 |
| DIO1 | 14 |
| Vext (active low) | 36 |

DIO3 supplies a **1.8 V TCXO**. DIO2 normally drives the board RF switch. In direct-asynchronous OOK mode, DIO2 is the modulation input; the RF switch must be configured for that mode instead of left in its normal automatic state. Direct OOK is a new YesModem path, not something implied by RSSI/CW support.

The USB-UART console is GPIO43 TX / GPIO44 RX. Build with `-D CONSOLE_UART=1`. Native USB-Serial/JTAG builds omit that flag.

Some V3.2 modules expose **16 MB octal PSRAM** and use GPIO33–37; Vext conflicts require this board-specific profile. The measured module reports vendor `0x1c`, density `0x05` (128 Mbit), and 12-cycle variable read latency. It follows the documented shared-MSPI failure mode: identification/mapping can pass while the first cached data access stalls. YesModem tests QIO flash, the shared-clock idle drain, and conservative timing rather than silently dropping PSRAM features. See Espressif's [external-RAM guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-guides/external-ram.html) and [issue #18806](https://github.com/espressif/esp-idf/issues/18806).

A wideband antenna appropriate for the chosen S3 band is essential. The SX1262 antenna path is separate. Raw TX on licensed cellular frequencies belongs in an authorized lab; low-power experiments near your own test phone are easier to control than wideband high-power jamming.
