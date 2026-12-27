# Separate ADB cellular workbench

ADB is **not** part of the YesModem firmware or its browser transport. It observes the Android phone and its cellular modem while the ESP32 listens, replays, or transmits.

## Find ADB

Common locations include `$ANDROID_HOME/platform-tools/adb`, `~/Library/Android/sdk/platform-tools/adb` on macOS, and distribution `adb` packages on Linux. `tools/adb_lab.py` can use an explicit `--adb` path.

```sh
python3 tools/adb_lab.py inspect --adb ~/Library/Android/sdk/platform-tools/adb
python3 tools/adb_lab.py fuzz --count 12
```

The tool keeps raw command output in a local private directory and prints a redacted summary. It does not send serial numbers, carrier settings, keys, or storage paths to a web service.

## What “T-Mobile RSA keys” can mean

1. **The ADB host's RSA private key** (`~/.android/adbkey`): authenticates your computer to adbd. This is your key, not T-Mobile's modem key.
2. **Authorized host public keys** on the phone (`/data/misc/adb/adb_keys`): allow your computer to connect; typically not readable by an unprivileged shell.
3. **Android APK signing certificates**: authenticate a carrier/OEM app, not cellular traffic.
4. **Carrier-config public keys/certificates**: used for carrier features, including Wi-Fi/ePDG or IMSI-privacy configuration where present.
5. **SIM/eSIM credentials and modem secure storage**: Ki/OPc, SUCI calculations and operator provisioning. These are protected by the UICC/modem/TEE and normally cannot be read through ordinary ADB shell access.
6. **Operator core-network keys**: not normally stored in the Android filesystem at all.

A locked production phone can expose carrier configuration and signing metadata without exposing a T-Mobile private RSA key. Extraction of protected storage may require root, a bootloader/unlock flow, modem engineering/debug access, or a demonstrated vulnerability. YesModem does not relabel an ADB host key as a carrier private key.

## Reversible reconnaissance and fuzzing

The lab checks ADB state/features, readable telephony/carrier providers, carrier configuration, package signing metadata, and accessible protected paths. Bounded calls to known Binder services can identify unexpected implementations and argument handling. Treat production Binder probing as authorized testing: malformed transactions may return an error, log a warning, or restart a service. The harness preserves device state and does not factory-reset, flash, wipe, or install applications by default.
