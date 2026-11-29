#!/usr/bin/env bash
# Exercise the HKUB -> U-Boot -> EFI loader -> stand-in kernel handoff on QEMU virt.
set -euo pipefail
if [ "$#" -ne 3 ]; then
    echo "usage: $0 QEMU_UBOOT_BIN LOADER_EFI HAKIOS_KERNEL_REPO" >&2
    exit 2
fi
uboot=$(realpath "$1")
loader=$(realpath "$2")
kernel_repo=$(realpath "$3")
here=$(cd "$(dirname "$0")" && pwd)
qemu=${QEMU:-qemu-system-aarch64}
work=$(mktemp -d)
qemu_pid=
cleanup() {
    if [ -n "$qemu_pid" ]; then kill "$qemu_pid" 2>/dev/null || true; wait "$qemu_pid" 2>/dev/null || true; fi
    rm -rf "$work"
}
trap cleanup EXIT
python3 - "$work/kernel" <<'PY'
import struct, sys
va, size = 0xFFFFFFF007004000, 0x4000
segment = struct.pack('<II16sQQQQiiII', 0x19, 72, b'__TEXT', va, size, 0, size, 5, 5, 0, 0)
registers = [0] * 33
registers[32] = va + 0x1000
thread = struct.pack('<IIII', 5, 16 + 68 * 4, 6, 68) + struct.pack('<33Q', *registers) + bytes(68 * 4 - 33 * 8)
header = struct.pack('<IiiIIIII', 0xfeedfacf, 0x0100000c, 0, 2, 2, len(segment) + len(thread), 0, 0)
image = bytearray(size)
image[:len(header + segment + thread)] = header + segment + thread
struct.pack_into('<I', image, 0x1000, 0x14000000)  # branch to self
open(sys.argv[1], 'wb').write(image)
PY
python3 "$kernel_repo/arch/arm64/boot/mkpayload.py" -o "$work/payload" kernel="$work/kernel" --cmdline 'identity=0123456789abcdef'
python3 - "$here" "$work" "$loader" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from pack_sargo_boot import hkub
work = Path(sys.argv[2])
(work / 'image.hkub').write_bytes(hkub([('payload', (work / 'payload').read_bytes()), ('loader', Path(sys.argv[3]).read_bytes())]))
PY
mkfifo "$work/input"
# Keep the FIFO open, including while waiting for U-Boot's prompt.
exec 3<>"$work/input"
"$qemu" -M virt,gic-version=3 -cpu cortex-a76 -m 4G -bios "$uboot" \
    -device "loader,file=$work/image.hkub,addr=0x48000000,force-raw=on" \
    -display none -serial stdio -monitor none -no-reboot <"$work/input" >"$work/log" 2>&1 &
qemu_pid=$!
# Interrupt autoboot, then wait for the prompt before sending commands.
printf '\n' >&3
for _ in $(seq 1 60); do
    grep -aq '=> ' "$work/log" && break
    kill -0 "$qemu_pid" 2>/dev/null || break
    sleep 1
done
printf 'hakios load 48000000\nhakios boot\n' >&3
for _ in $(seq 1 60); do
    grep -aq 'jumping to ' "$work/log" && break
    kill -0 "$qemu_pid" 2>/dev/null || break
    sleep 1
done
cat "$work/log"
if [ -n "${QEMU_LOG:-}" ]; then cp "$work/log" "$QEMU_LOG"; fi
grep -aq 'hakios: payload of .* at 0xf0000000' "$work/log"
grep -aq 'hakios: loader of ' "$work/log"
grep -aq 'platform qemu-virt' "$work/log"
grep -aq 'payload entry .kernel.' "$work/log"
grep -aq 'jumping to ' "$work/log"
echo 'QEMU HKUB handoff: passed (stand-in kernel)'
