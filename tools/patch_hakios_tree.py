#!/usr/bin/env python3
"""Patch hakios-xnu-kernel loader and userland scripts for sargo eMMC root + public Xcode SDK."""
import os
import sys


def replace_once(path, old, new, desc):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if new in text:
        print(f"[sargo-hakios] Already patched {desc}")
        return
    if text.count(old) != 1:
        raise SystemExit(f"[sargo-hakios] ERROR: expected 1 match for {desc} in {path}")
    with open(path, "w", encoding="utf-8") as f:
        f.write(text.replace(old, new, 1))
    print(f"[sargo-hakios] Patched {desc}")


def main():
    if len(sys.argv) < 2:
        print("Usage: patch_hakios_tree.py <hakios-xnu-kernel-dir>")
        sys.exit(1)
    kdir = os.path.abspath(sys.argv[1])

    # Emit RAMDisk1 (/dev/md1) even when booting system root from eMMC (rd1_size == 0)
    replace_once(
        os.path.join(kdir, "arch", "arm64", "boot", "src", "run.c"),
        """\tif (rd_size != 0 || rd1_size != 0) {
\t\tuint64_t first[2] = { rd1_size != 0 ? rd1_pa : rd_pa, rd1_size != 0 ? rd1_size : rd_size };
\t\tdt_prop(&w, "RAMDisk", first, sizeof(first));
\t}
\tif (rd_size != 0 && rd1_size != 0) {
\t\tuint64_t second[2] = { rd_pa, rd_size };
\t\tdt_prop(&w, "RAMDisk1", second, sizeof(second));
\t}""",
        """\tif (rd1_size != 0) {
\t\tuint64_t first[2] = { rd1_pa, rd1_size };
\t\tdt_prop(&w, "RAMDisk", first, sizeof(first));
\t}
\tif (rd_size != 0) {
\t\tuint64_t second[2] = { rd_pa, rd_size };
\t\tdt_prop(&w, "RAMDisk1", second, sizeof(second));
\t}""",
        "RAMDisk1 emission in run.c",
    )

    # Allow linking injected dylibs against Xcode's public iPhoneOS SDK (no PrivateFrameworks/CMPhoto)
    inj = os.path.join(kdir, "darwin", "userland", "inj26.sh")
    with open(inj, "r", encoding="utf-8") as f:
        text = f.read()
    old_flag = '-F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto'
    new_flag = "-Wl,-undefined,dynamic_lookup"
    if new_flag in text and old_flag not in text:
        print("[sargo-hakios] Already patched CMPhoto flag in inj26.sh")
    elif old_flag in text:
        with open(inj, "w", encoding="utf-8") as f:
            f.write(text.replace(old_flag, new_flag))
        print("[sargo-hakios] Patched CMPhoto flag in inj26.sh")
    else:
        raise SystemExit(f"[sargo-hakios] ERROR: CMPhoto flag not found in {inj}")


if __name__ == "__main__":
    main()
