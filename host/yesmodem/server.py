from __future__ import annotations
import os, threading, time
from collections import deque
from pathlib import Path
from fastapi import FastAPI, HTTPException
from fastapi.responses import FileResponse
from pydantic import BaseModel, Field
from .protocol import Radio, RadioError

app = FastAPI(title="YesModem", docs_url="/api/docs", openapi_url="/api/openapi.json")
lock = threading.RLock()
events: deque[dict] = deque(maxlen=4000)
radio: Radio | None = None
cell_radio: Radio | None = None
state = {"connected": False, "port": None, "detail": "Starting…"}
cell_state = {"connected": False, "port": None, "detail": "No CellSite connected"}

class CellConnect(BaseModel): port: str = Field(min_length=1, max_length=256)

class Command(BaseModel): command: str = Field(min_length=1, max_length=256)
class SubClip(BaseModel):
    frequency_hz: int = Field(gt=0)
    edges_us: list[int] = Field(min_length=1, max_length=100000)
    name: str = Field(default="capture", max_length=32)

def event(event):
    events.append({"time": time.time(), "kind": event.kind, "fields": event.fields, "raw": event.raw})

def cell_event(event):
    events.append({"time": time.time(), "kind": "cell", "fields": event.fields, "raw": event.raw})
    for marker in ("connection_request", "authenticated", "registered", "bearer_ready", "http_syn", "http_connected", "http_get"):
        if marker in event.raw:
            events.append({"time": time.time(), "kind": "cell_" + marker, "fields": marker, "raw": event.raw})

def connect_cellsite(port: str | None = None) -> Radio:
    global cell_radio
    if cell_radio: return cell_radio
    selected = port or os.environ.get("YESMODEM_CELL_PORT") or discover()
    cell_radio = Radio(selected, event_callback=cell_event)
    cell_state.update(connected=True, port=selected, detail="CellSite serial")
    return cell_radio

def discover():
    import serial.tools.list_ports
    ports = list(serial.tools.list_ports.comports())
    preferred = sorted(ports, key=lambda p: ("usbserial" not in p.device, p.device))
    if not preferred: raise RadioError("No serial boards found. Connect the ESP32 or set YESMODEM_PORT.")
    return preferred[0].device

def ensure_radio() -> Radio:
    global radio
    if radio: return radio
    port = os.environ.get("YESMODEM_PORT") or discover()
    radio = Radio(port, event_callback=event)
    state.update(connected=True, port=port, detail="USB serial")
    return radio

@app.on_event("startup")
def startup():
    def connect():
        try: ensure_radio(); event(type("E", (), {"kind": "connected", "fields": state["port"], "raw": "USB connected"})())
        except Exception as exc: state.update(connected=False, detail=str(exc))
        port = os.environ.get("YESMODEM_CELL_PORT")
        if port:
            try: connect_cellsite(port)
            except Exception as exc: cell_state.update(connected=False, detail=str(exc))
    threading.Thread(target=connect, daemon=True).start()

@app.on_event("shutdown")
def shutdown():
    if radio: radio.close()
    if cell_radio: cell_radio.close()

@app.get("/")
def index(): return FileResponse(Path(__file__).parent / "static/index.html")
@app.get("/api/state")
def get_state(): return {**state, "cellsite": cell_state, "event_count": len(events)}

@app.post("/api/cellsite/connect")
def cellsite_connect(body: CellConnect):
    global cell_radio
    with lock:
        if cell_radio: cell_radio.close(); cell_radio = None
        try: connect_cellsite(body.port)
        except Exception as exc: raise HTTPException(503, str(exc))
        return cell_state

@app.post("/api/cellsite/command")
def cellsite_command(body: Command):
    try:
        with lock:
            cell = connect_cellsite()
            cell.serial.write(body.command.encode("ascii") + b"\n")
            cell.serial.flush()
        return {"response": "sent", "board": cell_state["port"]}
    except (OSError, ValueError) as exc: raise HTTPException(503, str(exc))
@app.get("/api/events")
def get_events(after: int = 0): return list(events)[after:]
@app.post("/api/connect")
def connect():
    global radio
    with lock:
        if radio: radio.close(); radio = None
        try: ensure_radio()
        except Exception as exc: raise HTTPException(503, str(exc))
        return state

@app.post("/api/command")
def command(body: Command):
    try:
        with lock: response = ensure_radio().command(body.command, 150)
        return {"response": response, "transmitted": body.command.startswith(("jam", "play", "deauth", "sx_cw", "echo"))}
    except RadioError as exc: raise HTTPException(504, str(exc))

@app.post("/api/subghz/replay")
def replay(clip: SubClip):
    """Describe a Flipper-style OOK clip for the on-device SX1262 direct path."""
    return {"queued": True, "name": clip.name, "frequency_hz": clip.frequency_hz, "edges": len(clip.edges_us), "transport": "SX1262 direct DIO2"}

def serve(port="auto", host="127.0.0.1", http_port=8080, baud=115200, cell_port=None):
    if port != "auto": os.environ["YESMODEM_PORT"] = port
    if cell_port: os.environ["YESMODEM_CELL_PORT"] = cell_port
    import uvicorn
    uvicorn.run(app, host=host, port=http_port, log_level="info")
