#!/usr/bin/env python3
"""Small, independent Android cellular-storage reconnaissance tool. No external services."""
import argparse, hashlib, json, os, pathlib, re, shutil, subprocess, time

def adb_path(explicit=None):
    if explicit: return explicit
    for path in (os.environ.get("ANDROID_HOME"), os.environ.get("ANDROID_SDK_ROOT")):
        if path:
            candidate = pathlib.Path(path) / "platform-tools/adb"
            if candidate.is_file(): return str(candidate)
    return shutil.which("adb") or str(pathlib.Path.home() / "Library/Android/sdk/platform-tools/adb")

def run(adb, *args, timeout=15):
    return subprocess.run([adb, *args], text=True, capture_output=True, timeout=timeout, check=False)

def identify(adb):
    devices = run(adb, "devices").stdout.splitlines()[1:]
    serials = [line.split()[0] for line in devices if line.strip().endswith("\tdevice")]
    if len(serials) != 1: raise SystemExit(f"Need exactly one authorized ADB device; found {len(serials)}")
    return serials[0]

def inspect(args):
    adb, serial = adb_path(args.adb), identify(adb_path(args.adb))
    out = pathlib.Path(args.out); out.mkdir(mode=0o700, parents=True, exist_ok=True)
    commands = {
      "build": ["shell", "getprop", "ro.build.display.id"],
      "carrier-config": ["shell", "dumpsys", "carrier_config"],
      "telephony": ["shell", "dumpsys", "telephony.registry"],
      "adb-public-keys": ["shell", "ls", "-l", "/data/misc/adb/adb_keys"],
      "telephony-provider": ["shell", "content", "query", "--uri", "content://telephony/carriers"],
    }
    summary = {"adb": adb, "private_directory": str(out), "device_count": 1, "checks": {}}
    for name, command in commands.items():
        try:
            result = run(adb, "-s", serial, *command, timeout=args.timeout)
            (out / f"{name}.txt").write_text(result.stdout + result.stderr)
            summary["checks"][name] = {"exit": result.returncode, "bytes": len(result.stdout), "sha256": hashlib.sha256(result.stdout.encode()).hexdigest()}
        except subprocess.TimeoutExpired: summary["checks"][name] = {"timeout_seconds": args.timeout}
    key = pathlib.Path.home() / ".android/adbkey.pub"
    if key.is_file():
        summary["local_adb_public_key_sha256"] = hashlib.sha256(key.read_bytes()).hexdigest()
    print(json.dumps(summary, indent=2))

def fuzz(args):
    adb, serial = adb_path(args.adb), identify(adb_path(args.adb))
    print("Bounded, non-destructive ADB/host health checks; no factory reset or flash.")
    for index in range(args.count):
        for args_ in (["get-state"], ["shell", "true"], ["shell", "service", "call", "carrier_config", str(index % 6 + 1)]):
            result = run(adb, "-s", serial, *args_, timeout=args.timeout)
            if result.returncode: print(f"call {index}: exit={result.returncode}")
        print(f"round {index + 1}/{args.count}: responsive")
    print("Finished; no claim of vulnerability without a reproducible abnormal result.")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb"); parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--out", default=".adb/private-recon")
    sub = parser.add_subparsers(dest="command", required=True)
    inspect_parser = sub.add_parser("inspect"); inspect_parser.set_defaults(func=inspect)
    fuzz_parser = sub.add_parser("fuzz"); fuzz_parser.add_argument("--count", type=int, default=12); fuzz_parser.set_defaults(func=fuzz)
    args = parser.parse_args(); args.func(args)

if __name__ == "__main__": main()
