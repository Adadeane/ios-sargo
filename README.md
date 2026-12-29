# HakiOS on Google Pixel 3a (`sargo`)

iOS 26.6.2 running on a physical Google Pixel 3a. Not an emulator, not a
screenshot: the Darwin kernel boots on the phone's own Snapdragon 670, reaches
the SpringBoard Home Screen, and responds to touch and buttons.

| | |
| --- | --- |
| Device | Google Pixel 3a (`sargo`) |
| SoC | Qualcomm Snapdragon 670 (`sdm670`) — 6× Kryo 360 Silver + 2× Kryo 360 Gold, Adreno 615 GPU |
| System | iOS 26.6.2 (`23G90`), Darwin/XNU `12377.121.6` |
| State | **Boots to the SpringBoard Home Screen** on hardware, all 8 cores up, software rendering (`gpu=0`), Dynamic Island off (`island=0`) |

This repository is the `sargo` board package for the HakiOS kernel: the board
description (`board.dts`, `soc.dtsi`), board drivers (`drivers/board/`), the
U-Boot profile (`uefi-profiles/google/sargo/`), packing/patching tools
(`tools/`) and bring-up notes (`notes/`). The kernel, loader and shared
drivers live in the HakiOS kernel repository; see [`BUILDING.md`](BUILDING.md)
for how the pieces fit together.

## What works

Verified on the physical phone unless noted otherwise.

| Subsystem | Status | Notes |
| --- | --- | --- |
| Boot | ✅ Works | U-Boot + loader + kernel via `fastboot boot`; unlocked bootloader required |
| Home Screen | ✅ Works | SpringBoard up on iOS 26.6.2 (`23G90`); app icons may be missing/flat under software rendering |
| Display | ✅ Works | Samsung S6E3FA7 1080×2220 AMOLED, framebuffer scan-out (`display-scan`) |
| Backlight | ✅ Works | MSB-first backlight control (`backlight=2`); flicker fixed |
| Touch | ✅ Works | Synaptics S3706B RMI4 over I2C (`drivers/board/rmi4.c`, `touchscreen=1`), incl. the `ts_1p8`/PM660 GPIO12 power fix |
| Buttons | ✅ Works | Power + volume via PM660 PON / PM660L GPIO (`buttons=1`) |
| CPU / power | ✅ Works | 8 cores, `cpufreq` (OSM) and `ddr` (RPMh) enabled |
| Storage | ⚠️ Experimental | Native eMMC root (`rd=sdhciroot0`) with 8-bit SDR multi-block `CMD18`; the SDHCI driver is **read-only** and only installed by the XNU patch step (`tools/patch_assembled_xnu.py`) |
| GPU (Adreno 615) | ⚠️ In progress | GPUCC power, GMU TCM and `a630_gmu.bin` GMU firmware boot verified (`fw_init=0xbabeface`). No Metal yet — the UI is software-rendered, so expect missing/flat visuals |
| Logging | ✅ Works | USB logging (`drivers/board/usb_log.c`, `tools/sargo-usb-log.sh`) and ramoops (`drivers/board/ramoops_log.c`) |
| Wi-Fi / Bluetooth | ❌ Not working | `wcn3990` needs a new driver |
| Audio / haptics | ❌ Not working | `cs35l36` amps / `drv2624` need new drivers |
| Cellular / charging | ❔ Not tested | No driver work done yet |

## GPU bring-up, in order

The Adreno 615 work (`drivers/board/adreno_a615.c`,
[`notes/adreno-615-bringup.md`](notes/adreno-615-bringup.md)) is part-way
through the usual sequence:

1. ✅ Clocks/MMIO probe (read-only)
2. ✅ GPUCC power-up and GMU TCM
3. ✅ GMU firmware boot (`a630_gmu.bin`, `fw_init=0xbabeface`)
4. ⏳ RSCC wake + HFI initialisation
5. ⏳ Zap shader authentication, SQE ring test
6. ⏳ IOSurface blit, then Metal

Until step 6 lands, keep `gpu=0` for a usable Home Screen.

## Building

This package is consumed by a checkout of the HakiOS kernel repository:

```sh
make phone FROM=URL-OF-THIS-REPOSITORY DEVICE=sargo   # bring the package in, build kernel + loader + image
make image DEVICE=sargo DEFCONFIG=phone_look          # rebuild the image for another kind of run
tools/boards.py check                                 # validate this package
tools/boards.py status sargo                          # what the phone can turn on next
```

`FROM=` also accepts a local directory checkout. Full details, including what
is deliberately never in this repository, are in
[`BUILDING.md`](BUILDING.md). Pixel 3a boot images need
[`tools/pack_sargo_boot.py`](tools/pack_sargo_boot.py) (Google ABL wants
`boot.img` v2; the stock packer emits v1).

## Before you boot anything

Read this part. It is a research port, not a daily-driver ROM.

- **Nothing Apple or Qualcomm is in this repo.** No IPSW, no system image, no
  firmware blobs, no keys. The packed image contains no root filesystem: you
  supply your own compatible system image/RAM disk (`rd=md0` by default), and
  GPU firmware files are yours to provide from your own device. Do not commit
  any of them.
- **Unlocked bootloader required**, and the normal path is `fastboot boot`
  (runs from RAM, writes nothing). Flashing partitions is not the supported
  route; if you experiment anyway, back up first and know how to restore
  stock.
- **The eMMC root path is experimental and read-only**
  (`rd=sdhciroot0 sdhciroot=userdata`). Android's encrypted `userdata` is not
  automatically a compatible root, write attempts error out, and workloads
  needing a writable root may fail. Treat any partition you point it at as
  disposable.
- **Expect rough edges:** software rendering, missing app icons, no
  Wi-Fi/Bluetooth/audio, and boot arguments that matter
  (`cpus=8 island=0 buttons=1 backlight=2 touchscreen=1 gpu=0` — see
  `board.dts`). Change one thing at a time and keep the USB log attached.
- Keep the battery charged and a stock restore path handy. If it wedges,
  force-reboot with Power + Volume Down; the RAM-boot path leaves Android
  untouched.

## Notes and references

- [`notes/sargo-bringup-findings.md`](notes/sargo-bringup-findings.md) — ABL
  `boot.img` v2 requirements, memory map/XPU carveouts, SDCC v5 eMMC init.
- [`notes/adreno-615-bringup.md`](notes/adreno-615-bringup.md) — Adreno 615
  hardware map, quirks, power levels, and the delta from the A660 driver.
- [`notes/boot-audit.md`](notes/boot-audit.md),
  [`notes/qemu-boot-test.md`](notes/qemu-boot-test.md) — boot audits and the
  QEMU test path.
- Hardware mapping was verified against the live Pixel 3a FDT and mainline
  `sdm670-google-sargo.dts`.
