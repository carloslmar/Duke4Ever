#!/usr/bin/env python3
"""Relay gamepad packets from the Windows PadBridge.ps1 (TCP) into the padshim FIFO.

Packets are 20 bytes: <II6h = magic "PAD1", button bits (SDL controller button
order), 6 axes (SDL controller axis order). Disconnects send a neutral packet.
"""
import os
import socket
import struct
import sys

PKT = 20
NEUTRAL = struct.pack("<II6h", 0x31444150, 0, 0, 0, 0, 0, 0, 0)


def main():
    fifo, port = sys.argv[1], int(sys.argv[2])
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))  # WSL2 localhost forwarding makes this reachable from Windows
    srv.listen(1)
    out = os.open(fifo, os.O_WRONLY)  # blocks until the game's shim opens it
    print(f"[padrelay] listening on {port}", file=sys.stderr, flush=True)
    while True:
        conn, _ = srv.accept()
        print("[padrelay] Windows pad bridge connected", file=sys.stderr, flush=True)
        buf = b""
        with conn:
            while True:
                data = conn.recv(4096)
                if not data:
                    break
                buf += data
                n = len(buf) // PKT * PKT
                if n:
                    # Only the newest state matters.
                    os.write(out, buf[n - PKT:n])
                    buf = buf[n:]
        os.write(out, NEUTRAL)


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, BrokenPipeError):
        pass
