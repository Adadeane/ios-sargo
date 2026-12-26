#!/usr/bin/env python3
"""Patch U-Boot v2026.07 mach-snapdragon/board.c to enable reserved-memory carveouts on SDM670 (sargo)."""
import os
import sys


def replace_once(path, old, new, desc):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if new in text:
        print(f"[sargo-uboot] Already patched {desc}")
        return
    if text.count(old) != 1:
        raise SystemExit(f"[sargo-uboot] ERROR: expected 1 match for {desc} in {path}")
    with open(path, "w", encoding="utf-8") as f:
        f.write(text.replace(old, new, 1))
    print(f"[sargo-uboot] Patched {desc}")


def main():
    if len(sys.argv) < 2:
        print("Usage: patch_uboot_sargo.py <u-boot-src-dir>")
        sys.exit(1)
    board_c = os.path.join(os.path.abspath(sys.argv[1]), "arch", "arm", "mach-snapdragon", "board.c")

    # Skip cont_splash framebuffer (0x9c000000) so it isn't marked PTE_TYPE_FAULT
    replace_once(
        board_c,
        """\t\t\tres[i].start = fdt32_to_cpu(ptr[1]);
\t\t\tres[i].end = res[i].start + fdt32_to_cpu(ptr[3]);
\t\t\ti++;""",
        """\t\t\tphys_addr_t rstart = fdt32_to_cpu(ptr[1]);
\t\t\tphys_addr_t rend = rstart + fdt32_to_cpu(ptr[3]);
\t\t\t/* Keep Pixel 3a cont_splash framebuffer (0x9c000000) accessible */
\t\t\tif (rstart == 0x9c000000ULL)
\t\t\t\tcontinue;
\t\t\tres[i].start = rstart;
\t\t\tres[i].end = rend;
\t\t\ti++;""",
        "skip 0x9c000000 framebuffer in carve_out_reserved_memory",
    )

    # Enable carve_out_reserved_memory() for qcom,sdm670 as well as qcom,qcs404
    replace_once(
        board_c,
        '\tif (fdt_node_check_compatible(gd->fdt_blob, 0, "qcom,qcs404") == 0) {',
        '\tif (fdt_node_check_compatible(gd->fdt_blob, 0, "qcom,qcs404") == 0 ||\n'
        '\t    fdt_node_check_compatible(gd->fdt_blob, 0, "qcom,sdm670") == 0) {',
        "enable reserved-memory carveouts for qcom,sdm670",
    )


if __name__ == "__main__":
    main()
