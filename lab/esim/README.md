# YesModem eSIM research lab

This companion workbench investigates the **phone's active eUICC/eSIM and its carrier credentials**. It is independent of the ESP32 and does not require YesModem firmware, an account, or Internet access.

## What is here

- `KeyProbeActivity.java`: bounded GlobalPlatform/eUICC AID probe. Opens logical channels on the active SIM1 reader and sends SELECT/GET DATA variants, including certificate and security-domain tags.
- `ProbeActivity.java`: phone cell-identity listener and byte/hex helpers.
- `AndroidManifest.xml`, `build.sh`: signed phone-side probe. Keep the same debug signing certificate across updates so access-control comparisons remain meaningful.
- `adb_lab.py`: local carrier-configuration and signed-storage reconnaissance plus bounded Binder health probes.
- `private/`: recommended local-only directory for APDU transcripts, eUICC certificates, key material, and analysis. Never publish raw keys before reviewing them.

## What access has been established

The lab has **ADB shell access to Android's signed/carrier configuration and exposed telephony interfaces**, including APKs, public certificate/provisioning references, RIL controllers, and OMAPI readers. This is not raw filesystem access to every protected store. The eSIM's K/OPc and private RSA/ECC material remain inside the eUICC and must be reached by authorized APDU/provisioning operations or a signing path. No raw T-Mobile private key has been dumped yet, and no eSIM signature has been captured yet.

The signed-storage distinction matters: **accessible to the authorized host is not the same as readable as ordinary files**. The eSIM may offer only controlled reads and cryptographic operations by design.

## Current evidence on the research Pixel

The locked, unrooted phone exposes `SIM1`, `SIM2`, and `eSE1` through Android OMAPI. SIM1 returns a UICC ATR and rejects different AIDs through two distinct paths:

- `Restricted AID is not allowed in UICC terminal` for reserved eUICC identifiers.
- `SecureElement-AccessControlEnforcer access denied: Incorrect path` for GlobalPlatform/security-domain identifiers.

The Pixel also exposes Android's `econtroller` and `euicc_card_controller`, vendor RIL interfaces, and the eUICC `authenticateServer`/`prepareDownload` operations. These are the next bounded paths for finding certificate/profile reads or a signing operation that is not protected by the ordinary app allowlist. No raw T-Mobile private key has been claimed yet.

## What the eSIM credentials can unlock

| Material | What it does | What it does **not** mean |
|---|---|---|
| **K + OPc (Milenage)** | Proves the subscription during LTE/5G AKA; derives CK/IK and session keys for ciphering/integrity, IP data, and potentially voice/SMS | Not a universal T-Mobile master key and not the ADB key |
| **OTA / GlobalPlatform KIC/KIK/KCD or public-key credentials** | Authorizes encrypted/signed SMS-PP or BIP commands, applet/file updates, and carrier provisioning operations | Not every applet accepts the same keyset; read-only probing comes first |
| **eUICC private RSA/ECC key + certificate** | Signs provisioning challenges and proves that eUICC's identity to the correct remote server | Does not by itself grant carrier-core administration or clone the subscription |
| **Carrier/eUICC public certificate chain** | Verifies provisioning servers, packages, and signatures; enables weak-RSA-key research | Public certificates are not the private key |
| **ADB host private/public key pair** | Authorizes this host for Android debugging and local reconnaissance | No direct relationship to LTE AKA, eUICC signing, or T-Mobile's core |

The most valuable outcomes are **recovering K/OPc**, or obtaining a **verifiable signature under the eSIM's protected key**. Either can turn observation into authenticated interaction. Raw private-key extraction is not guaranteed: a secure eSIM is designed to offer signing rather than export.

## Research procedure

1. Inspect the active profile and readers, without changing the selected subscription.
2. Build/install the signed probe and record each AID's exact response class.
3. Send bounded SELECT and GET DATA frames; collect returned certificate/profile objects privately.
4. Probe the standard and vendor RIL/eUICC interfaces for inconsistent authorization or parser behavior.
5. Verify any signing result against its public certificate before describing it as a usable key path.
6. Only after authorization and a separate safety check, test OTA/provisioning operations. Do not erase, rewrite, or switch the production profile during reconnaissance.

Keep private material in `lab/esim/private/` or outside the repository. Public YesModem needs none of these credentials.
