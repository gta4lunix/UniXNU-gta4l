# gta4l hardware

Board facts used by the port, by area. Values come from the stock device tree
read in TWRP (read-only), the shared SM6115 DTSI and on-device results.
`porting.toml` carries the same areas with evidence.

| Item | Value |
| --- | --- |
| Model | Samsung Galaxy Tab A7 10.4 (2020), SM-T505N; early eMMC probes also passed on SM-T505 units |
| SoC | Qualcomm SM6115 (Bengal), shared support in `gta4lunix/UniXNU-sm6115-common` |
| DRAM | 3 GiB in three live banks: `0x40000000+0x3e580000`, `0x80000000+0x20000000`, `0xa0000000+0x60000000`; see [memory-map.md](memory-map.md) |
| Storage | eMMC on SDHC1 (`sdhci@4744000`), SDHCI v5; GPT with userdata at LBA `0xe7fc00`–`0x3a3dfde` |
| Display | Bootloader-lit simple framebuffer `0x5c000000`, 1200×2000, stride 4800, 32 bpp; panel rotation 270 |
| Touch | Himax HX83102E on QUP SE0 SPI (`0x04a80000`), IRQ TLMM GPIO 80, reset GPIO 31 |
| PMIC | PM6125 over SPMI; rails left on by the bootloader are retained |
| GPU | Adreno 610 (no driver) |
| Boot | Samsung ABL, Android boot image v0, base `0x40000000`, kernel `0x40008000`, tags `0x40000100`, page 4096 |

## CPU and interrupts

- Four Cortex-A53 (cluster 0) and four Cortex-A73 (cluster 1), PSCI 1.0 over
  SMC. All eight start (`sheng-smp=1 cpus=8`).
- GICv3: distributor `0xf200000`, redistributors from `0xf300000` with a
  `0x20000` stride. SGIs generate nothing on this board, so IPIs are
  software-pended SPIs 536–543 (`armcpu-spi-ipi=1`).
- Generic timer at 19.2 MHz. The EL1 virtual timer is PPI 3 (INTID 19); the
  ArmCpu default INTID 27 caused an interrupt storm of about 500,000/s.
- `qcom,cpufreq-hw`: the bootloader leaves the A73 cluster at its lowest
  row. `gta4l-cpufreq=1` selects 1804.8 MHz (A53) and 2016 MHz (A73). Measured
  per-core clocks after the write: 1804 ×4 and 2015–2016 ×4; die temperature
  about 38 °C.

## Storage and root

Read-only native SDHCI driver; details in [storage.md](storage.md). Root is
the verified OS window on userdata; Data is a RAM seed. Measured window read:
about 5.6 GB in 207 s (about 27 MB/s). There is no eMMC write path.

## Display

The GOP framebuffer is published through Apple's original
`IOMobileFramebufferLegacy` lifecycle with the catalog `GopFramebuffer`
backend and `package/Gta4lLegacyDisplayProbe.cpp` (adapted from TB128FU).
QuartzCore's CPU renderer draws SpringBoard. The console base must be masked
to `0x5c000000` (the bootloader reports `0x5c000001`). There is no MDSS/DSI
driver. Brightness is DCS `0x51` through the DSI6G command path and the
`Gta4lBacklight` service; panel sleep/wake is driven by the framebuffer's
selector-12 `RequestPowerChange` and uses `0x28`/`0x10` and `0x11`/`0x29`.
GPU acceleration and system sleep remain absent. First
frame: about 348 s after power-on.

## Input

- Touch works: see [touch.md](touch.md).
- The home gesture bar is shown (`/buttons home-button-type 2`).
- Power, Volume Up and Volume Down work under iPadOS through the HID bridge; the volume HUD is unavailable without audio.

## Power

`package/ShengPlatformPower.cpp` bridges the original ApplePMGR consumer
(adapted from TB128FU). No clock, regulator, sleep, battery or thermal
backend exists. Firmware-enabled rails, including the eMMC supplies, are
retained from the bootloader.

## Not implemented

GPU, Wi-Fi, Bluetooth, audio, cellular modem, USB, battery, system
sleep/wake and eMMC writes.
