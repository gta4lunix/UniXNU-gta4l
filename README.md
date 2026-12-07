# UniXNU for the Galaxy Tab A7 10.4 (gta4l)

Samsung Galaxy Tab A7 10.4 (2020), SM-T505N, Qualcomm SM6115 (Bengal),
iPadOS 17.7.11 (21H461). This repository owns the board DTS, peripheral
wiring, board drivers, firmware inputs, partition layout, payload policy and
packaging. Follow [Port a device](https://unixnu.com/porting/) and the
[device repository guide](https://unixnu.com/porting/device-repository);
`porting.toml` is the authoritative device record.

## Status

The tablet boots iPadOS to a live, touch-operated SpringBoard from its own
eMMC. Everything below was observed on the tablet unless marked otherwise.

| Area | State |
| --- | --- |
| Boot chain | Mu-Silicium UEFI → UniXNU menu → DarwinBoot → XNU, from a BOOT-partition image (Android boot v1, 85,688,320 bytes) |
| CPU | 8 cores (4× A53 + 4× A73), PSCI, GICv3, timer on PPI 3 (INTID 19), SPI-IPI base 536, `qcom,cpufreq-hw` top rows (1804/2016 MHz) |
| Storage | Native SDHCI v5 eMMC driver. OS and SystemOS are read from userdata through VerifiedRoot-signed windows (~27 MB/s). The opt-in persistent Data store (fair gate, DDR52 + ADMA, write-through) is qualified at 6 GiB; p8 is the daily image |
| Display | UEFI GOP framebuffer at `0x5c000000`, 1200×2000. No GPU, so the UI is slow; first frame ≈ 6 min after power-on |
| Touch | Himax HX83102E over QUP SE0 SPI, zero-flash firmware upload, polled events, HID digitizer. Taps land exactly; gestures work |
| Buttons | The home gesture bar works (`/buttons home-button-type 2`); the physical keys are not verified under iPadOS |
| Not done | GPU, Wi-Fi, Bluetooth, audio, cellular, battery/power management, brightness; eMMC write performance is not qualified |

Details: [docs/hardware.md](docs/hardware.md). The bring-up history is
summarized in [docs/history.md](docs/history.md); the full logs are in a
maintainer-local tag, not published.

## Checkouts

The table shows the intended team checkout layout. The component and build
repositories must be published before these instructions work from GitHub
alone. So far, relocated builds have used local mirrors and staged inputs.
Keep the checkouts side by side:

| Directory | Repository | Branch |
| --- | --- | --- |
| `UniXNU/` | `gta4lunix/UniXNU` | `persistence/userdata-store` |
| `UniXNU-gta4l/` | `gta4lunix/UniXNU-gta4l` (this repository) | `main` |
| `Mu-Silicium/` | `gta4lunix/Mu-Silicium` | `main` |
| SoC source | `gta4lunix/UniXNU-sm6115-common` | pinned in `feeds.toml`; fetched automatically |

`gta4lunix/UniXNU` pins the gta4l component revisions (`ArmCpu`,
`DarwinBoot`, `GopFramebuffer`) from the same organization.

## Build

Linux x86_64 is the build host. The kernel, firmware, payload, boot image,
QEMU audits, preflight and host tests all run on Linux, and building from an
already qualified Data seed needs no macOS. macOS is still needed to create
or modify the APFS Data seed itself; `docs/building.md` section 6 covers that
gap.

From `UniXNU/`, with Python 3.11 or later as `python3`:

```sh
./unixnu defconfig gta4l_defconfig -D ../UniXNU-gta4l
./unixnu fetch -D ../UniXNU-gta4l
./unixnu status --json -D ../UniXNU-gta4l
./unixnu tree -D ../UniXNU-gta4l
./unixnu build kernel -D ../UniXNU-gta4l
python3 scripts/porting-record.py check --device ../UniXNU-gta4l
```

The kernel needs board inputs that no repository can carry (the storage-ABI
audit, signed VerifiedRoot windows and the touch firmware), and the on-device
image needs per-installation inputs (unique chip ID, trust cache, Data seed)
and a qualified baseline boot image. The documented on-device build is
therefore a diagnostic rebuild from staged inputs.
[docs/building.md](docs/building.md) lists each input with the command that
produces it, which inputs a fresh Linux checkout must stage, the pinned
source revisions, the userdata and kernel bootstrap order, the image recipe
and the host tests.

`scripts/package.sh` is the verbatim UniXNU template. `board.toml` sets an
80 MiB payload and carries the p8 persistent-store arguments, so the release
builds the same image as the p8 diagnostic recipe and fits the
100,663,296-byte BOOT partition. The release image is booted and audited (p69
`9ceca7e7`, 375,967 Data pages, 992,366 sequence advances). The diagnostic
builder in docs/building.md remains the path for diagnostic personalities and
the volatile T3a image.

## Flashing

Read [docs/flashing.md](docs/flashing.md) first. In short: TWRP stays on
RECOVERY; iPadOS (the signed SHNGROOT image) is written to userdata once per
unit; after that only BOOT is written, every image passes the preflight
gates, and each image is booted once.

## Documentation

| Document | Contents |
| --- | --- |
| [docs/building.md](docs/building.md) | Host setup, inputs, kernel bootstrap, image recipe, host tests |
| [docs/flashing.md](docs/flashing.md) | iPadOS userdata installation, BOOT writes, boot rules |
| [docs/boot-arguments.md](docs/boot-arguments.md) | gta4l and component boot arguments |
| [docs/hardware.md](docs/hardware.md) | Per-area hardware facts and limits |
| [docs/storage.md](docs/storage.md) | Read-only eMMC driver, verified root and the `gta4l-log` window |
| [docs/touch.md](docs/touch.md) | Himax touch driver, diagnostic line, HID publication |
| [docs/himax-hx83102e-protocol.md](docs/himax-hx83102e-protocol.md) | Himax SPI protocol transcription |
| [docs/touch-firmware-dump.md](docs/touch-firmware-dump.md) | Read-only procedure to collect the other touch firmwares |
| [docs/memory-map.md](docs/memory-map.md) | DRAM banks, reservations and the DarwinBoot window |
| [docs/boot-dtb-provenance.md](docs/boot-dtb-provenance.md) | Boot DTB source and checks |
| [docs/history.md](docs/history.md) | Bring-up timeline and image rules |
| [docs/sdhci-host-init.md](docs/sdhci-host-init.md) | SDHCI host-init write contract (parsed by its oracle test) |

### Reference audits

Analyses of other ports, vendor sources and hardware that later work can
reuse. They are dated snapshots: their status lines describe the port when
they were written. A plain-text mention of a document that is not in `docs/`
refers to the maintainer-local bring-up archive tag `archive/bringup-history-20261129`, which is
not published.

| Document | Subject |
| --- | --- |
| [tb128fu-comparison.md](docs/tb128fu-comparison.md) | TB128FU (SM6225) timer, IPI and PMGR findings |
| [native-emmc-reference-audit.md](docs/native-emmc-reference-audit.md) | Dracen-W/NativeEmmc read-only block driver |
| [ios-on-switch-storage-reference.md](docs/ios-on-switch-storage-reference.md) | ios-on-switch-lmao: Tegra SD storage patterns (ADMA, fences, read cache) |
| [nabu-novatek-touch-reference.md](docs/nabu-novatek-touch-reference.md) | unixnu-nabu Novatek touch: NT36532 code, NT36523-family hardware, download diagnostics |
| [ios-26-hot-wifi-reference.md](docs/ios-26-hot-wifi-reference.md) | IOS-26-Hot WCN3990 Wi-Fi: bring-up order, `/dev/wlan` split, SM8150 vs gta4l inputs |
| [pe-storage-stack-provenance.md](docs/pe-storage-stack-provenance.md) | dolbaras PixelExperience gta4l release: storage stack and DTBs |
| [linuxforgta4l-org-audit.md](docs/linuxforgta4l-org-audit.md) | LinuxForGta4l organization sources ([manifest](docs/linuxforgta4l-org-audit-manifest.tsv)) |
| [archlinux-gta4l-evidence.md](docs/archlinux-gta4l-evidence.md) | limonabisi Arch Linux on gta4l: working-stack evidence |
| [stock-firmware-analysis-audit.md](docs/stock-firmware-analysis-audit.md) | Supplied stock-firmware analysis |
| [firmware-handoff.md](docs/firmware-handoff.md) | Mu-Silicium firmware handoff trace |
| [emmc-reference.md](docs/emmc-reference.md) | eMMC reference inputs |
| [emmc-write-wedge-audit.md](docs/emmc-write-wedge-audit.md) | eMMC write-phase wedge (Linux SDHCI and JEDEC); read before any write path |
| [sdhci-snapshot.md](docs/sdhci-snapshot.md), [sdhci-handoff-audit.md](docs/sdhci-handoff-audit.md) | Bootloader SDHCI handoff state |
| [vendor-sdhc-power-sequence.md](docs/vendor-sdhc-power-sequence.md) | Vendor SDHC power-on sequence |
| [sdhc-electrical-contract.md](docs/sdhc-electrical-contract.md), [sdhc-dependency-trace.md](docs/sdhc-dependency-trace.md), [sdhc-power-pad-dependency-report.md](docs/sdhc-power-pad-dependency-report.md) | SDHC1 rails, pads, clocks and dependencies |
| [rpm-power-interface.md](docs/rpm-power-interface.md), [linux-regulator-lifecycle.md](docs/linux-regulator-lifecycle.md) | RPM regulator interface and the Linux eMMC-rail lifecycle |
| [pmic-audit.md](docs/pmic-audit.md), [pm6125-register-map.md](docs/pm6125-register-map.md), [pm6125-identity-evidence.md](docs/pm6125-identity-evidence.md), [pm6125-usid-research.md](docs/pm6125-usid-research.md), [power-retention-evidence.md](docs/power-retention-evidence.md) | PM6125 identity, SPMI map and L11/L24 retention |
| [spmi-0x28-analysis.md](docs/spmi-0x28-analysis.md) | SPMIDxe `+0x28` static analysis |
| [s5t-key-store-abi.md](docs/s5t-key-store-abi.md) | AppleKeyStore ABI check |
| [buttons-audit.md](docs/buttons-audit.md) | Physical keys (Power, Volume), `offline-key-events=1`, SPMI/PMIC handoff and HID path |
| [brightness-audit.md](docs/brightness-audit.md) | Backlight path of `djn_jdi` and the other 14 panels, firmware handoff, DSI DCS `0x51` |

Host cache paths in these audits are written as `$CACHE/`.

## References and credits

Code adapted or copied, with its original license (BSD-2-Clause-Patent):

- [xVanTuring/UniXNU-tb128fu](https://github.com/xVanTuring/UniXNU-tb128fu)
  `a9c3863` (Lenovo Xiaoxin Pad 2022, SM6225): the original-PMGR bridge
  (`package/ShengPlatformPower.cpp`, `scripts/build-platform-power.py`), the
  Legacy display probe and builder (`package/Gta4lLegacyDisplayProbe.cpp`,
  `scripts/build-gta4l-legacy-display.py`, itself derived from UniXNU's sheng
  port) and the key-store probe (`package/Gta4lKeyStoreProbe.cpp`). Its timer,
  IPI and PMGR findings are compared in
  [docs/tb128fu-comparison.md](docs/tb128fu-comparison.md).
- UniXNU [ShengHidInput](https://unixnu.com/reference/components) `71a40e76`:
  `package/NativeHidInput.cpp` is an unchanged copy.
- [OddlyLabs/unixnu-fuxi](https://github.com/OddlyLabs/unixnu-fuxi):
  `package/Gta4lHidProbe.cpp` and the HID archive builder are adapted from its
  `FuxiHidProbe.cpp` and board builder.
- [UniXNU](https://github.com/UniXNU/UniXNU) and its component repositories,
  and [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)
  for the firmware.

References studied; no code imported:

- [limonabisi/linux-gta4l](https://github.com/limonabisi/linux-gta4l): the
  mainline gta4l board DTS (Copyright V6lhost), the SM6115 SoC DTSI (Copyright
  Iskren Chernev) and the Himax HX83102E driver (GPL-2.0-only), used for
  hardware facts and behaviour.
  [limonabisi/archlinux-on-gta4l](https://github.com/limonabisi/archlinux-on-gta4l):
  working-stack evidence
  ([docs/archlinux-gta4l-evidence.md](docs/archlinux-gta4l-evidence.md)).
- The [LinuxForGta4l](https://github.com/LinuxForGta4l) organization sources
  ([docs/linuxforgta4l-org-audit.md](docs/linuxforgta4l-org-audit.md)), the
  LineageOS `android_kernel_samsung_sm6115` kernel and the postmarketOS gta4l
  package.
- The Samsung/Himax vendor `hxchipset` touch driver, for the HX83102E
  protocol ([docs/himax-hx83102e-protocol.md](docs/himax-hx83102e-protocol.md)).
- [Dracen-W/NativeEmmc](https://github.com/Dracen-W/NativeEmmc) by Dracen:
  read-only XNU block-device publication patterns
  ([docs/native-emmc-reference-audit.md](docs/native-emmc-reference-audit.md)).
- [itsChris122/UniXNU-guamp](https://github.com/itsChris122/UniXNU-guamp):
  eMMC reference ([docs/emmc-reference.md](docs/emmc-reference.md)).
- The PixelExperience Plus 11 gta4l release by
  [dolbaras](https://github.com/dolbaras/gta4l-gta4lwifi-roms):
  vendor storage stack and DTBs
  ([docs/pe-storage-stack-provenance.md](docs/pe-storage-stack-provenance.md)).
- Mainline Linux (`gcc-sm6115.c`, `sdhci-msm.c`, the MMC core and the HX83102J
  HID series) and the JEDEC eMMC specification.

Tools used in analysis:
[indygreg/apple-platform-rs](https://github.com/indygreg/apple-platform-rs)
(`rcodesign`), [eafer/libzbitmap](https://github.com/eafer/libzbitmap) (MIT)
and [linux-apfs/linux-apfs-rw](https://github.com/linux-apfs/linux-apfs-rw)
headers.
