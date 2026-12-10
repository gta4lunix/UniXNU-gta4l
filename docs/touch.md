# Touch: Himax HX83102E

Touch works end to end on iPadOS: the controller is identified, its
zero-flash firmware is uploaded, contacts are decoded and published through a
HID digitizer, and SpringBoard receives taps, drags and system gestures at the
touched position. Multi-touch reports look right but have not been judged
properly because the GPU-less UI is slow.

## Hardware

| Item | Value |
| --- | --- |
| Controller | Himax HX83102E TDDI, customer DJ-JDI, CID `0x3307`, panel `0x34`, firmware `0x8403` |
| Bus | QUP SE0 SPI at `0x04a80000` (wrapper `0x04a00000`), 10 MHz, mode 3 |
| Clocks | GCC `0x01400000`; votes `0x07900c` bits 6–10, `GCC_QUPV3_WRAP0_S0_CLK` RCG `0x1f148` |
| Pins | GPIO 0–3 function `qup0` with pull-up; GPIO 31 reset (output); GPIO 80 interrupt (input, active low) |
| Firmware | `Himax_firmware_djn_jdi.bin`, 131,072 bytes, SHA-256 `bb4ae5973d32dfffa26506aac0f415e457a4daa3a21eb49da7f6339e9975d286`, from the stock vendor partition; kept outside the repository and embedded at build time |
| Geometry | 1200×2000 portrait panel; the framebuffer is rotated 270° |

The SPI protocol, firmware layout and register sequences are transcribed in
[himax-hx83102e-protocol.md](himax-hx83102e-protocol.md). The Arch Linux
driver (GPL-2.0-only) was used as a behavioural reference only.

## Driver

| File | Role |
| --- | --- |
| `package/HimaxTddiTouch.c/.h` | Portable protocol: framing, identification, firmware descriptor parse, upload with the hardware CRC, event decode |
| `package/Gta4lHimaxTouch.c/.h` | Board glue: GCC votes, TLMM pins, GENI SPI (via `QcomGeniSpi`), reset, the probe thread, polling and the diagnostic line |
| `package/Gta4lHidProbe.cpp` | Loads IOHIDFamily/IOHIDEventDriver and starts the digitizer (adapted from OddlyLabs/unixnu-fuxi) |
| `package/NativeHidInput.cpp` | ShengHidInput `71a40e76` consumer, unchanged copy |
| `scripts/build-gta4l-himax-touch.py`, `scripts/build-gta4l-hid-input.py` | Archive builders; the HID builder binds the original `IOHIDDevice` methods (`scripts/gta4l_hid_abi.py`, IOHIDFamily-2031.120.4, 207 slots) |

Probe sequence, run from a delayed kernel thread so it cannot block boot:

1. Vote the QUP wrap0/SE0 clocks and wait for the halt bits to clear.
2. Configure GPIO 0–3, 31 and 80; snapshot the pins first.
3. Initialize GENI SPI in FIFO mode, mode 3, 10 MHz.
4. Identify the chip (`00 2e 10 83`): first without a reset, then after a
   software reset, then after a GPIO 31 pulse (`gta4l-touch-reset=1`). Each
   write is one chip-select window; a `CONTI` dummy read wakes the interface.
5. Parse the firmware descriptor (table at `0x10400`), check that the main
   image CRC is zero, upload main (`0x10000` bytes to `0x20000000`) and config
   (`0x410` bytes to `0x10007000`, CRC `0xEABE6523`) with the vendor 16 × 10 ms
   detection timing.
6. Read back firmware `8403`, CID `3307`, panel `34`.
7. Poll for events. The interrupt line is read as a level through the TLMM
   pad input bit and latched; the GIC route stays masked.

The producer scans all ten physical slots and publishes a dense list of valid
contacts, keeping the slot number as the contact ID. Coordinates are scaled to
0..30479 × 0..20319 and the consumer is notified after the hardware lock is
released. Arguments are listed in [boot-arguments.md](boot-arguments.md).

Two rules the Novatek HID path has to keep:

- The trailing frame byte is not a usable checksum on this firmware, so
  `gta4l_novatek_frame_decode()` does not inspect it; the id, status and
  coordinate checks reject garbage. A checksum gate there decodes every
  hardware frame as zero contacts, which is how touch stayed dead on the
  SM-T500 on 2026-12-10.
- `gta4l-touch-nt-hid=1` makes the glue return before the Himax stages, so
  that path never calls `gta4l_hid_start()` itself. `gta4l_novatek_run()`
  must start the HID device, because its start is what installs the sink
  `gta4l_touch_notify()` calls.

With `gta4l-log=1` the poll loop writes `GTA4L-NT: frames= contacts= rep=`
with the HID row every 10 s, so a dead touch can be read from the log window
without a panic boot.

## Firmware from the tablet

Boot images no longer redistribute Samsung's panel firmware. The installer
(`scripts/install-gta4l-touch-firmware.py`, in TWRP) copies the blobs from the
tablet's own vendor partition into a container in the first 4 MiB of
userdata's reserve, names the fitted panel from `/proc/cmdline`, and verifies
the readback. The kernel
(`package/Gta4lEmmcBlock.cpp`, `package/Gta4lTouchFirmware.c`) reads that
window once at root publish, and the touch drivers take the selected blob from
it:

- A blob is accepted only when its SHA-256 matches the pinned list in
  `package/Gta4lTouchFirmware.c`. A container cannot introduce firmware this
  build never verified.
- The reader looks in the tablet's own `vendor` filesystem first: GPT finds
  `super`, the dynamic-partition metadata maps `vendor`, and a read-only ext4
  walk opens `/firmware/<name>.bin`. On the SM-T505N that path alone brings
  touch up on a stock tablet with no installer and an empty userdata
  container (3:00 to the lock screen). The userdata container is the fallback
  for a unit without a readable `super`.
- The container stores the bootloader's full panel token
  (`nt36523_hlt_auo`, `hx83102e_djn_jdi`). Its controller prefix selects the
  driver, so one boot image serves both chips; `gta4l-touch-nt-panel=` is an
  override and the vendor file name drops the prefix.
- The Himax path keeps its panel table for identity and geometry, but the
  blob comes from the container. `GTA4L_NOVATEK_EMBED=1` and
  `GTA4L_HIMAX_EMBED=1` restore embedded blobs for development builds; release
  images carry no firmware at all.
- The container is version 2: the CRC covers the whole 4 KiB header including
  the entry table, the window size is recorded, every blob size must be a
  multiple of 4 KiB, and the installer writes the payload range before the
  header block so a power cut leaves no valid header.

The window starts where the Data store ends and ends far below the log
window; `scripts/test-gta4l-touch-firmware.py` proves the three regions cannot
overlap on either GPT layout and on a larger disk, and that the Python builder
and the C parser agree byte for byte.

## Diagnostic line

When a diagnostic deadline or fault panics, the screen includes:

```
gta4l t1: st=<stage>/<error> id=<4 bytes> r=<reset path>/<panel default>
  m=<spi mode>/<kHz> se=<proto>/<fw rev> rcg=<cfg>/<cmd> h=<halt mask>
  blob=<parts> mc=<main crc> cc=<sw>/<hw> tr=<tries> fw=<version>/<cid>/<panel>
  irq=<attached>/<count> poll=<count> ev=<events> dn=<downs> up=<ups>
  ck=<checksum fails> raw=<raw events> last=<count>/<x>/<y> max=<max count>
  hid=<requested>/<reports> hs=<step>/<fail>/<driver>/<reports>/<result>
```

- `st` below 4: clock, pin or SPI setup failed. `st=1/-10x` is a progress
  marker inside the clock stage; `st=1/-6` with a nonzero `h` is a halt
  timeout (`h` bits: 1 core 2x, 2 core, 4 M-AHB, 8 S-AHB, 16 SE0, 32 vote
  readback missing).
- `st=4` with an ID other than `00 2e 10 83`: framing or SPI mode.
- `mc` not zero: wrong firmware layout; nothing was written.
- `cc` mismatch: config addressing or chunking.
- `fw` not `8403/3307/34`: the firmware reload did not take.
- `ev`, `dn`, `up` rising with plausible `last` coordinates: the event path
  works; `hid`/`hs` then show the HID side.

## Panel variants

Samsung fitted the SM-T500 family with 15 display panels, from three touch
controllers. The bootloader names the fitted panel as
`qcom,mdss_dsi_<panel>_video`; the driver matches that name against the
vendor list and loads the matching firmware. On the audited SM-T500 the live
command line names `nt36523_hlt_auo` and selects DTBO entry 9, so the
`hlt_auo` firmware and the `gta4l-touch-nt-panel=hlt_auo` token are the right
pair for that unit.

| Bootloader panel | Controller | Firmware |
| --- | --- | --- |
| `hx83102_inx_fhd`, `hx83102e_inx_fhd` | Himax HX83102/02E | `Himax_firmware_inx_fhd.bin` |
| `hx83102e_txd_inx` | Himax | `Himax_firmware_txd_inx.bin` |
| `hx83102e_hlt_auo` | Himax | `Himax_firmware_hlt_auo.bin` |
| `hx83102e_txd_auo` | Himax | `Himax_firmware_txd_auo.bin` |
| `hx83102e_txd_auo_al` | Himax | `Himax_firmware_txd_auo_al.bin` |
| `hx83102e_lide_hsd` | Himax | `Himax_firmware_lide_hsd.bin` |
| `hx83102e_tianma_tianma_al` | Himax | `Himax_firmware_tianma_tianma.bin` |
| `hx83102e_djn_jdi` | Himax | `Himax_firmware_djn_jdi.bin` |
| `nt36523_lide_hsd` | Novatek NT36523 | `novatek_ts_fw_lide_hsd.bin` |
| `nt36523_lce_panda` | Novatek | `novatek_ts_fw_lce_panda.bin` |
| `nt36523_hlt_auo` | Novatek | `novatek_ts_fw_hlt_auo.bin` |
| `nt36523_txd_inx` | Novatek | `novatek_ts_fw_txd_inx.bin` |
| `ft8201ab_lide_hsd` | FocalTech FT8201 | `focal_ts_fw_lide_hsd.bin` |
| `ft8201ab_tianma_tianma` | FocalTech | `focal_ts_fw_tianma_tianma.bin` |

The Himax names are matched in vendor order, which matters because `txd_auo`
is a substring of `txd_auo_al`. `scripts/build-gta4l-himax-touch.py` embeds
every Himax blob present as `out/gta4l/firmware-hx83102e/Himax_firmware_<name>.bin`;
a missing blob simply leaves that panel out. Every shipped blob now has a pinned
hash; only `djn_jdi` has a verified identity, because it is the only one read
on this unit. Five blobs (`hlt_auo`, `inx_fhd`, `txd_auo`, `txd_auo_al`,
`txd_inx`) start with little-endian 16-bit words (`48 00 …`) instead of the
HX83102E descriptor, so the driver refuses them. Their mapping is not known
yet; `scripts/classify-gta4l-himax-blobs.py` records which layout each blob
uses and fails if a shipped blob changes class.
`gta4l-touch-panel=<name>` forces a panel.

Novatek and FocalTech need their own transports and firmware handling; the
Novatek NT36523 is a different chip from the NT36532 the sheng port drives.
Neither is implemented here, and none of the other Himax panels has been
tested on hardware.

## Novatek NT36523 (first stage only)

Four panels use a Novatek NT36523. It is a different chip from the NT36532
the sheng port drives, and its firmware format is different too, so the
sheng tracker is not enough. `package/Gta4lNovatekTouch.c` brings up the same
SE0 SPI block, resets the controller, reads its chip ID and prints one line:

```text
gta4l nt: st=<stage>/<error> id=<6 bytes> match=<0|1>
```

It runs only with `gta4l-touch-nt=1` and panics with that line, so a
diagnostic image can report it without a serial console. The line also carries
`parts=` and `crc=` from the firmware stage.

It then parses the embedded image, writes every
partition, enables the bootloader CRC, sets Boot Ready and waits for the
firmware to report its reset state. The event buffer, boot sequence and
65-byte frame layout follow the tested Linux nt36523 SPI driver for the same
tablet; the driver still needs a hardware run.

`gta4l-touch-nt-hid=1` runs the full driver instead of the panic report:
identify, download the selected panel image, boot, then poll the event buffer
every 16 ms and publish contacts through the same HID ring as the Himax glue.
It is built from `package/Gta4lNovatekTouch.c` and the pure decoder in
`package/Gta4lNovatekFrame.h`; `scripts/test-gta4l-novatek-touch.py` pins the
frame decode and the controller sequence on the host. The controller path is
hardware-verified on an SM-T500 (`hlt_auo`): firmware boot to NORMAL_RUN, one
IRQ edge and a held finger at (752, 920) in the offset-0, 6-byte-record layout.
The HID publication itself still needs a Novatek unit booting iPadOS, and each
panel image must be collected first. With
`gta4l-emmc-gpt-line=1` the eMMC path stops after GPT discovery instead of
panicking, and the diagnostic line appends `gpt=<first>+<blocks> v=<0|1>`, so
one boot reports both the userdata bounds and the touch result. A firmware blob can be
validated on the host before any image:

```sh
python3 scripts/check-gta4l-novatek-firmware.py --firmware DIR
```

## Next

- Collect the remaining Himax blobs read-only in TWRP and rebuild; the table
  and selection already handle them.
- Decide whether to bring up Novatek (four panels) or FocalTech (two). For
  Novatek, see [nabu-novatek-touch-reference.md](nabu-novatek-touch-reference.md):
  nabu's controller uses the same `0x3Fxxx` register family as ours.
- A multi-touch acceptance test once the UI is responsive.

The T1–T3a build and boot records are in `docs/t1-touch-build.md` at the tag
`archive/bringup-history-20261129` in a maintainer's local checkout; the tag is not published.
