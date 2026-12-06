# gta4l brightness audit

Status: host-only, read-only audit of the stock device tree, the stock panel
XML files and the stock `DisplayDxe` binary `[S]`. A read-only diagnostic
probe now exists on `display/audit-fixes` (`gta4l-handoff-audit=1`, §6); it is
built and written BOOT-only as `071812d7` (kernel `0965ab7d`, payload
`bdbc2367`) and booted once on 2026-12-06. The read-only DSI/PHY/MDSS/clock
snapshot, the reversible DCS `0x51` write and the OS facing slider are now
`[H]`. The 3-second `0x03ff` hold visibly dimmed the panel and the `0x07ff`
restore returned it; the command DMA reported `done=1/1`. The
`Gta4lBacklight` service publishes `backlight-control` and
`IODisplayParameters.brightness`, answers the `AppleARMBacklight`
metaclass, and the Settings/Control Center slider changes the panel.
Lock/wake works through the framebuffer's selector-12 `RequestPowerChange`,
not brightness 0: the H7 image turns the panel off on lock (`0x28` 20 ms,
`0x10` 70 ms) and restores it on wake (`0x11` 120 ms, `0x29` 20 ms, then
`0x51`), with `pp=2/3/1/1/4/1` over two lock/wake cycles. The HID test's
Power press blanked the screen before the service existed; the display
power path is now covered.

Markers: `[S]` read in a pinned source, DT, XML or disassembly; `[C]`
conclusion from `[S]` with its condition stated; `[H]` hardware confirmed
(the entry-state register snapshot); `[U]` unresolved.

## 1. Inputs

| Input | Identity |
| --- | --- |
| Port files | `porting.toml` (display area), `docs/hardware.md`, `docs/touch.md`, `board.toml` |
| Live stock FDT | `device-dump/private/gta4l-dump/live.dts` (private, not tracked) |
| Stock DTBO entry 13 | `device-dump/private/gta4l-dump/dtbo/entry13.dtb` (carries the `djn_jdi` panel node) |
| Mu-Silicium platform | `Platforms/Samsung/gta4lPkg/gta4l.dsc`, `Include/DXE.inc`, `Include/RAW.inc`, `SiliciumPkg/Drivers/SimpleFbDxe/SimpleFb.c` |
| Stock panel XML | `Binaries/gta4l/RawFiles/Panel_*.xml` (15 gta4l panels plus Qualcomm reference panels) |
| `DisplayDxe.efi` | SHA-256 `f0a803c58166ccfc19b585f197e1a7d52e0cb411a6d9e002d8af8146715e2780` |
| Linux reference (behaviour only, no code copied) | `limonabisi/linux-gta4l` `cf5f763f0ef8a5b4d8bb4163833cba1160c51894` board DTS and `sm6115.dtsi`; the LineageOS board overlay is behaviour-reference-only and its revision is not recorded |
| UniXNU guide | `docs/porting/display.md` of the UniXNU checkout (brightness interface) |

## 2. There is no callable bootloader backlight path

- `gta4l.dsc` sets `USE_CUSTOM_DISPLAY_DRIVER = 0`, so the firmware volume
  contains `SimpleFbDxe`, not the stock `DisplayDxe` `[S]`.
- `SimpleFb.c` only publishes a GOP over the "Display Reserved" region
  (1200x2000, 32 bpp). It touches no MDSS, DSI, PMIC or backlight register
  `[S]`.
- The stock XBL/ABL ran `DisplayDxe`, which powered the panel, ran the panel
  XML init sequence and left continuous-splash scanout running `[C]`. That is
  the state the port inherits.
- In the stock `DisplayDxe`, the per-panel brightness-level function (around
  `0x14250`) only acts when the XML backlight type is 1 (PMIC PWM) and returns
  success without writing otherwise. The fitted panel has type 3 (DSI), so
  even stock UEFI sets the boot brightness only through the static init
  sequence `[S]`.
- UEFI boot services are gone once XNU runs. "Brightness through the
  bootloader backlight path" is therefore a proposal, not an interface: the
  XNU side must drive the hardware itself `[C]`.

## 3. Fitted panel: `hx83102e_djn_jdi`

The command line in the live FDT names `qcom,mdss_dsi_hx83102e_djn_jdi_video`
`[S]`.

### Hardware path: DSI DCS

- Live FDT: `bl-pmic-control-type = "bl_ctrl_dcs"`, `bl-inverted-dbv`,
  `bl-min-level = 0x2d`, `bl-max-level = 0xfff`, `brightness-max-level = 0xff`,
  `brightness-default-level = 0x83` `[S]`.
- Panel XML: `BacklightType 3`, `BacklightBitWidth 12`, and the init sequence
  contains `39 51 07 FF` (display brightness), `15 53 2C` (control display:
  brightness control, dimming and backlight on) and `39 C9 00 0E 10`
  (controller-specific PWM/CABC setup) before sleep-out and display-on `[S]`.
- So the brightness is a MIPI DCS write on DSI controller 0. The panel
  controller derives the LED driver's PWM from it `[C]`.

### Paths that are not used

- PMIC PWM: the PM6125 PWM node is referenced only by Qualcomm reference
  panels (`td4330`), not by any gta4l panel. The PMI632 LPG drives only the
  three status LEDs `[S]`.
- PMIC WLED: only the unused reference panel `nt36525_truly` selects it `[S]`.
- External backlight IC: none of the I2C buses in the live FDT carries one
  (devices found: audio amplifiers, charger and PMIC helpers, codec switch,
  NFC, fuel gauge, an unused touch node) `[S]`.
- Separate backlight-enable GPIO: no gta4l panel declares one (only the
  reference `td4330` does) `[S]`.

### Enable sequencing and what firmware leaves running

- Rails: panel I/O from PM6125 L9 plus TLMM GPIO 71 (vcc, active high);
  LAB/IBB from the PMI632 LCDB (about +/-6 V); DSI 1.2 V from PM6125 L18 `[S]`.
- Panel reset is TLMM GPIO 81 with sequence `1 5 0 2 1 55` (values in ms).
  **It must not be toggled** while the GOP scanout has to survive `[C]`.
- Panel init, including sleep-out (120 ms wait) and display-on (20 ms wait),
  is performed by stock XBL before handoff `[S]/[C]`. Because `0x53` and `0xC9`
  are set there, a later brightness change should only need DCS `0x51` `[C]`.

### Range and wire format

- Boot level `0x07ff`; DT range `0x2d` to `0xfff`. Minimum visible level on
  this unit is not measured `[U]`.
- `bl-inverted-dbv` is, in the Qualcomm display driver, a byte swap of the
  16-bit value before the DCS write (high byte first on the wire). It is not a
  luminance inversion. The stock init bytes `39 51 07 FF` for `0x07ff` match
  that reading `[S]/[C]`.

### Display controller handoff

- MDSS `0x05e00000`, DSI 0 controller `0x05e94000` (size `0x400`), DSI PHY and
  PLL from `0x05e94400`, display clock controller `0x05f00000`. Video mode,
  4 lanes, 1200x2000 at 60 Hz (hfp 20, hbp 20, hpw 12, vfp 70, vbp 38,
  vpw 8), non-burst sync event, software DMA trigger `[S]`.
- Not known: the live DSI and display-clock register state at XNU entry; how
  to inject a command during active video mode (low-power versus high-speed
  during blanking, command FIFO versus DMA, and SMMU state if DMA); whether a
  brightness read-back over bus turnaround works `[U]`.
- The 2026-12 display audit (A1 through E6) changed only the CPU presentation
  path: cached write-combining copy, full-frame scaling, and the Display Zoom
  canvas aspect. MDSS, DSI, panel power and the backlight are untouched, so
  the handoff state above still applies `[C]`.

### First hardware dump (2026-12-06)

The clean `gta4l-dsi-dump=1` image `10e7aadc` (kernel `320b9236`) captured
DSI0, DSI1, the DSI PHY, MDSS and the display-clock controller at XNU entry.
All five mappings succeeded.

```text
DSI0 0x00: 20040001 000001f7 0000000b 00001010
DSI0 0x10: 00009130 31211101 3e2e1e0e 00001900
DSI1 0x00: 00000000 00000000 00000000 00000000
DSI1 0x10: 00000000 00000000 00000000 00000000
PHY  0x00: 000000ff 00000000 00000000 00000000
MDSS 0x00: 60330000 00000000 00000000 00000000
CC   0x00: 00000007 00000028 00000000 00000001
```

DSI0 drives the panel; DSI1 is unused. The first DSI0 word is the DSI6G
hardware version `0x20040001`, so the 6G layout applies and every other
register is shifted by 4 bytes `[C]`. At that shift, `0x004` is `CTRL =
0x000001f7`: enable, video mode, command mode, all four lanes and the clock
are on. `0x010` is `VID_CFG0 = 0x00009130`: RGB888, non-burst sync event,
BLLP power stop. The PHY reads `0xff`; MDSS reports `0x60330000` and the
display clock controller is live `[C]`. Command mode being enabled is what
makes the reversible DCS `0x51` write feasible; the command DMA registers and
their live state are the next read `[U]`.

## 4. Panel variants

All 15 gta4l panels use `bl_ctrl_dcs` and DSI scanout; none uses PWM, WLED or an
I2C IC `[S]`. They differ in the DBV encoding and limits, so the path must not
be assumed identical:

| Family | Panels | DBV flag | Min | Max | Init brightness bytes |
| --- | --- | --- | --- | --- | --- |
| Himax HX83102E | `djn_jdi`, `inx_fhd`, `txd_inx`, `hlt_auo`, `txd_auo`, `txd_auo_al`, `lide_hsd`, `tianma_tianma_al` | `bl-inverted-dbv` | `0x2d` | `0xfff` | `51 07 FF`, `53 2C`, `C9 00 0E 10` (`tianma_tianma_al`: `C9 00 0E 00`) |
| Novatek NT36523 | `lce_panda`, `hlt_auo`, `lide_hsd`, `txd_inx` | `bl-inverted-dbv` | `0x2d` | `0xfff` | `51 07 FF`, `53 2C` (some also `51 34`, `53 34/00/56/72` earlier) |
| FocalTech FT8201AB | `lide_hsd`, `tianma_tianma` | `bl-ft8201ab-dbv` (different encoding) | `0x32` | `0xfff` | `51 FF 0F`, `53 2C` |
| Himax HX83102 | `inx_fhd` | none in the DT | `0x01` | `0xfff` | `51 0F FF`, `53 2C`, `C9 04 0E 10` |

- The FT8201AB bytes `FF 0F` for `0xfff` do not show the packing of a
  sub-maximum value (nibble split versus little endian); that needs the vendor
  source or a hardware write `[U]`.
- The repeated names (`hlt_auo`, `lide_hsd`, `txd_inx`, `inx_fhd`) are
  vendor/glass names paired with different controller ICs. Each pairing has
  its own `Panel_<family>_<name>_video.xml`, so the repetition across families
  is expected and is not a duplicate row.
- HX83102 `inx_fhd` has no inversion flag in the DT yet its init bytes are
  high-byte first; the DT and init data disagree and the case is unresolved
  `[S]/[U]`.
- Supply timing entries differ between families (NT36523 and FT8201AB use
  their own entries with longer LAB/IBB waits) `[S]`.
- Only `djn_jdi` is the owner's panel; the others were read from the stock
  tree only `[C]`.
- Reference-only panels (`td4330`, `nt36525`, `r66451`, `sim`) are Qualcomm
  leftovers in the DT and are not gta4l panels.

## 5. iPadOS boundary

`display.md` of the UniXNU guide lists what the OS expects: an
`AppleARMBacklight`-metaclass service publishing `backlight-control` and
`IODisplayParameters.brightness` (min, max, value) for iPadOS 17. That service
is separate from the hardware path and must be tested after it. Software pixel
dimming in the framebuffer is not backlight control and must not be used to
claim success.

## 6. First acceptance test (steps 1-2 run 2026-12-06)

**Step 1 passed.** The probe captured the first eight words of DSI 0, DSI PHY,
MDSS and the display-clock controller at XNU entry, before the 20 s PMIC poll.
The values are in the boot panic photo; the console wrapped the long lines, so
the next step is to decode them against the DSI register header rather than
read the grouping from the photo. No display register was written.

The first step is implemented by the read-only `gta4l-handoff-audit=1` probe:
before any PMIC poll it snapshots the first eight words of DSI 0, DSI PHY,
MDSS and the display-clock controller. It never writes a display register. The
probe is built and written BOOT-only; the boot is pending.

1. Read-only: log the DSI 0 and display-clock registers at XNU entry, no writes.
2. Physical test on `djn_jdi`: change DCS `0x51` by a small, reversible step
   well above `0x2d` (for example `0x07ff` to `0x03ff` and back), confirm a
   visible change of backlight output with scanout intact, and restore the
   starting level. Confirm it is the backlight and not pixel values.
   **Step 2 passed (2026-12-06):** the DSI6G command-DMA test wrote
   `39 51 03 FF`, held it for 3 s, then wrote `39 51 07 FF`. The panel
   visibly dimmed and returned; both commands reported `done=1/1`. The test
   image is BOOT `0b694e96`, kernel `c198c473`, payload `252565b1`. No panel
   reset or rail write was made.
3. Only then connect the iPadOS slider, as a separate test.
   **Step 3 passed (2026-12-06):** the `Gta4lBacklight` service is published
   as `AppleARMBacklight`, and moving the Settings/Control Center brightness
   slider changes the panel through the proven DCS `0x51` path. The image is
   BOOT `8eb1c8f5`, kernel `140c51ff`, payload `5d519d7d`.
   **Step 4 passed (2026-12-06):** the combined image `2527f174` (kernel
   `fb499755`, payload `fb2cefa9`) proves the DCS sleep/wake sequence
   (`0x28` 20 ms, `0x10` 70 ms; `0x11` 120 ms, `0x29` 20 ms, then `0x51`),
   the slider and the buttons. A later report read `slp=0/0/0/0` after a
   Power lock, so the OS lock path is not brightness 0.
   **Step 5 passed (2026-12-06):** the selector-12 image `5aaedc6b` (kernel
   `98b9cccb`, payload `9c1eba71`, code `4d5697d`) turned the panel off and
   back on through `RequestPowerChange` over two cycles. The deadline line
   read `slp=0/0/0/0 pp=2/3/1/1/4/1`: two sleep requests, three wake
   requests (one initial idempotent on), four completed transitions, both
   DCS results and the brightness restore succeeded. The image still carries
   a 480 s diagnostic deadline.
   **Step 6 passed (2026-12-06):** the normal release image `a5afa428`
   (kernel `c19ff54d`, payload `c75c5b4a`, code `86dcc35`) carries
   `gta4l-backlight=1`, `gta4l-buttons-hid=1` and `gta4l-panel-power=1`,
   has no diagnostic deadline, and passed the final-kernel storage audit
   (`storage-abi-final-h7`, 190 slots/181 bindings) and the 34/34 release
   preflight. The owner booted it and reports it works fine: slider,
   lock/wake, buttons and no deadline panic. The display audit is closed;
   brightness fade, GPU and vsync remain separate.
