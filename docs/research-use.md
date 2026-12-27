# Research use and RF responsibility

YesModem is an open-source **research, educational, interoperability, and authorized-security-testing** tool. It is not a certified consumer transmitter, an emergency communications system, or a promise of compatibility with every phone, remote, router, or network.

## Wide open does not mean rule-free

YesModem removes artificial transmit gates from the firmware. There is no mandatory arm sequence, region lock, fixed power ceiling, passive-only mode, cloud approval, or fixed transmission deadline. A reset may transmit. Stop is an emergency control, not a permission ritual.

**You remain responsible for where, when, and how you transmit.** Use frequencies, power levels, antennas, and equipment you are authorized to test. Follow the spectrum, interference, equipment-authorization, and experimental-use rules that apply in your location. A shielded enclosure, attenuators, dummy load, conducted setup, or suitable test environment may be necessary. Cellular experiments can affect nearby phones and radios; deauthentication, replay, and jamming can interrupt service. Do not rely on the firmware to enforce legal compliance or prevent interference.

## Test only with permission

Use YesModem on your own equipment, in a lab, or with the operator's authorization. Capturing a four-way handshake or PMKID does not itself recover a Wi-Fi password. Cell selection, identity exchange, authentication, IP assignment, and web-page delivery are separate milestones; seeing a carrier change is not proof that a phone attached. A commercial SIM may reject the experimental null-security path. Provisioned lab-SIM authentication is the reliable starting point.

Some CellSite configurations broadcast a test PLMN such as `001/01`, rather than emulating a carrier's production core. Keep test identities and keys in your own private configuration. YesModem has no carrier affiliation and does not receive carrier credentials or provide carrier authentication services.

## No warranty or guaranteed safety

This is experimental software and hardware. It is provided without warranty of any kind, to the extent permitted by the accompanying license. You are responsible for backups, RF isolation, suitable power, antenna matching, and avoiding interference or unintended transmissions. Do not use it as your only connection during an important transaction, emergency, safety-critical operation, or production payment flow. Research access to an ATM/router does not authorize changing financial transactions.

**Research use. Respect the spectrum. Do not break laws or networks you do not have permission to test.**
