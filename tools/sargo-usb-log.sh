#!/usr/bin/env bash
set -euo pipefail
LOG=/Users/adam/.gemini/antigravity/scratch/sargo-uboot.log
: > "$LOG"
exec python3 -u - "$LOG" <<'PY'
import glob
import os
import sys
import termios
import time

log_path = sys.argv[1]
print("Waiting for Pixel 3a U-Boot USB serial (/dev/cu.usbmodem*)...")
print(f"Logging to {log_path} (overwrites previous log each run)")

dev = None
while not dev:
    matches = sorted(glob.glob("/dev/cu.usbmodem*"))
    if matches:
        dev = matches[0]
        break
    time.sleep(0.05)

print(f"Connected: {dev}")
fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
try:
    attrs = termios.tcgetattr(fd)
    # raw mode, 115200 8N1
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
except Exception:
    pass

with open(log_path, "wb", buffering=0) as logf:
    total = 0
    try:
        while True:
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            logf.write(chunk)
            total += len(chunk)
    except OSError:
        pass
    finally:
        os.close(fd)

print(f"\nDisconnected. Saved {total} bytes to {log_path}")
PY
