# QEMU boot handoff test

This test runs the HakiOS U-Boot command on QEMU's ARM64 `virt` machine. It
builds an HKUB container with this repository's packer, containing the actual
EFI loader and a synthetic XNUP payload. The payload's small Mach-O kernel
loops at its entry point. The test passes only when U-Boot takes both entries,
the loader identifies `qemu-virt` and parses the kernel, and it reports jumping
to that entry point. It does not run XNU or emulate Pixel 3a ABL or hardware.
The container is placed in RAM by QEMU; it does not test ABL's ramdisk or the
Android boot image.

Build the loader from a `hakios-xnu-kernel` checkout with this device package
installed (`tools/device.py add --from /path/to/ios-sargo`, then
`arch/arm64/boot/build.sh`). A placeholder identity is sufficient for this test.

Prepare a QEMU U-Boot using the revision pinned by a `hakios-uefi` checkout:

```sh
# Start from a clean U-Boot checkout at the commit in hakios-uefi/u-boot/BASE_COMMIT.
git -C "$UBOOT" apply "$UEFI/u-boot/patches/hakios.patch"
cp -R "$UEFI/u-boot/files/." "$UBOOT/"
make -C "$UBOOT" qemu_arm64_defconfig
"$UBOOT/scripts/config" --file "$UBOOT/.config" -e CMD_HAKIOS
make -C "$UBOOT" olddefconfig
make -C "$UBOOT" -j4 CROSS_COMPILE=aarch64-linux-gnu-

tools/qemu_boot_test.sh "$UBOOT/u-boot.bin" \
  "$KERNEL/arch/arm64/boot/loader.efi" "$KERNEL"
```

This requires QEMU system ARM64, an AArch64 GCC toolchain, and the ordinary
U-Boot host build dependencies. Set `QEMU` to the QEMU executable if it is not
on `PATH`; set `QEMU_LOG` to retain the serial output. The test requires 4 GiB
of guest address space, with payload address `0xf0000000` inside guest RAM.
It does not write to phone storage.

Validated with U-Boot v2026.07 at `ece349ade2973e220f524ce59e59711cc919263f`,
QEMU 10.0.13, and the HakiOS kernel `common` checkout available on 2026-11-29.
The upstream `workbench/loader_boot_test.sh` also passed with that loader under
EDK2, including its identity and kernel-entry checks.
