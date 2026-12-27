# Heltec wiring and radio limits

Confirmed for the Heltec WiFi LoRa 32 V3-class board used by YesModem:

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

Some board revisions use octal PSRAM and GPIO33–37; Vext conflicts require the board-specific profile. The known board may boot-loop with PSRAM enabled, so the default profile uses internal RAM for smaller clips. Do not assume every clone has 8 or 16 MB usable PSRAM.

A wideband antenna appropriate for the chosen S3 band is essential. The SX1262 antenna path is separate. Raw TX on licensed cellular frequencies belongs in an authorized lab; low-power experiments near your own test phone are easier to control than wideband high-power jamming.
