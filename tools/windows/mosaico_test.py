#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ESP-Mosaico LE Audio Player: Windows hardware-test helper.

One script for the whole bench flow:
  1. install dependencies (esptool / pyserial) if missing
  2. auto-detect the COM port (Espressif USB VID 0x303A first)
  3. flash bootloader / partition table / app with esptool
  4. show + save the serial log
  5. capture screenshots (single / sequence) over the serial
     console ("shot" / "shotseq" commands in the firmware) and
     save them as PNG files for README/GIF material

Usage (double-click mosaico_test.bat for an interactive menu, or):
  python mosaico_test.py flash [--port COM5]
  python mosaico_test.py monitor [--port COM5] [--seconds 60]
  python mosaico_test.py shot [--port COM5] [--scale 1|2] [--out DIR]
  python mosaico_test.py shotseq [--port COM5] [--count 30]
                                 [--interval-ms 500] [--scale 2]
                                 [--out DIR]
  python mosaico_test.py all        flash -> monitor -> shot

Firmware binaries are read from ../../build (the idf.py build
output) by default; override with --build-dir. Flash offsets come
from build/flash_args when present, else the project defaults
(bootloader 0x2000, partition table 0x8000, app 0x10000).

Screenshot framing (firmware side: main/screenshot.c):
  <<<MOSAICO_SHOT_BEGIN seq=<i> w=<w> h=<h> fmt=rgb565le
      bytes=<n> crc32=<8 hex>>>>
  <base64 RGB565 little-endian pixels>
  <<<MOSAICO_SHOT_END seq=<i>>>>
"""

import argparse
import base64
import binascii
import os
import re
import struct
import subprocess
import sys
import time
import zlib
from datetime import datetime
from pathlib import Path

ESPRESSIF_VID = 0x303A
DEFAULT_BAUD = 115200
SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_DIR = SCRIPT_DIR.parent.parent
DEFAULT_BUILD_DIR = PROJECT_DIR / "build"
DEFAULT_OUT_DIR = PROJECT_DIR / "docs" / "readme-gif"

BEGIN_RE = re.compile(
    r"<<<MOSAICO_SHOT_BEGIN seq=(\d+) w=(\d+) h=(\d+) fmt=(\S+) "
    r"bytes=(\d+) crc32=([0-9a-fA-F]{8})>>>"
)
END_RE = re.compile(r"<<<MOSAICO_SHOT_END seq=(\d+)>>>")


# ------------------------------------------------------------------
# dependencies / port detection
# ------------------------------------------------------------------

def ensure_deps(need_esptool=True):
    """Import pyserial (and check esptool); pip-install if missing."""
    missing = []
    try:
        import serial  # noqa: F401
    except ImportError:
        missing.append("pyserial")
    if need_esptool:
        try:
            import esptool  # noqa: F401
        except ImportError:
            missing.append("esptool")
    if missing:
        print(f"Installing missing packages: {', '.join(missing)} ...")
        subprocess.check_call(
            [sys.executable, "-m", "pip", "install", "--user", *missing]
        )
    import serial  # noqa: F401  (now importable)


def list_candidate_ports():
    """Serial ports, Espressif VID first."""
    from serial.tools import list_ports

    ports = list(list_ports.comports())
    ports.sort(key=lambda p: (p.vid != ESPRESSIF_VID, p.device))
    return ports


def choose_port(requested=None):
    if requested:
        return requested
    ports = list_candidate_ports()
    if not ports:
        raise SystemExit(
            "No serial port found. Connect the Mosaico by USB and retry."
        )
    esp_ports = [p for p in ports if p.vid == ESPRESSIF_VID]
    if len(esp_ports) == 1 and len(ports) == 1:
        print(f"Using port {esp_ports[0].device} "
              f"({esp_ports[0].description})")
        return esp_ports[0].device
    if len(ports) == 1:
        print(f"Using port {ports[0].device} ({ports[0].description})")
        return ports[0].device
    print("Multiple serial ports found:")
    for i, p in enumerate(ports):
        mark = "  <- Espressif" if p.vid == ESPRESSIF_VID else ""
        vidpid = (f" VID:PID={p.vid:04X}:{p.pid:04X}"
                  if p.vid is not None else "")
        print(f"  [{i}] {p.device}  {p.description}{vidpid}{mark}")
    print("Or type a port name directly (e.g. COM12).")
    while True:
        sel = input("Select port number: ").strip()
        if sel.isdigit() and int(sel) < len(ports):
            return ports[int(sel)].device
        if sel.upper().startswith("COM") and sel[3:].isdigit():
            return sel.upper()
        print("Invalid selection.")


# ------------------------------------------------------------------
# flashing
# ------------------------------------------------------------------

def flash_plan(build_dir):
    """Return (esptool flash args list, [(offset, path), ...]).

    Parses build/flash_args (written by idf.py) when present so the
    offsets/mode/freq/size always match the build; falls back to
    this project's known layout.
    """
    build_dir = Path(build_dir)
    flash_args = build_dir / "flash_args"
    if flash_args.is_file():
        tokens = flash_args.read_text().split()
        opts, pairs = [], []
        i = 0
        while i < len(tokens):
            tok = tokens[i]
            if tok.startswith("--"):
                opts += [tok, tokens[i + 1]]
                i += 2
            else:
                pairs.append((tok, build_dir / tokens[i + 1]))
                i += 2
        return opts, pairs
    pairs = [
        ("0x2000", build_dir / "bootloader" / "bootloader.bin"),
        ("0x8000", build_dir / "partition_table" / "partition-table.bin"),
        ("0x10000", build_dir / "esp_mosaico_le_audio_player.bin"),
    ]
    return ["--flash-mode", "dio", "--flash-freq", "80m",
            "--flash-size", "16MB"], pairs


def do_flash(port, build_dir):
    opts, pairs = flash_plan(build_dir)
    for offset, path in pairs:
        if not path.is_file():
            raise SystemExit(
                f"Firmware file not found: {path}\n"
                "Build first (idf.py build) or pass --build-dir."
            )
        print(f"  {offset}: {path} ({path.stat().st_size} bytes)")
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s31",
           "--port", port, "--baud", "460800",
           "write-flash", *opts]
    for offset, path in pairs:
        cmd += [offset, str(path)]
    print("Running:", " ".join(cmd))
    subprocess.check_call(cmd)
    print("Flash done.")


# ------------------------------------------------------------------
# serial log + screenshot capture
# ------------------------------------------------------------------

class SerialSession:
    """Line-oriented serial reader that also tees to a log file and
    extracts framed screenshot payloads."""

    def __init__(self, port, baud=DEFAULT_BAUD, log_path=None):
        import serial

        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baud
        self.ser.timeout = 0.2
        self.ser.dsrdtr = False
        self.ser.rtscts = False
        # Keep DTR/RTS deasserted: on ESP USB Serial/JTAG they drive
        # reset/boot, and pyserial's defaults can hold the chip in
        # reset/download mode so the port dies on first read
        # (ClearCommError on Windows).
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        self.log = open(log_path, "ab") if log_path else None
        self.buf = b""

    def close(self):
        try:
            self.ser.close()
        finally:
            if self.log:
                self.log.close()

    def send_line(self, line):
        self.ser.write((line + "\n").encode())
        self.ser.flush()

    def read_line(self, deadline):
        """Return one decoded line (without newline) or None on
        timeout. Raw bytes are teed to the log file."""
        while b"\n" not in self.buf:
            if time.monotonic() > deadline:
                return None
            try:
                chunk = self.ser.read(4096)
            except Exception as exc:  # SerialException: device vanished
                raise ConnectionError(
                    f"serial port lost ({exc}). The device may have "
                    "reset, crashed, or re-enumerated under a new COM "
                    "number. Replug USB, check the port list, and "
                    "retry; if it keeps vanishing at boot, hold BOOT, "
                    "tap RESET, release BOOT (download mode) and "
                    "reflash.") from exc
            if chunk:
                if self.log:
                    self.log.write(chunk)
                    self.log.flush()
                self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode("utf-8", "replace").rstrip("\r")

    def monitor(self, seconds=None):
        print("--- serial log (Ctrl-C to stop) ---")
        deadline = (time.monotonic() + seconds) if seconds else None
        try:
            while deadline is None or time.monotonic() < deadline:
                line = self.read_line(
                    deadline if deadline else time.monotonic() + 1)
                if line is not None:
                    print(line)
        except KeyboardInterrupt:
            print("\n--- monitor stopped ---")
        except ConnectionError as exc:
            print(f"\n--- monitor ended: {exc} ---")
            print("Log so far is saved in the serial.log file.")


def parse_shot_frames(lines):
    """Extract complete frames from an iterable of text lines.

    Returns [(seq, w, h, raw_rgb565_bytes), ...]. CRC is verified;
    a bad frame raises ValueError. Split out for unit testing.
    """
    frames = []
    cur = None
    for line in lines:
        m = BEGIN_RE.search(line)
        if m:
            cur = {
                "seq": int(m.group(1)), "w": int(m.group(2)),
                "h": int(m.group(3)), "fmt": m.group(4),
                "bytes": int(m.group(5)),
                "crc32": int(m.group(6), 16), "b64": [],
            }
            continue
        m = END_RE.search(line)
        if m and cur is not None:
            raw = base64.b64decode("".join(cur["b64"]))
            if len(raw) != cur["bytes"]:
                raise ValueError(
                    f"frame {cur['seq']}: {len(raw)} bytes, "
                    f"expected {cur['bytes']}")
            crc = binascii.crc32(raw) & 0xFFFFFFFF
            if crc != cur["crc32"]:
                raise ValueError(
                    f"frame {cur['seq']}: crc32 {crc:08x} != "
                    f"{cur['crc32']:08x}")
            if cur["fmt"] != "rgb565le":
                raise ValueError(f"unknown fmt {cur['fmt']}")
            frames.append((cur["seq"], cur["w"], cur["h"], raw))
            cur = None
            continue
        if cur is not None:
            text = line.strip()
            if text:
                cur["b64"].append(text)
    return frames


def rgb565le_to_rgb888(raw, w, h):
    out = bytearray(w * h * 3)
    for i in range(w * h):
        px = raw[2 * i] | (raw[2 * i + 1] << 8)
        r = (px >> 11) & 0x1F
        g = (px >> 5) & 0x3F
        b = px & 0x1F
        out[3 * i] = (r << 3) | (r >> 2)
        out[3 * i + 1] = (g << 2) | (g >> 4)
        out[3 * i + 2] = (b << 3) | (b >> 2)
    return bytes(out)


def write_png(path, w, h, rgb888):
    """Minimal PNG writer (stdlib only, no Pillow needed)."""
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", binascii.crc32(tag + data)
                               & 0xFFFFFFFF)

    stride = w * 3
    raw = b"".join(b"\x00" + rgb888[y * stride:(y + 1) * stride]
                   for y in range(h))
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(raw, 6))
           + chunk(b"IEND", b""))
    Path(path).write_bytes(png)


def capture(session, command, expect_frames, out_dir, prefix,
            timeout_per_frame=60):
    """Send a shot/shotseq command and save the frames as PNGs."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    print(f"Sending: {command}")
    # Drain whatever is already buffered so stale log lines are not
    # mistaken for frame data.
    session.buf = b""
    session.send_line(command)

    saved = []
    lines = []
    deadline = time.monotonic() + timeout_per_frame * expect_frames + 30
    while len(saved) < expect_frames:
        line = session.read_line(deadline)
        if line is None:
            raise SystemExit(
                f"Timed out waiting for screenshot "
                f"({len(saved)}/{expect_frames} frames). "
                "Is the UI firmware running? Check the log above.")
        if "<<<MOSAICO_SHOT" not in line and not lines:
            print(line)  # echo normal logs until a frame starts
        lines.append(line)
        if END_RE.search(line):
            frames = parse_shot_frames(lines)
            lines = []
            for seq, w, h, raw in frames:
                path = out_dir / f"{prefix}_{seq:03d}.png"
                write_png(path, w, h, rgb565le_to_rgb888(raw, w, h))
                print(f"Saved {path} ({w}x{h})")
                saved.append(path)
            deadline = time.monotonic() + timeout_per_frame + 30
    return saved


# ------------------------------------------------------------------
# commands
# ------------------------------------------------------------------

def open_session(args, log_name="serial.log"):
    port = choose_port(args.port)
    log_path = Path(args.out) / log_name
    log_path.parent.mkdir(parents=True, exist_ok=True)
    print(f"Opening {port} @ {args.baud}, log -> {log_path}")
    return SerialSession(port, args.baud, log_path), port


def cmd_flash(args):
    ensure_deps(need_esptool=True)
    port = choose_port(args.port)
    do_flash(port, args.build_dir)


def cmd_monitor(args):
    ensure_deps(need_esptool=False)
    session, _ = open_session(args)
    try:
        session.monitor(args.seconds)
    finally:
        session.close()


def cmd_shot(args):
    ensure_deps(need_esptool=False)
    session, _ = open_session(args)
    try:
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        capture(session, f"shot {args.scale}", 1, args.out,
                f"shot_{stamp}")
    finally:
        session.close()


def cmd_shotseq(args):
    ensure_deps(need_esptool=False)
    session, _ = open_session(args)
    try:
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        capture(session,
                f"shotseq {args.count} {args.interval_ms} {args.scale}",
                args.count, args.out, f"seq_{stamp}")
    finally:
        session.close()


def cmd_all(args):
    ensure_deps(need_esptool=True)
    port = choose_port(args.port)
    do_flash(port, args.build_dir)
    print("Waiting for boot (up to 30s for the Espressif port to return)...")
    for _ in range(30):
        time.sleep(1)
        esp = [q for q in list_candidate_ports()
               if q.vid == ESPRESSIF_VID]
        if esp:
            args.port = esp[0].device
            print(f"Device back on {args.port}")
            break
    else:
        print("Espressif port did not return within 30s. "
              "The app may have crashed before USB init, or the "
              "device needs a replug / BOOT+RESET. Also try the "
              "board's other USB connector, and check whether a "
              "second port (e.g. COM12, the UART side) appeared; "
              "type its name directly at the port prompt.")
    session, _ = open_session(args)
    try:
        session.monitor(15)
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        capture(session, f"shot {args.scale}", 1, args.out,
                f"shot_{stamp}")
    finally:
        session.close()


def interactive_menu(args):
    print("ESP-Mosaico LE Audio Player - hardware test")
    print("  [1] Flash + monitor 15s + screenshot")
    print("  [2] Flash only")
    print("  [3] Monitor (Ctrl-C to stop)")
    print("  [4] Screenshot (1 frame, 480x480)")
    print("  [5] Screenshot sequence for GIF (30 frames, 240x240)")
    sel = input("Select: ").strip()
    if sel == "1":
        cmd_all(args)
    elif sel == "2":
        cmd_flash(args)
    elif sel == "3":
        cmd_monitor(args)
    elif sel == "4":
        cmd_shot(args)
    elif sel == "5":
        args.count, args.interval_ms, args.scale = 30, 500, 2
        cmd_shotseq(args)
    else:
        print("Cancelled.")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[3])
    ap.add_argument("command", nargs="?",
                    choices=["flash", "monitor", "shot", "shotseq", "all"],
                    help="omit for the interactive menu")
    ap.add_argument("--port", help="COM port (default: auto-detect)")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--build-dir", default=str(DEFAULT_BUILD_DIR))
    ap.add_argument("--out", default=str(DEFAULT_OUT_DIR),
                    help="output dir for log/PNGs")
    ap.add_argument("--seconds", type=float, default=None,
                    help="monitor duration (default: until Ctrl-C)")
    ap.add_argument("--scale", type=int, choices=[1, 2], default=1,
                    help="screenshot scale: 1=480x480, 2=240x240")
    ap.add_argument("--count", type=int, default=30)
    ap.add_argument("--interval-ms", type=int, default=500)
    args = ap.parse_args(argv)

    try:
        if args.command is None:
            interactive_menu(args)
        else:
            {"flash": cmd_flash, "monitor": cmd_monitor, "shot": cmd_shot,
             "shotseq": cmd_shotseq, "all": cmd_all}[args.command](args)
    except ConnectionError as exc:
        print(f"\nERROR: {exc}")
        print("Current ports:")
        for i, port in enumerate(list_candidate_ports()):
            vidpid = (f" VID:PID={port.vid:04X}:{port.pid:04X}"
                      if port.vid is not None else "")
            print(f"  [{i}] {port.device}  {port.description}{vidpid}")
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
