"""Flipper-compatible .sub metadata and pulse train preparation."""
from __future__ import annotations
from dataclasses import dataclass
from pathlib import Path

@dataclass
class SubClip:
    frequency: int
    preset: str
    raw: list[int]
    name: str = "YesModem capture"

    def to_sub(self) -> str:
        lines = ["Filetype: Flipper SubGhz RAW File", "Version: 1", f"Frequency: {self.frequency}", f"Preset: {self.preset}", "Protocol: RAW", f"# {self.name}"]
        for i in range(0, len(self.raw), 512): lines.append("RAW_Data: " + " ".join(str(x) for x in self.raw[i:i + 512]))
        return "\n".join(lines) + "\n"

    @classmethod
    def from_sub(cls, text: str):
        values, pulses = {}, []
        for raw in text.splitlines():
            line = raw.strip()
            if not line or line.startswith("#"): continue
            if ":" not in line: continue
            key, value = line.split(":", 1); values[key.strip()] = value.strip()
            if key == "RAW_Data": pulses.extend(int(x, 0) for x in value.split())
        if values.get("Filetype") != "Flipper SubGhz RAW File": raise ValueError("not a Flipper SubGhz RAW file")
        if not pulses or any(x == 0 or abs(x) > 100_000_000 for x in pulses) or len(pulses) > 1_000_000: raise ValueError("invalid RAW_Data")
        return cls(int(values["Frequency"]), values.get("Preset", "FuriHalSubGhzPresetOok650Async"), pulses, values.get("Protocol", "RAW"))

def compress_edges(edges: list[int], tolerance_us: int = 30, min_run_us: int = 50) -> list[int]:
    """Merge tiny timing noise while preserving polarity. Never assumes a known remote protocol."""
    if tolerance_us < 0 or min_run_us < 1: raise ValueError("invalid compression parameters")
    out: list[int] = []
    for edge in edges:
        if edge == 0: raise ValueError("zero edge")
        if out and (out[-1] > 0) == (edge > 0): out[-1] += edge
        else: out.append(edge)
    return out

def sx1262_direct_dio2(frequency_hz: int, edges: list[int]) -> dict:
    """SX1262 GFSK direct DIO2 modulation; one 1 MHz timer toggles the input per signed edge.
    Positive = mark/high, negative = space/low. SetDIO2AsRfSwitchCtrl must be off in direct mode."""
    if not 150_000_000 <= frequency_hz <= 960_000_000: raise ValueError("SX1262 nominal range is 150..960 MHz")
    return {"frequency_hz": frequency_hz, "edges_us": edges, "packet_type": "GFSK", "mode": "TX continuous", "dio": 2, "rf_switch": "external/manual in direct mode"}
