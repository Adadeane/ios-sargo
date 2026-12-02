# Boot audit: remaining device checks

The QEMU handoff test reaches a synthetic kernel on `virt`; it does not test
Pixel ABL, the SDM670 memory map or eMMC. The following need a Pixel 3a log
or further board-specific work before a real boot can be claimed:

- Verify ABL accepts the v2 image and LZ4 frame and passes `/chosen/linux,initrd-*`
  to U-Boot. The tested image packer is format-checked, not ABL-tested.
- Check the U-Boot memory map and framebuffer before booting the loader. In
  U-Boot v2026.07 the Snapdragon code applies its reserved-memory page-table
  carveouts only to QCS404; the sargo notes say speculative cacheable access
  to protected regions may fault. A QEMU `virt` run cannot validate this.
- Check that the `0xf0000000..0xf4000000` payload range is genuinely free.
  The upstream HakiOS U-Boot command ignores a failed fixed LMB allocation
  because it also expects a pre-reserved range; a collision must not be assumed
  harmless. Inspect `bdinfo`, `lmb dump all`, and the EFI memory map on-device.
- Verify eMMC controller state and R1b timing with a serial or framebuffer log.
  The native driver is experimental, read-only and only present in the patched
  Codemagic kernel. QEMU's `virt` test does not exercise it. A normal Android
  encrypted userdata partition is not a compatible Darwin root.
- The packaged image has no system filesystem or Apple identity. The loader's
  placeholder identity is sufficient for the synthetic test but not a full
  Darwin userspace boot. Supply the appropriate root and identity separately.
