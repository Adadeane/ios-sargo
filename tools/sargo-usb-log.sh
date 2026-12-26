#!/usr/bin/env bash
set -euo pipefail
LOG=/Users/adam/.gemini/antigravity/scratch/sargo-uboot.log
: > "$LOG"
echo "Waiting for Pixel 3a U-Boot USB serial (/dev/cu.usbmodem*)..."
echo "Logging to $LOG (overwrites previous log each run)"
while true; do
    DEV=$(ls /dev/cu.usbmodem* 2>/dev/null | head -n 1 || true)
    if [ -n "$DEV" ]; then
        echo "Connected: $DEV"
        stty -f "$DEV" 115200 raw -echo 2>/dev/null || true
        cat "$DEV" | tee "$LOG"
        echo ""
        echo "Disconnected. Saved log to $LOG"
        exit 0
    fi
    sleep 0.2
done
