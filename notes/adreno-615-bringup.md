# Adreno 615 (Pixel 3a / `sargo`) GPU Bring-up Reference

All addresses, IRQs, quirks, and power levels below were extracted directly from
[`dtb/sargo-stock.dtb`](../dtb/sargo-stock.dtb) (the Pixel 3a live base DTB).

## 1. Hardware Map (`sargo-stock.dtb`)

| Block | Physical Base | Size | Notes |
| --- | --- | --- | --- |
| `kgsl-3d0` (GPU regs) | `0x05000000` | `0x40000` | `qcom,kgsl-3d0` (`SPI 300` / `0x12c`) |
| `kgsl_smmu` (`smmu-v2`) | `0x05040000` | `0x10000` | `qcom,kgsl-smmu-v2`, 3-level tables |
| `cx_dbgc` | `0x05061000` | `0x800` | CX debug controller |
| `gmu` (`qcom,gpu-gmu`) | `0x0506a000` | `0x31000` | `hfi_irq = SPI 304`, `gmu_irq = SPI 305` |
| `gpucc` | `0x05090000` | `0x9000` | `qcom,gpucc-sdm670` |
| `pdc` | `0x0b200000` | `0x300000` | `kgsl_gmu_pdc_reg` |
| `qfprom` | `0x00780000` | `0x6300` | speed bin `0x41a0` (`mask 0x1fe00000`, `shift 21`), rev `0x414c` (`mask 0x1c`, `shift 3`) |

## 2. Chip Revisions & Quirks

- **Rev 0:** `chip_id = 0x06010500`
  - `qcom,gpu-quirk-hfi-use-reg`
  - `qcom,gpu-quirk-limit-uche-gbif-rw`
  - `qcom,gpu-quirk-mmu-secure-cb-alt`
  - `qcom,gpu-quirk-secvid-set-once`
- **Rev 1:** `chip_id = 0x06010501`
  - `qcom,gpu-quirk-hfi-use-reg`
  - `qcom,gpu-quirk-secvid-set-once`
- `qcom,highest-bank-bit = 14` (`0x0e`)
- `qcom,min-access-length = 32` (`0x20`)
- `qcom,ubwc-mode = 2`
- `qcom,gmu-freq = 200000000` (`200 MHz`, `0xbebc200`)

## 3. Power Level Bins (`qcom,gpu-pwrlevel-bins`)

| Bin (`speed-bin`) | Frequencies (MHz, high → low) | Initial Level |
| --- | --- | --- |
| `0x00` | `430, 355, 267, 180` | `3` (180 MHz) |
| `0x5a` | `430, 355, 267, 180` | `3` (180 MHz) |
| `0x92` | `700, 650, 565, 430, 355, 267, 180` | `6` (180 MHz) |
| `0xa3` | `780, 750, 650, 565, 430, 355, 267, 180` | `7` (180 MHz) |

## 4. Required Firmware (from device `/vendor/firmware/`)

Do **not** commit these proprietary Qualcomm blobs to git:

- `a630_gmu.bin` — GMU microcontroller firmware
- `a630_sqe.fw` — CP SQE microcode
- `a615_zap.mdt`, `a615_zap.b00`, `a615_zap.b01`, `a615_zap.b02` — signed zap shader

## 5. Exact Delta vs. `hakios-xnu-kernel/drivers/board/adreno.c` (A660)

1. **Firmware names:** replace `a660_gmu.bin` / `a660_sqe.fw` / `a660_zap.*` with `a630_gmu.bin` / `a630_sqe.fw` / `a615_zap.*`.
2. **GMU DTCM base (`GMU_DTCM_ADDRESS`):** `0x10004000` is A650/A660-only; derive A630-gen TCM load addresses directly from `a630_gmu.bin` ELF/program headers.
3. **RSCC hidden TCS (`RSCC_HIDDEN_TCS_CMD2_DATA`):** `0x80000021` is marked `/* a650 and later */` in `adreno.c` — skip on A615.
4. **HFI transport:** A615 sets `qcom,gpu-quirk-hfi-use-reg`; adapt HFI init/send rather than assuming A660 queue-table init alone.
5. **`CP_PROTECT` table:** replace `a660_protect_regs` with Linux `a6xx_catalog.c`'s `a630_protect` table.
6. **Chip ID / speed fuse:** read `qfprom + 0x414c` (`[4:2]`) for `0x06010500` vs `0x06010501` and `qfprom + 0x41a0` (`[28:21]`) for the speed bin above.
7. **Bring-up order:** `gpu=1` (read-only clocks/MMIO probe) → GMU boot → `zap` auth → SQE ring test → IOSurface blit → full Metal/Arcturus.
