# Arch Linux on gta4l: working-stack evidence

Status: host-only source review `[S]`. No image was downloaded, flashed, booted
or executed, and no device was connected. This note records a public working
Linux distribution for the board family; it is not an XNU result, an electrical
measurement or a microSD-boot result.

## 1. Source identity

| Item | Value |
| --- | --- |
| Repository | `https://github.com/limonabisi/archlinux-on-gta4l` |
| Default branch | `main` |
| Repository created | 2026-10-20 `[S]` |
| Last push at review | 2026-10-21 `[S]` |
| Target | Galaxy Tab A7 10.4 2020, SM-T500 (Wi-Fi), gta4l `[S]` |
| Kernel source | `limonabisi/linux-gta4l`, branch `gta4l-7.2-clean`, via the postmarketOS port `limonabisi/pmaports-gta4l` `[S]` |
| Boot chain | U-Boot with the pmOS kernel 7.2, initramfs and device tree on `boot`; Arch Linux ARM root on `userdata` `[S]` |

The repository builds an Arch Linux ARM `userdata` image from the official
Arch Linux ARM rootfs plus the gta4l parts of the postmarketOS port. Its README
also documents a prebuilt image and an Odin installation path; none of those
artifacts were downloaded or run for this note `[S]`.

## 2. What the project reports as working

The README status table reports the following as working on the SM-T500
`[S]` (project-reported, not independently reproduced here):

| Capability | Reported state |
| --- | --- |
| Boot | U-Boot plus pmOS kernel 7.2; Arch root on `userdata` |
| Display | 1200x2000 with brightness control |
| Touch | NT36523 panel tested; all 15 panel variants supported |
| GPU | Adreno 610 with freedreno and Turnip |
| Plasma Wayland and SDDM | Working, including the on-screen keyboard |
| Wi-Fi | WCN3990 |
| Bluetooth | RFCOMM and BNEP modules included |
| Speakers and microphone | Working |
| Battery and charging | Working, with a reported percentage drift |
| Offline charging | Working in U-Boot |
| USB networking and USB OTG host | Working |
| Suspend | Untested on Arch; reported working on postmarketOS |
| Hardware video decode | H.264/HEVC up to 1080p; VP9 off |
| Hardware video encode | Broken because the Samsung firmware is too old |
| Camera and GPS | No driver / no position |

## 3. Why it is relevant

This is a complete, public Linux userspace on the same board family. It
demonstrates that the display, touch, GPU, Wi-Fi, Bluetooth, audio, battery,
charging, USB and eMMC-root paths work together on gta4l under a mainline-based
kernel `[S]`. That is the working-stack reference the porting approach uses: a
software port can reproduce documented behaviour without first characterising
every rail `[S]/[C]`.

It does **not** establish:

- that the exact SM-T505N unit behaves identically `[U]`;
- the rail or pad state at XNU handoff `[U]`;
- that microSD boot works; the documented root is `userdata` on eMMC `[S]/[U]`;
- that the prebuilt image or its kernel is bit-identical to the pinned source
  revision `[U]`;
- anything about XNU, UniXNU, PMIC/SPMI access or retention `[U]`.

## 4. Use in this repository

The porting-approach reassessment cites this project as working-stack evidence
alongside the pinned mainline kernel, the vendor/LineageOS sources and the
captured firmware. It is a status and build-source reference, not an imported
code source. No code or image from the repository is vendored.

## 5. Limits

- The README is a project status page, not an independent measurement or a
  hardware qualification report `[S]/[U]`.
- The target is the Wi-Fi SM-T500 variant; the captured device is the LTE
  SM-T505N `[S]/[U]`.
- The boot medium is eMMC `userdata`; microSD boot remains unproven `[S]/[U]`.
- No electrical, thermal, current or retention data is provided `[U]`.

## 6. Reference

`https://github.com/limonabisi/archlinux-on-gta4l` (reviewed 2026-10-31).

## 7. Pinned MMC source audit (2026-11-30)

The write-path audit pinned `limonabisi/linux-gta4l` at commit
`65019bffbcb96e497606da579731c984b4d053d0` (`gta4l-7.2-clean`) instead of the
moving branch. The reviewed files and their SHA-256 values:

| File | SHA-256 |
| --- | --- |
| `drivers/mmc/host/sdhci.c` | `186305e102bd32df419ff80669e6018d6b3a9e4310c3101193413970355b9857` |
| `drivers/mmc/core/mmc_ops.c` | `21ce493f0638b9b778af03ed01be9780ca5bcff12ec0e365a112af0137ad193f` |
| `drivers/mmc/core/block.c` | `a571e9fb1ddd0ef2d330c516b9ea809e33efc673f999c05614e4c142c27accee` |
| `drivers/mmc/host/sdhci-msm.c` | `b668e01dfcb6efac44249c287c6b8583b0a3d584f497e82d33df223cee61f53e` |

Behavioral notes for this port; no GPL code is copied:

- `sdhci_send_command()` waits on `SDHCI_CMD_INHIBIT`, adding
  `SDHCI_DATA_INHIBIT` only for data-line commands. Our helper checks both for
  every command. This is a real difference, but it does not explain a
  command-completion timeout observed after submission.
- `mmc_send_status()`/`__mmc_send_status()` issue CMD13 with the RCA and R1
  and pass `MMC_CMD_RETRIES`, so a lost status command can be retried without
  replaying the write. Our bounded consecutive-timeout retry follows that
  behavior for status only.
- `sdhci_transfer_pio()` checks FIFO space once per block and then feeds the
  block. It does not re-check space per word; an earlier claim that it did was
  incorrect.
- `__mmc_poll_for_busy()` doubles the poll delay up to 32 ms and applies the
  caller's timeout. Its command watchdog for ordinary commands is about ten
  seconds, not our 100 ms CMD13 attempt.
- None of this proves Arch exercised this PIO path on this unit; it remains a
  source reference, not hardware evidence.

## 8. Touch driver revision (2026-11-29)

The kernel repository above carries the three SPI touch drivers the status
table relies on. The Himax one is the reference for this unit's HX83102E:

| Item | Value |
| --- | --- |
| Path | `drivers/input/touchscreen/himax-hx83102e-spi.c` |
| Added by | commit `1c3f618e810ad893e6e5527e0cb8f1349d9be09c` |
| Size | 1,442 lines |
| sha256 | `6feee77a724be5b4783f449a74feeecf3e8a70ca5ee2d2f7f956beee939c67b0` |
| License | `GPL-2.0-only` |

It describes the zero-flash protocol, the HX83102E register map, the firmware
load with a hardware CRC and the 56-byte event report. It is a behavioural
reference only: the port's implementation is written from
`docs/himax-hx83102e-protocol.md` and no GPL code enters this tree. Its README
says only the Novatek panel was tested, and its assumptions differ from this
unit on two points (SPI mode 3 versus TWRP's mode 1, software reset versus
GPIO 31). Its partition parser also does not match the shipped
`Himax_firmware_djn_jdi.bin`, so the blob format is verified on the chip in T1
rather than trusted from the reference.
