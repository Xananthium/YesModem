# CellSite and cellular-router takeover

**YesModem Airframe** is the S3 radio/control plane; **YesModem CellEngine** handles LTE access and the phone/router-facing packet path. **ChipCell** powers the separate S31 CellSite profile.

YesModem has two complementary firmware profiles behind one host/browser suite:

- **`firmware/`**: sub-GHz record/replay, Wi-Fi monitor/EAPOL/deauth, BLE, raw-SDR capture/replay/noise/echo.
- **`cellsite/`**: the full LTE eNB + mini-EPC. It transmits a 10 MHz band-2 cell at **1960 MHz (EARFCN 900)**, listens at **1880 MHz**, handles PRACH/RRC/NAS, assigns `10.45.0.2`, answers ping and DNS, and serves the payload. Use a second board when running the multitool alongside a cell.

## Payload

`yesmodem.lab` resolves to the tower at `10.45.0.1`. The CellSite packet engine answers DNS/ICMP and TCP/80 locally: no host NAT is needed for the first page. The page can display an instruction, identity/session information, or an installer/callback URL. A browser opens `http://yesmodem.lab/` or `http://10.45.0.1/`.

The local page is not Internet access by itself. For a router to call home after release, give it a **DNS name and HTTP(S) endpoint you control**. Its DNS query and callback reveal the address of its carrier-NAT egress (usually not the modem's private cellular address). Do not publish a private callback token in the public firmware.

## NAS/RRC messages worth implementing/using

| Message | Takeover use | Caution |
|---|---|---|
| **Identity Request (IMSI)** | After a GUTI-based TAU, asks the router for the identity needed to recognize it | Capture before expecting unknown-SIM authentication to succeed |
| **TAU Reject (#15)** | Sends the router searching a different tracking area; creates a controlled reconnection | Temporary service interruption |
| **GUTI Reallocation + short T3412** | Gives the router our temporary identity and makes it check in sooner | A short timer increases signaling; no claim of permanent ownership |
| **RRC Release + redirectedCarrierInfo** | Steers to another LTE frequency or back toward the carrier network | Neighbor frequencies/priorities must be valid for that router |
| **Configuration Update Command** | Updates equivalent/forbidden PLMN lists | Forbidden lists may persist across detach/reboot; test on your own router |
| **Attach Reject (#14 or #15)** | Controlled backoff or cell search | #6/#13 can require a modem/SIM power cycle; don't use casually |
| **NAS SMS-PP class 2 / SIM Toolkit** | Potential UICC applet trigger, browser launch or provisioning | Data routers may not forward SMS to their SIM; carrier applet support is not guaranteed |

## ATM cellular access sequence

1. **Discover** the serving NR/LTE carriers with SDR sweeps and modem/phone observations.
2. **Influence** selection with echo on the serving carrier or a stronger authorized cell, rather than indiscriminate continuous noise.
3. **Capture contact** at PRACH and initial RRC/NAS. Accept every detected preamble and use measured timing advance for a real remote router.
4. **Identify** using Attach/TAU and Identity Request. An unknown commercial SIM may reject a fabricated null security context; identity capture does not require pretending full carrier authentication succeeded.
5. **Serve a payload** over local IP/DNS/HTTP, or use the known test-SIM AKA path for a complete attach.
6. **Redirect/release home** and watch for the router's DNS/HTTP callback at your controlled endpoint to learn its public egress IP.
7. **Continue authorized testing** of the router's exposed management/VPN/application services. Public egress discovery does not itself prove an open admin interface or an ATM transaction path.

For an ATM, the radio is only the access layer: afterward look for its router's management interface, VPN, acquirer connection, and ISO 8583 traffic. Do not approve/decline real money movement without explicit authorization.
