"""PCAP writer and WPA/WPA2 EAPOL/PMKID indexing without libpcap/Scapy."""
from __future__ import annotations
import struct
from dataclasses import dataclass, field
from pathlib import Path

@dataclass
class Handshake:
    ap: str
    client: str
    messages: set[int] = field(default_factory=set)
    anonce: bytes | None = None
    snonce: bytes | None = None
    mic: bytes | None = None
    pmkid: bytes | None = None

    @property
    def complete(self): return self.messages >= {1, 2} and self.anonce is not None and self.snonce is not None and self.mic is not None

class WifiCapture:
    def __init__(self): self.handshakes: dict[tuple[str, str], Handshake] = {}
    def add_frame(self, frame: bytes):
        if len(frame) < 32: return None
        fc = int.from_bytes(frame[:2], "little")
        if (fc >> 2) & 3 != 2: return None
        header = 24 + (2 if (fc >> 4) & 8 else 0) + (6 if fc & 0x300 == 0x300 else 0)
        if header + 10 > len(frame) or frame[header:header + 8] != bytes.fromhex("aaaa03000000888e") or frame[header + 9] != 3: return None
        ap, client = frame[16:22].hex(":"), frame[10:16].hex(":")
        if fc & 0x100: ap, client = client, ap
        hs = self.handshakes.setdefault((ap, client), Handshake(ap, client))
        key = frame[header + 10:]
        if len(key) < 95: return hs
        info = int.from_bytes(key[5:7], "big"); nonce = key[17:49]; mic = key[81:97]
        install, ack, mic_set, secure = bool(info & 0x40), bool(info & 0x80), bool(info & 0x100), bool(info & 0x200)
        message = 1 if ack and not mic_set else 2 if not ack and mic_set and not secure else 3 if ack and mic_set and install else 4 if not ack and mic_set and secure else None
        if message: hs.messages.add(message)
        if ack and any(nonce): hs.anonce = nonce
        if not ack and any(nonce): hs.snonce = nonce
        if mic_set and any(mic): hs.mic = mic
        data_len = int.from_bytes(key[97:99], "big") if len(key) >= 99 else 0
        data = key[99:99 + data_len]
        if b"\xdd\x14\x00\x0f\xac\x04" in data:
            pos = data.index(b"\xdd\x14\x00\x0f\xac\x04") + 6; hs.pmkid = data[pos:pos + 16]
        return hs

def write_pcap(path: str | Path, frames: list[bytes]):
    with Path(path).open("wb") as f:
        f.write(struct.pack("<IHHIIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, 105))
        for index, frame in enumerate(frames): f.write(struct.pack("<IIII", index, 0, len(frame), len(frame))); f.write(frame)

def frame_from_serial(line: str) -> bytes | None:
    fields = line.split()
    if not fields or fields[0] != "wifi": return None
    try: return bytes.fromhex(fields[-1])
    except ValueError: return None
