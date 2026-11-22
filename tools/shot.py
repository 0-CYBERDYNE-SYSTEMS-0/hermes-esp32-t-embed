#!/usr/bin/env python3
"""Grab the T-Embed's panel over serial and write a PNG.

The device answers SHOT? with "SHOT <w> <h> RGB565 <bytes>" followed by raw
big-endian RGB565 pixels. This writes them out at 1x and 2x so a human can
actually see what the glass shows — no mockup, no browser.

    python3 tools/shot.py --port /dev/cu.usbmodem1101 --out /tmp/panel.png
    python3 tools/shot.py --port ... --command "APP SDR"
"""
from __future__ import annotations

import argparse
import re
import struct
import sys
import time
import zlib

HEADER = re.compile(rb"SHOT (\d+) (\d+) RGB565 (\d+)\n")


def read_exact(port, count: int) -> bytes:
    buf = bytearray()
    deadline = time.time() + 60.0
    while len(buf) < count:
        if time.time() > deadline:
            raise TimeoutError(f"got {len(buf)} of {count} bytes")
        chunk = port.read(count - len(buf))
        if chunk:
            buf.extend(chunk)
    return bytes(buf)


def png_rgb(width: int, height: int, rows: list[bytes]) -> bytes:
    raw = b"".join(b"\x00" + row for row in rows)

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))


def rgb565_to_rgb888(data: bytes) -> list[bytes]:
    """Big-endian RGB565, one row per line, expanded to 8-bit RGB."""
    out = []
    for y in range(len(data) // 640):
        row = bytearray()
        base = y * 640
        for x in range(320):
            hi = data[base + 2 * x]
            lo = data[base + 2 * x + 1]
            v = (hi << 8) | lo
            r = (v >> 11) & 0x1F
            g = (v >> 5) & 0x3F
            b = v & 0x1F
            row += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
        out.append(bytes(row))
    return out


def upscale(rows: list[bytes], factor: int) -> list[bytes]:
    out = []
    for row in rows:
        wide = bytearray()
        for x in range(0, len(row), 3):
            wide += row[x:x + 3] * factor
        for _ in range(factor):
            out.append(bytes(wide))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--command", action="append", default=[],
                    help="serial command to run before the grab (repeatable)")
    ap.add_argument("--wait", type=float, default=0.0,
                    help="seconds to let the screen settle before the grab")
    args = ap.parse_args()

    try:
        import serial  # pyserial ships with the IDF python env
    except ImportError:
        print("pyserial missing: run with the ESP-IDF python", file=sys.stderr)
        return 2

    port = serial.Serial(args.port, args.baud, timeout=0.5)
    try:
        # Opening the CDC port resets a native-USB board; give the launcher time.
        time.sleep(5.0)
        for cmd in args.command:
            port.write(cmd.encode() + b"\n")
            time.sleep(1.5)
        if args.wait:
            time.sleep(args.wait)
        port.reset_input_buffer()
        port.write(b"SHOT?\n")
        line = port.readline()
        while line and not HEADER.match(line):
            line = port.readline()
        match = HEADER.match(line)
        if not match:
            print(f"no SHOT header, last line {line!r}", file=sys.stderr)
            return 1
        width, height, count = (int(g) for g in match.groups())
        payload = read_exact(port, count)
        port.read(1)
    finally:
        port.close()

    rows = rgb565_to_rgb888(payload)
    if len(rows) != height:
        print(f"height mismatch: {len(rows)} rows for {height}", file=sys.stderr)
        return 1
    with open(args.out, "wb") as fh:
        fh.write(png_rgb(width, height, rows))
    big = args.out.rsplit(".", 1)[0] + "@2x.png"
    with open(big, "wb") as fh:
        fh.write(png_rgb(width * 2, height * 2, upscale(rows, 2)))
    print(f"{args.out} ({width}x{height}) and {big}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
