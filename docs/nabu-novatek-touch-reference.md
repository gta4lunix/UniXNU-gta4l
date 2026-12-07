# unixnu-nabu Novatek touch reference (Xiaomi Pad 5)

Status: host-only read of the pinned sources and of two Mu-Silicium device
trees `[S]`. No code was imported, built or run, and nothing here was measured
on this board `[S]`. This is a design reference for the four gta4l panels with
a Novatek NT36523 (`docs/touch.md`); the owner's unit uses Himax HX83102E
(`djn_jdi`) and is unaffected `[S]`.

Markers: `[S]` read in the pinned source, `[C]` conclusion from that source,
`[U]` unverified or not applicable to this board.

## 1. Source identity

| Item | Value |
| --- | --- |
| Repository | `https://github.com/Lux12138/unixnu-nabu` |
| Pinned commit | `156163f72d19d61173d4b3c8f59715cb07724d60` (2026-11-17) |
| Directory | `drivers/ShengNovatekTouch/` (`NvtProtocol.c/.h`, `NvtTouchCore.c/.h`) |
| Repository license | `LICENSE`: BSD-2-Clause-Patent `[S]` |
| File license | `SPDX-License-Identifier: Apache-2.0` in all four files `[S]` |
| Referenced `NOTICE` | Every file says "see NOTICE"; no `NOTICE` exists anywhere in the tree (577 paths) `[S]` |
| Catalog relation | UniXNU `components.toml` already carries `ShengNovatekTouch` (`UniXNU/ShengNovatekTouch`, hardware "Novatek NT36532/NT36532E"); this directory is a modified copy `[S]` |
| Also read | `README.md`, `CURRENT-STATE.md`, `CREDITS.md`, `board-run/reports/board-report-l752.md`, `-l754.md` |

The per-file Apache-2.0 headers, the repository BSD-2-Clause-Patent license
and the missing `NOTICE` disagree. That is a reuse blocker, as for
`Dracen-W/NativeEmmc` and `ios-on-switch-lmao`, not a claim about the
maintainers' intent `[S]`.

## 2. What the published driver targets

- `nvt_identify()` accepts only chip-ID bytes 3..5 = `32 65 03`, read through
  `chip_ver_trim = 0x1FB104`; all three register maps are named `NT36532`,
  `NT36532-cascade` and `NT36532E-cascade`, with `boot_rdy 0x1FB50D`, ILM/DLM
  descriptors at `0x1FB518..0x1FB530` and the CRC flag at `0x1FB533` `[S]`.
- `NvtTouchCore.c` reads a 40×60 THP capacitance matrix and does baseline,
  peak, centroid, smoothing and slot tracking on the host; its constants come
  from `xiaomi-sheng-thp` `[S]`.
- The repository's own docs call it the "NT36523 touch protocol"
  (`CURRENT-STATE.md`, `CREDITS.md`), which the code does not match `[S]`.

## 3. What the nabu hardware actually is

- The nabu device tree in Mu-Silicium (`Resources/DTBs/nabu.dtb`, SHA-256
  `81ebb692…`, checkout `020410cc`) has `compatible = "novatek,NVT-ts-spi"`
  with `novatek,swrst-n8-addr = <0x3f0fe>` and
  `novatek,spi-rd-fast-addr = <0x3f310>` `[S]`.
- The driver's own diagnostic history (`NvtProtocol.h`, rounds l551–l558)
  records that on nabu the whole `0x3F000..0x3F3FF` window answered and the
  driver's `0x1FBxxx` block **did not answer at all** `[S]`.
- The touch that does work on nabu (backboardd receiving fingers, l752–l754) is
  driven by `package/NabuTouch.cpp` in a separate, unpublished `UniXNU-nabu`
  checkout, not by this directory `[S]`. Its log line
  `firmware ok=1 … swap=0 invx=0 invy=0` points at a firmware-reported
  coordinate path, not the THP matrix `[C]`.

Conclusion: nabu's controller sits in the same `0x3Fxxx` register family as
the gta4l NT36523 `[C]`. Our `package/Gta4lNovatekTouch.c` uses the same
addresses (`NT_SWRST_N8_ADDR 0x3f0fe`, `NT_SPI_RD_FAST_ADDR 0x3f310`,
`NT_BOOT_RDY_ADDR 0x3f10d`, chip ID at `0x3f004`, signature `23 65 03`, CRC
banks at `0x3f100..0x3f133`) `[S]`. The published NT36532 driver does not fit
either device; the working nabu driver probably would, but it is not
published `[C]/[U]`.

## 4. Reusable patterns

Design references only `[S]`.

- **Staged download diagnostics.** `dl_stage` names the failing step (1 reset,
  2 CRC setup, 3 auto-copy enable, 4 firmware write, 5 auto-copy wait, 6 CRC
  enable, 7 boot ready, 8 reset-state check) with its `dl_rc`, poll count and
  last value read `[S]`. Our NT36523 stage stops at the CRC-done flag and has
  never run on hardware; the same stage numbering would make a first device
  run self-describing `[C]`.
- **Read back what you wrote.** `tx_auto_copy_en` (written as `0x56`) and
  `ilm_length` (written from the image header) are captured right after the
  write and again on timeout, with the transfer rc kept separate from the
  value, so "read failed" and "read returned `0xff`" are not confused `[S]`.
- **Test the read shape.** `ilm_length` is read with 0, 1 and 2 dummy bytes
  against its known value, because the fast-read channel at `0x3f310` can
  change the framing `[S]`. Our `nt_identify()` writes `0x00` to that register
  and assumes one framing `[S]`; a three-way read is a cheap guard `[C]`.
- **Read-only map of the live window.** A 16-byte-pitch probe of
  `0x3F000..0x3F3FF` that records only "answered with non-all-ones data"
  located the live register block without writing anything `[S]`.

## 5. What does not transfer

- The NT36532 register maps, chip-ID signature and SPI mode 0; gta4l's NT36523
  uses `0x3Fxxx` addresses and mode 3 in our probe `[S]`.
- The THP host processing in `NvtTouchCore.c` `[C]`.
- Panel firmware: gta4l panels need Samsung's `novatek_ts_fw_<panel>.bin`
  (`docs/touch.md`), never a nabu image `[S]`.

## 6. Other references for the same chip

The limonabisi Linux tree carries an NT36523 driver tested on the
`nt36523_lide_hsd` panel (patch
`0007-Input-add-Novatek-NT36523-FocalTech-FT8201-and-Himax.patch` in
`limonabisi/pmaports-gta4l`) `[S]`. It is GPL-2.0-only: behavioral reference
only, the same rule as for the Linux sources already used here.

## 7. Reuse decision

Reference only; no integration. When the Novatek panels are picked up:

1. Add stage-numbered download diagnostics and the write/read-back captures
   to `package/Gta4lNovatekTouch.c`. Done on 2026-12-08 together with the
   tested SPI framing, the full partition download, Boot Ready and the HID
   poll path; the register sequence now follows the tested gta4l Linux
   driver rather than the NT36532 code.
2. Read `ilm_length` at 0/1/2 dummy bytes before trusting any other read.
3. Take the start sequence and event-buffer layout from a tested NT36523
   source (Linux behavior), not from this NT36532 code.

## 8. Credit

The nabu port and its touch work are the unixnu-nabu contributors' work
(`Lux12138/unixnu-nabu`, BSD-2-Clause-Patent repository, Apache-2.0 file
headers); the NT36532 driver descends from UniXNU's `ShengNovatekTouch`. This
document records only what may be reusable for gta4l, at the pinned commit.
