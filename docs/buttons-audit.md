# gta4l physical buttons audit

Status: host-only, read-only audit of the stock device tree, the stock UEFI
binaries and the mainline behavioural reference `[S]`. A read-only diagnostic
probe now exists on `display/audit-fixes` (`gta4l-handoff-audit=1`, §6); it is
built and written BOOT-only as `071812d7` (kernel `0965ab7d`, payload
`bdbc2367`) and booted once on 2026-12-06. The read-only SPMI status path and
the three key bits are now `[H]`. The HID report-2 path is `[H]` for all
three keys on the combined image `2527f174`: Power locks/wakes, Power+Volume
Up produces a screenshot, and Power+Volume Down opens the shutdown prompt.
The volume-only HUD is unavailable because the port has no audio service.
Long-press power and touch coexistence remain `[U]`.

**Resolved regression:** on the later iPadOS 18.7.12 Gen 149+ staged-app boots,
Power and both volume buttons stopped responding in iPadOS while they worked in
TWRP. The Gen 157 default-on validation image (`boot-18-defaults.img`, log
generation 157) moved the confirmed hardware services to default-on in their
drivers and restored the R1 button sequence; the owner confirmed the buttons
and R1 sequence work in iPadOS, and the log shows `GTA4L-BTN start-ok`,
state/callback/HID-report lines (`state=4` Power, `state=2` Volume Up,
`state=1` Volume Down). This no longer blocks the app or GPU branches.

Markers: `[S]` read in a pinned source, DT or disassembly; `[C]` conclusion
from `[S]` with its condition stated; `[H]` confirmed on hardware (the SPMI
status read and one press/release per key); `[U]` unresolved.

## 1. Inputs

| Input | Identity |
| --- | --- |
| Port files | `board.toml`, `porting.toml`, `docs/hardware.md`, `docs/boot-arguments.md`, `package/Gta4lKeyStoreProbe.cpp`, `package/NativeHidInput.cpp`, `package/Gta4lHidProbe.cpp` |
| Live stock FDT | `device-dump/private/gta4l-dump/live.dts` (private, outside the tracked tree; bootarg identifiers are not reproduced here) |
| Stock DTBO entry 13 | `device-dump/private/gta4l-dump/dtbo/entry13.dtb`, model "Bengal QRD", `qcom,board-id = <0x1000b 0x00>`; the only entry that also carries the fitted `djn_jdi` panel |
| `ButtonsDxe.efi` | SHA-256 `7855897d9ec5dea9f91a496b587d96af1b460325c14cdf1c710d3e4d404d25a4` |
| `PmicDxeLa.efi` | SHA-256 `db541f6302efee1546beea9b4dee9362fca5f50bcec2f494e560c150464e32ce` |
| `SPMIDxe.efi` | SHA-256 `50be2e1a0972843af5de67d4d0b80aba68634259849459897922716a25d3e254` |
| Linux reference (behaviour only, no code copied) | `limonabisi/linux-gta4l` `cf5f763f0ef8a5b4d8bb4163833cba1160c51894`: board DTS, `pm6125.dtsi`, `pmi632.dtsi`, `sm6115.dtsi`, `spmi-pmic-arb.c` (SHA-256 `320e71b64915eb4e32be90b49fd65f12da2241e877bf4f68f0c0c1eb4ab3e28d`) |
| Related audits | [pm6125-register-map.md](pm6125-register-map.md), [firmware-handoff.md](firmware-handoff.md), [spmi-0x28-analysis.md](spmi-0x28-analysis.md) |

The three EFI drivers are in the Mu-Silicium binaries tree
(`Binaries/gta4l/QcomPkg/Drivers/`) and are packaged in the firmware volume
(`Include/DXE.inc`) `[S]`.

One numbering caveat: the live bootargs' `dtbo_idx` does not address this
dump's `entry13`; the dump entry at that index is a Qualcomm Scuba IOT IDP
board with no `djn_jdi` node. The dump's `entry13` is the only entry carrying
the fitted panel and the Bengal QRD board-id, so the per-key table below
follows the entry, not the bootloader index `[S]`.

## 2. Current port state

- `board.toml` `[adt.buttons]` declares `button-names = ["hold", "voldown",
  "volup"]` and `home-button-type = 2`. That tells SpringBoard there is no
  Home button and to use gesture unlock. It does **not** show that a physical
  press reaches iPadOS, and it must be preserved `[S]`.
- `offline-key-events=1` is **not an input driver**. It is the explicit gate of
  the `AppleKeyStoreState` stand-in: `Gta4lKeyStoreProbe.cpp` requires it
  together with `aks=1` and either `/chosen/ephemeral-storage == 1` or the
  18.7.12 persistent-Data opt-in `gta4l-key-fixture=1`
  (`board.toml` comment, `docs/boot-arguments.md`, `docs/s5t-key-store-abi.md`).
  "key events" means key-store events, not key presses `[S]`.
- The vendored `NativeHidInput.cpp` already has a consumer-page report 2 (bit 0
  Menu, bit 1 Power, bit 2 Volume Increment, bit 3 Volume Decrement) and a
  weak `native_buttons_set_sink` hook. `buttonsAction` masks the incoming set
  with `0x0e`, so it only ever reports Power and the two volume bits, and it
  leaves the touch report (id 3) alone `[S]`.
- `Gta4lHidProbe.cpp` defines `native_buttons_set_sink` as an empty function
  and `native_hid_input_requested()` returns `false`. The sink is accepted and
  never called, so no key can reach HID today `[S]`.

## 3. Per-key source

All four sources agree: the live FDT, DTBO entry 13, the mainline DTS and the
stock `ButtonsDxe`/`PmicDxe` pair `[S]`.

| Key | Source | SPMI address | Bit | Pressed level | Linux code | HID report 2 bit |
| --- | --- | --- | --- | --- | --- | --- |
| Power (`hold`) | PM6125 USID 0, PON `kpdpwr` | `0x0810` (PON real-time status) | 0 | 1 | 116 | 1 |
| Volume Down (`voldown`) | PM6125 USID 0, PON `resin` | `0x0810` | 1 | 1 | 114 | 3 |
| Volume Up (`volup`) | PM6125 USID 0, PMIC GPIO 5 | `0xc410` (GPIO 5 real-time status) | 0 | 0 (active low) | 115 | 2 |

### Power and Volume Down (PON)

- Node: the PON block of PM6125 USID 0 at SPMI base `0x0800`, compatible
  `qcom,qpnp-power-on`, interrupts `kpdpwr` (peripheral 0x08, bit 0) and
  `resin` (peripheral 0x08, bit 1), both edge-both. Children: `pon_1`
  (`qcom,pon-type = 0`, pull-up 1, code 0x74) and `pon_2` (`pon-type = 1`,
  pull-up 1, code 0x72) `[S]`.
- Debounce: `qcom,pon-dbc-delay = <0x3d09>` (15,625 us) in hardware and
  `qcom,kpdpwr-sw-debounce` in the vendor driver. Mainline uses
  `debounce = <15625>` `[S]`.
- Polarity: the stock firmware reads the real-time status byte and stores the
  bit **without inversion** (`ButtonsDxe` poll function around `0x39e8`, calls
  `PmicPONProtocol` whose implementation in `PmicDxeLa` is around `0xdb48`),
  so a set bit means pressed `[S]`.
- The PMI632 PON node (USID 2) has no interrupts and no key children; it is not a
  key source `[S]`.
- `KPDPWR` and `RESIN` also feed the PMIC hard-reset timers in the same block.
  A read-only poll leaves them untouched `[C]`.

### Volume Up (PMIC GPIO)

- Node: `gpio-keys` child `vol_up`, `gpios = <&pm6125_gpios 5 ACTIVE_LOW>`,
  `debounce-interval = 15`, wakeup source. GPIO 5 is zero-based index 4,
  SPMI peripheral `0xc4`, interrupt `pm6125_gpio5` (peripheral 0xc4, bit 0).
  Pin state: `function = normal`, `input-enable`, `bias-pull-up`,
  `power-source = 0` `[S]`.
- `ButtonsDxe` configures this pin as an input, reads it through
  `PmicGpioProtocol` (real-time status, bit 0) and **inverts** it: the stock
  code compares the read value with 1 and stores "not equal", so pressed means
  the line reads 0 `[S]`.
- It is **not** a TLMM GPIO and not a PON input `[S]`.

### Not present

No Hall sensor, lid or folio switch, or fourth key node exists in the live FDT.
The only `linux,code` entries are the three above `[S]`.

## 4. SPMI path and firmware handoff

- Controller: `qcom,spmi-pmic-arb`, `qcom,ee = 0`, `qcom,channel = 0`;
  windows `core 0x01c40000`, `chnls 0x01e00000`, `obsrvr 0x03e00000`,
  `intr 0x03f00000`, `cnfg 0x01c0a000`; summary interrupt GIC SPI 183
  (see [pm6125-register-map.md](pm6125-register-map.md)) `[S]`.
- `ButtonsDxe` is a polled driver: no interrupt registration, only the two
  status reads per cycle `[S]`.
- At `ExitBootServices` `PmicDxe` writes `0xff` to registers `0x16` and `0x14`
  (interrupt enable clear and latched clear) of the peripherals it lists, and
  `SPMIDxe` clears the arbiter access-enable bit and pending status
  ([firmware-handoff.md](firmware-handoff.md),
  [spmi-0x28-analysis.md](spmi-0x28-analysis.md)). Which peripherals are in
  that list is runtime configuration and is not known `[U]`.
- Reading a status register through the arbiter **observer** channel is a read
  and, in the Linux v5 arbiter, needs no write-owner check. Interrupt delivery
  would additionally need the peripheral's write owner to be this execution
  environment and its trigger and enable registers reprogrammed after the
  handoff clear `[C]`.
- The recommended first shape is therefore the one already proven for touch:
  a polled thread, no GIC route `[C]`.
- Press and release handling: keep one debounced state per key, require the
  same sample for roughly 15-20 ms (the DT debounce values are 15 ms), report
  only on a state change, support several keys held together, and never leave a
  bit set after a failed read `[C]`.

## 5. Unresolved

- Whether the PM6125 GPIO 5 input enable and pull-up survive the handoff
  unchanged `[U]`.
- APID and write-owner entries for peripherals `0x08` and `0xc4` at runtime `[U]`.
- Real switch bounce on this unit, and the exact polling period that catches a
  short tap `[U]`.
- Whether a report-2 press on the combined keyboard and digitizer HID device
  leaves touch and gesture unlock unchanged `[U]`.
- Wake, long-press power menu and shutdown/reset behaviour `[U]`.
- Other panel variants: the key wiring is board-level, not panel-level, and
  DTBO entry 13 is the only entry carrying `djn_jdi`, so no per-panel
  difference is expected, but no other unit was read `[C]`.

## 6. First acceptance test (step 1 run 2026-12-06)

**Step 1 passed.** The owner pressed Power, Volume Down and Volume Up in that
order. The probe reported SPMI v5 (`0x50010000`), 256 APIDs and `err=0`;
Power, Volume Down and Volume Up each produced exactly one press and one
release (`pwr=1/1`, `vdn=1/1`, `vup=1/1`). The final status bytes were
PON `0x00` and GPIO5 `0x01`, i.e. all released. Bounce was not separately
recorded; the counts are raw edges.

The first step is implemented by the read-only `gta4l-handoff-audit=1` probe:
it builds the arbiter APID map, polls `0x0810` and `0xc410` for 20 s, counts
raw press/release transitions per key, and panics with the counts and the last
status bytes. The SPMI observer command word is the only MMIO store. The probe
is built and written BOOT-only; the boot is pending.

1. Read-only diagnostic boot, no HID: resolve the two peripherals, poll
   `0x0810` and `0xc410`, and report one transition per press and release for
   each key (Power bit 0 and Volume Down bit 1 go 0, 1, 0; Volume Up bit 0
   goes 1, 0, 1). Record bounce.
2. Connect the sink to HID report 2 with `home-button-type = 2` unchanged.
   Require exactly one press and one release per key, no duplicates, no stuck
   key, and no change to touch or gesture unlock.
   **Power passed (2026-12-06):** the HID test image `dc6ad41c` (kernel
   `d6d3b6c4`, payload `c0cfe508`, `gta4l-buttons-hid=1`) booted; a Power
   press blanked/locked the system, so the SPMI poll -> `NativeHidInput`
   report-2 sink path works. The combined H6 image `2527f174` restored the
   HID bridge; buttons and panel sleep/wake work in that image. Volume Up
   was then verified through the screenshot chord (Power+Volume Up), which
   produced a screenshot, so its report-2 bit is delivered and consumed.
   Volume Down was verified through Power+Volume Down, which opened the
   shutdown prompt. The volume-only HUD is unavailable without audio. The
   black screen instead of a powered-off panel was the then missing panel
   power/backlight, not the button path. Touch and gesture unlock were not
   separately reported.
3. Treat wake and long-press power as separate later tests.
