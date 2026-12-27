import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).parents[1]))
from fastapi.testclient import TestClient
from yesmodem.server import app

def test_web_console_and_replay():
    client = TestClient(app)
    page = client.get("/")
    assert page.status_code == 200 and "YESMODEM" in page.text
    response = client.post("/api/subghz/replay", json={"name": "lowes", "frequency_hz": 433920000, "edges_us": [400, -800, 400]})
    assert response.status_code == 200
    assert response.json()["transport"] == "SX1262 direct DIO2"

def test_api_rejects_invalid_clip():
    client = TestClient(app)
    response = client.post("/api/subghz/replay", json={"name": "bad", "frequency_hz": 0, "edges_us": []})
    assert response.status_code == 422
