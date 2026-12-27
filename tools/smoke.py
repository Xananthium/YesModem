#!/usr/bin/env python3
"""Live YesModem smoke test; does not transmit unless --tx is supplied."""
import argparse, time, serial

parser = argparse.ArgumentParser()
parser.add_argument("port")
parser.add_argument("--baud", type=int, default=115200)
parser.add_argument("--tx", action="store_true")
args = parser.parse_args()
commands = ["help", "report", "sx_info", "sx_rssi 433920", "rx_cap 2442 4096", "ble_scan", "wifi_mon 6 2000"]
if args.tx: commands += ["sx_cw 433920 -9", "sx_stop", "jam 2442 50 noise 0"]
with serial.Serial(args.port, args.baud, timeout=.1) as port:
    port.reset_input_buffer()
    for command in commands:
        port.write(command.encode() + b"\n"); port.flush()
        deadline = time.monotonic() + (15 if command.startswith(("sx_raw", "rx_cap", "wifi", "jam")) else 5)
        lines = []
        while time.monotonic() < deadline:
            line = port.readline().decode("utf-8", "replace").strip()
            if line: lines.append(line); print(line, flush=True)
            if line.startswith("RSP "): break
        else: print(f"TIMEOUT: {command}", flush=True)
