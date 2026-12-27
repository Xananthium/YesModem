from __future__ import annotations
import base64, binascii, threading, time
from dataclasses import dataclass
from typing import Callable
import serial

@dataclass(frozen=True)
class Event:
    raw: str
    uptime_ms: int
    kind: str
    fields: str

class RadioError(RuntimeError): pass

def encode_chunk(data: bytes) -> str:
    return base64.b32encode(data).decode("ascii").rstrip("=").lower()

def decode_chunk(text: str) -> bytes:
    try: return base64.b32decode(text.strip().upper() + "=" * (-len(text.strip()) % 8), casefold=True)
    except (binascii.Error, ValueError) as exc: raise RadioError("invalid base32 clip chunk") from exc

def parse_event(line: str) -> Event | None:
    if not line.startswith("EVT "): return None
    fields = line[4:].split(",", 2)
    if len(fields) != 3 or not fields[0].isdigit(): return None
    return Event(line, int(fields[0]), fields[1], fields[2])

class Radio:
    """Line protocol with command correlation, events and bounded serialized jobs."""
    def __init__(self, port: str, baud: int = 115200, event_callback: Callable[[Event], None] | None = None):
        self.serial = serial.Serial(port, baud, timeout=.1, write_timeout=3)
        self.events = event_callback
        self._condition = threading.Condition()
        self._responses: list[str] = []
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._read_loop, daemon=True, name="yesmodem-serial")
        self._thread.start()

    def _read_loop(self):
        pending = b""
        while not self._stop.is_set():
            try: pending += self.serial.read(4096)
            except (serial.SerialException, OSError) as exc:
                with self._condition: self._responses.append(f"RSP ERR -5 EIO {exc}"); self._condition.notify_all()
                break
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                line = raw.decode("utf-8", "replace").strip()
                if not line: continue
                event = parse_event(line)
                if event and self.events: self.events(event)
                elif line.startswith("wifi "):
                    if self.events: self.events(Event(line, 0, "wifi", line[5:]))
                elif line.startswith("RSP "):
                    with self._condition: self._responses.append(line); self._condition.notify_all()
                elif self.events: self.events(Event(line, 0, "log", line))

    def command(self, command: str, timeout: float = 120) -> str:
        if "\n" in command or "\r" in command: raise ValueError("command must be one line")
        with self._condition:
            self._responses.clear()
            try: self.serial.write(command.encode("ascii") + b"\n"); self.serial.flush()
            except (serial.SerialException, OSError) as exc: raise RadioError(str(exc)) from exc
            if not self._condition.wait_for(lambda: bool(self._responses), timeout): raise RadioError(f"timeout: {command}")
            return self._responses.pop(0)

    def upload(self, name: str, data: bytes, fmt: str = "u32") -> str:
        self.command(f"clip_put {name} {len(data)} {binascii.crc32(data) & 0xffffffff:#x} {fmt}", 15)
        for offset in range(0, len(data), 450): self.serial.write(encode_chunk(data[offset:offset + 450]).encode() + b"\n")
        self.serial.flush()
        return self.command("clip_list")

    def download(self, name: str) -> bytes:
        # One worker at a time: clip_get uses a leading RSP, chunks, EVT, trailing RSP.
        self.command(f"clip_get {name}", 120)
        chunks: list[bytes] = []
        # The streaming method below is used for large clips without assuming event timing.
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            line = self.serial.readline().decode("ascii", "ignore").strip()
            if not line: continue
            if line.startswith("RSP") and chunks: break
            if line.startswith("EVT") or line.startswith("RSP"): continue
            chunks.append(decode_chunk(line))
        return b"".join(chunks)

    def close(self):
        self._stop.set(); self.serial.close(); self._thread.join(timeout=2)
