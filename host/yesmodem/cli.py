from __future__ import annotations
import argparse
from .server import serve

def main():
    parser = argparse.ArgumentParser(prog="yesmodem", description="YesModem local radio console")
    parser.add_argument("--port", default="auto", help="multitool serial device, or auto")
    parser.add_argument("--cell-port", help="optional CellSite serial device")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--http-port", type=int, default=8080)
    args = parser.parse_args()
    serve(args.port, args.host, args.http_port, args.baud, args.cell_port)

if __name__ == "__main__": main()
