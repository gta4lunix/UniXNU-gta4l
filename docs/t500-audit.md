# gta4l SM-T500 (gta4lwifi) support audit

Status: host-only source and hardware-log audit comparing the SM-T500 (`gta4lwifi`, 32 GB Wi-Fi test unit) against the SM-T505N (`gta4l`, 32 GB LTE reference unit) on iPadOS 17.7.11 (`21H461`) `[S]`/`[H]`. No code, policy, firmware, or disk image was built or flashed for this document.

Markers: `[S]` read directly in a checked-in source file, script, binary config, or patch; `[C]` conclusion derived directly from `[S]`; `[H]` observed in the SM-T500 deadline-panic screen photo or earlier SM-T505N hardware runs; `[U]` unresolved pending hardware validation on current `main`.

---

## 1. Audited Inputs

| Input | Identity |
| --- | --- |
| Port config & storage | `board.toml`, `package/Gta4lEmmcBlock.h`, `package/Gta4lEmmcBlock.cpp`, `scripts/test-gta4l-board-userdata.py` `[S]` |
| KeyStore, display & panel code | `package/Gta4lKeyStoreProbe.cpp`, `package/Gta4lLegacyDisplayProbe.cpp`, `package/Gta4lHimaxTouch.c`, `package/Gta4lNovatekTouch.c`, `package/Gta4lDsiBrightness.c` `[S]` |
| Kernel diagnostic patches | `patches/xnu/gta4l-legacy-display-panic.patch`, `patches/xnu/gta4l-s5z22-diagnostics.patch`, `patches/xnu/gta4l-s5z26-diagnostics.patch`, `patches/xnu/gta4l-s5z37-readahead.patch` `[S]` |
| Shared UniXNU & firmware | `UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp`, `Mu-Silicium/Platforms/Samsung/gta4lPkg/Library/MemoryMapLib/MemoryMapLib.c`, `Mu-Silicium/Platforms/Samsung/gta4lPkg/Include/DXE.inc` `[S]` |
| TWRP & Linux references | `twrp-gta4l/device/samsung/gta4l/twrp_gta4lwifi.mk`, `twrp-gta4l/device/samsung/gta4l/BoardConfig.mk`, `docs/archlinux-gta4l-evidence.md` `[S]` |
| Existing port audits | `docs/touch.md`, `docs/brightness-audit.md`, `docs/buttons-audit.md`, `docs/storage.md`, `docs/history.md`, `docs/building.md`, `docs/memory-map.md`, `docs/boot-dtb-provenance.md` `[S]` |
| SM-T500 test evidence | External SM-T500 bring-up summary (2026-12-05, based on a fork fast-forwarded to `c7488f9`) and an SM-T500 `gta4l s5z26` deadline-panic photo (`up=214`) `[H]`/`[U]` |

---

## 2. Hardware-Confirmed Working Subsystems on SM-T500 (`[H]`)

The `up=214` SM-T500 deadline-panic screen photo establishes that all core SoC, memory, storage, verified-root, thermal, and early display handoff paths behave identically to SM-T505N:

| Subsystem | Observed SM-T500 Panic Fields (`up=214`) | Proven Hardware State |
| --- | --- | --- |
| Timer, 8-core SMP & SPI-IPIs | `ti=19 n=27575@214s sgi=200828/200725 spi=0/0 smp=7/1:07777777 ib=536/1`, `c=2679/2218/1902/1137/796/781/611` | EL1 virtual timer PPI 3 (`INTID 19`), all 7 secondaries (`4× A53 + 4× A73`) online, SPI-IPIs `536..543` working `[H]` |
| CPUfreq (`qcom,cpufreq-hw`) | `mhz=1305/1305/1305/1305/300/300/300/299`, `cf=7/2995,8/2995`, `mhz2=1804/1804/1804/1804/2015/2015/2015/2015` | Stock bootloader left A73 at `300 MHz`; `gta4l-cpufreq=1` raised both clusters to `1804 / 2015 MHz` `[H]` |
| TSENS thermal | `t=429/411/398` | Sensors 12, 10, 14 read `42.9 / 41.1 / 39.8 °C` `[H]` |
| eMMC & VerifiedRoot (`SHNGROOT`) | `owner-root: trust=1 apple=80 decision=1 accepted=1 ro=1 drv=online=1 win=2 errors=0 mount=1 st=2`, `emmc=187893 vrfy=953334`, `bad=0`, `bw=8/8/0/1/0/20` | Both `OS` and `SystemOS` windows matched GPT, passed hash verification (`bad=0`), and mounted R/O root on 8-bit HS SDR `[H]` |
| APFS Data container | `data=524288/453907/453907`, `enospc=0` | 2 GiB APFS Data volume mounted cleanly with `enospc=0` (`524,288` 4 KiB blocks) `[H]` |
| GOP & Legacy display init | `dsp=10/0/1/1/1/1/0 1200x2000 s0/1 sw=4850/0/1 p0/0 w0/0/0 f0` | Firmware GOP framebuffer (`0x5c000000`, `1200×2000`) and Legacy display client init reached stage `10` with `0` prepare/validation failures `[H]` |
| Core userland daemons | `a=11111`, `pres=cd1/la0/cs1/loc1/ids1/kbd1`, `pid1=launchd` | `logd`, `configd`, `backboardd`, `SpringBoard`, `mediaserverd`, `chronod`, `contextstored`, `locationd`, `identityservicesd`, `keybagd` all running `[H]` |
| Touch (expected mismatch) | `gta4l t1: st=4/-6 id=00000000` | Himax HX83102E probe failed cleanly at chip ID (`-6`) because the test unit uses a Novatek panel `[H]`/`[C]` |

---

## 3. Confirmed Real SM-T500 Differences and Gaps

### 3.1 `userdata` GPT placement (`WINDOWS valid=0 reason=15`) `[S]`/`[H]`

- Before this branch, `board.toml` and `package/Gta4lEmmcBlock.h` carried SM-T505N's `userdata` placement as a compile-time model: first LBA `0xe7fc00` (`15,203,328`), last LBA `0x3a3dfde` (`61,071,326`), `45,867,999` 512-byte sectors (`23,484,415,488` B).
- `waitUserdataMedia()` and `storeVerifyGpt()` matched the partition by that exact base byte offset and size, so any other layout failed with `GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA = 15` (`package/Gta4lEmmcBlock.h:886`).
- On the audited 32 GB SM-T500 test unit, `userdata` starts `0xbc00` sectors (~23.5 MiB) earlier (mutation control in `scripts/test-gta4l-board-userdata.py:166` already notes `0xe74000` as a prior pre-audit value):
  - First LBA `0xe74000` (`15,155,200`), last LBA `0x3a3dfde` (`61,071,326`), `45,916,127` sectors (`23,509,057,024` B).
- **Design implication `[C]`/implemented `[S]`:** A build-time `sm-t500-32gb` constant would unblock a 32 GB SM-T500, but still fail on **64 GB SM-T500** SKUs where `last_lba` increases. `Gta4lEmmcBlock::discoverUserdata()` now reads both GPT copies through the existing CRC checks, takes the single entry named `userdata`, and requires it to end on the GPT's last usable sector; the store, its reserve and the log window all take their geometry from that. One kernel binary covers SM-T505N, 32 GB SM-T500 and 64 GB SM-T500. The board values remain the host-build reference for the SM-T505N layout. On the SM-T500 (panel `nt36523_hlt_auo`) the combined GPT and touch diagnostic ran on 2026-12-08: `gpt=15155200+45916127 v=1`, the NT36523 identified and its firmware booted to NORMAL_RUN (`rs2=a3`, `fi2=1`, `fw=05`), one IRQ edge was seen and a held finger produced a valid contact at (752, 920). On the SM-T505N the GPT change was booted on 2026-12-07 (kernel `7ba54237`, BOOT `4865027f`): root published and the log window recorded `GTA4L-EMMC GPT: userdata=15203328+45867999 slots=84 used=80`, generation 2, 183 blocks, 0 missing and 0 torn `[H]`. The SM-T500 boot is pending.

On 2026-12-11 the SM-T505N booted with no firmware in BOOT and no container in userdata: the kernel read the panel token from the bootloader device tree, followed `super` to `vendor`, parsed the dynamic-partition metadata, walked ext4 to `/firmware/Himax_firmware_djn_jdi.bin`, matched the pinned hash and brought touch up. Boot to lock screen 3:00. The same image carries no panel token and no firmware, so the SM-T500 uses the same file.

On 2026-12-10 the same unit reached iPadOS with a booted 6 GiB store, but touch was dead: the frame decoder still gated on the trailing byte (which is not a usable checksum here) and the Novatek token returned before the call that starts the HID device, so no sink existed. With both fixed, `nt_poll` frames decode contacts and the digitizer drives the lock screen `[H]`. Separately, the first mode-2 store init on this unit was refused while the 48 MiB record area still held Android data; zeroing that area (header plus records, relative blocks `2319354`+`12289`) let it initialize. The refusal reason is now printed in the Data-mount panic (`why=`/`oc=`/`sm=`/`ps=`).

### 3.2 Panel and touch controller variants (`Novatek NT36523` / `FocalTech FT8201AB`) `[S]`/`[H]`

- As catalogued in `docs/touch.md:79-145`, Samsung shipped the SM-T500 family with 15 panel variants across Himax (`hx83102e_*`/`hx83102_inx_fhd`), Novatek (`nt36523_*`), and FocalTech (`ft8201ab_*`).
- Recovery on the audited SM-T500 bound `NVT-ts` at `spi0.0` with `novatek_ts_fw_hlt_auo.bin` (PID `720E`) `[H]`.
- `package/Gta4lHimaxTouch.c` only supports Himax HX83102E (and pulses GPIO 31 on ID failure when `gta4l-touch-reset=1`). `package/Gta4lNovatekTouch.c:1-16` is a stage-1 diagnostic probe (`gta4l-touch-nt=1`) that prints `gta4l nt:` and panics without reporting contacts. Non-touch bring-up on non-Himax units should disable Himax (`gta4l-touch=0 gta4l-touch-hid=0`).

### 3.3 DSI brightness encoding across non-Himax panels `[S]`/`[U]`

- Per `docs/brightness-audit.md:148-170`, Novatek `NT36523` panels (`hlt_auo`, `lce_panda`, `lide_hsd`, `txd_inx`) use `bl-inverted-dbv` with DCS `51 07 FF` (`0x2d..0xfff`), matching `package/Gta4lDsiBrightness.c:58-63` (`[C]`, untested on SM-T500 hardware `[U]`).
- FocalTech `ft8201ab` (`bl-ft8201ab-dbv`, `51 FF 0F`) and `hx83102_inx_fhd` (`51 0F FF`) use different DBV byte orderings and are not yet handled by `Gta4lDsiBrightness.c`.

### 3.4 Host UEFI compiler version (`Clang 23.1.5` vs `22.1.8`) `[S]`/`[U]`

- The SM-T500 report observed Clang `23.1.5` inflating the Mu-Silicium inner FV (`10,711,040` B vs `8,335,360` B under `22.1.8`) and hitting a DXE allocation failure at `ShmBridgeDxeLA` (`Mu-Silicium/Platforms/Samsung/gta4lPkg/Library/MemoryMapLib/MemoryMapLib.c:14` reserves `40 MiB` for `DXE Heap`; `Include/DXE.inc:93` loads `ShmBridgeDxeLA` last).
- This is a host toolchain regression rather than an SM-T500 hardware difference: commit `b3abae9` (`docs/firmware-build-recipe.md`) already pins the known-good Mu-Silicium build to Clang `22.1.8`.


### 3.5 Live bootloader command line (`/proc/cmdline` in TWRP) `[H]`

The audited 32 GB SM-T500 reports these bootloader values (device-unique
serial, unique-number and DID fields removed):

| Field | Value | Consequence |
| --- | --- | --- |
| `androidboot.em.model` | `SM-T500` | The model exists at the bootloader level; it does not reach XNU because UniXNU bakes its own command line |
| `msm_drm.dsi_display0` | `qcom,mdss_dsi_nt36523_hlt_auo_video` | The panel is `nt36523_hlt_auo`; the `hlt_auo` firmware and `gta4l-touch-nt-panel=hlt_auo` are the matching pair |
| `androidboot.dtbo_idx` | `9` | The T500 selects DTBO entry 9, not the T505N `djn_jdi` entry 13 |
| `androidboot.dram_info` | `…,3G` | This unit is the 3 GB SKU; the 4 GB question stays open |
| `androidboot.baseband` | `msm` | Present on the Wi-Fi model, so it is not a cellular discriminator |

---

## 4. False Positives and Red Herrings Ruled Out

### 4.1 "SpringBoard setup RPC / display bug caused missing first frame (`f0`, no `SwapBegin`)" `[S]`/`[H]`

Three independent faults present on the audited run explain why `f0` (zero frames swapped) occurred without any SM-T500 or SpringBoard display defect:

1. **`aks=0/-1/0/0/0/0` — `AppleKeyStoreState` was disabled on the photographed boot `[S]`/`[H]`:**
   In `package/Gta4lKeyStoreProbe.cpp:358-366`, `native_keyevents_stage` stays `0` with `status = -1` only when `offline-key-events=1` and/or `aks=1` are missing from `kernel_args` (neither was present in `board.toml` at `c7488f9`). Without `AppleKeyStoreState`, `MobileKeyBag` / `SpringBoard` cannot query unlock or device state (`docs/s5t-key-store-abi.md`).
2. **Premature deadline on a stale non-DDR52 tree `[S]`/`[H]`:**
   The audited fork was based on `c7488f9` (2026-12-02), **59 commits behind** PR #8's merge (`581019c`: DDR52, ADMA2 writes, FairGate, `p8` `board.toml`) and ~124 commits behind `main` (`6e23724`). On the `up=214` photo:
   - `bw=8/8/0/1/0/20` (HS 8-bit SDR; SM-T505N itself took **316–350 s** to first frame before DDR52 + warmed Data, per `docs/storage.md:494-516` and `docs/history.md:23`).
   - `ready=154`, `st=160/-1/-1` (`SpringBoard` did not launch until **160 s**, leaving only **54 s** before `up=214`).
   - `wi:` timestamps show `backboardd` (`pid=56`) actively configuring work intervals through **211.455 s** (~2.5 s before panic).
   - `w=0/0/-,2/1/S` shows `SpringBoard` main thread was **not** in a blocked IPC wait (`waiting=0`) while `backboardd` was normally idle in port-set wait (`S`). Similarly, the later `238.056 s` trace described in the SM-T500 report shows SpringBoard main thread 458 moving across display service -> CoreFoundation -> BoardServices -> `SpringBoardHome` (`803` RPC samples, `69` ordinary receives) right up to the `210 s` deadline trigger rather than deadlocking.
3. **`v0/60/0/0/0/1/0` (`vsyncEvents[5] = 0`) `[S]`/`[H]`:**
   Per `package/Gta4lLegacyDisplayProbe.cpp:618-620` and `NativeLegacyDisplay.cpp:48,284`, `vsyncEvents[5] = 0` means fixed-rate `IOMFBDisplayRefresh` properties (`sheng-vsync-fixed=1`) were not published on that boot.

### 4.2 Selector 79 (`0x40` / `0x4d`) emulation `[S]`

- On the photo, `fbmode: 2 56/79:4d@0+1580:7=2c7>2c7 56/79:40@0+44:7=2c7>000` reflects local `GopFramebuffer` edits in the tester's tree.
- Working SM-T505N never implements selector 79 in `GopFramebuffer` or `package/Gta4lLegacyDisplayProbe.cpp:483-487` (`0x40` and `0x4d` both return `kIOReturnUnsupported` / `0x2c7` on SM-T505N and are only logged). Only selector 12 (`RequestPowerChange`) was hooked later (`4d5697d`, on `main`) for lock/wake DCS sleep/wake; neither selector is required for the first rendered frame.

### 4.3 `ButtonsDxe` patching and "empty 24 MiB DTBO" `[S]`/`[H]`

- The SM-T500 report's own SHA-256 readback confirmed the booted image still contained stock `ButtonsDxe.efi` (`7855897d9ec5…`, matching `docs/buttons-audit.md:25`) and a non-empty DTBO.
- XNU physical button handling (`gta4l-buttons-hid=1`) polls PM6125 SPMI observer registers (`0x0810` / `0xc410`) directly (`docs/buttons-audit.md:66-108`) and does not depend on `ButtonsDxe`.

### 4.4 Fixes already landed upstream / on `main` `[S]`

- Idempotent DTB node patching in `bootimg.py`: landed in `UniXNU` (`24593a9`).
- Entry-probe / panic-screen cave restoration: landed in `UniXNU` (`04a1547`, `5bf5fe8`).
- Full PR #8 storage stack (`gta4l-emmc-ddr52=2`, ADMA2, FairGate) and PR #11 display fixes (Cached copy, backlight, buttons, selector-12 power, `[adt.defaults.u32] sleep-disabled = 1`): all on `main` (`6e23724`).

---

## 5. Unresolved SM-T500 Items (`[U]`)

| Item | Why Unresolved | Verification Needed |
| --- | --- | --- |
| `notouch-210s` boot status | Only summarized; no `aks=` / `ti=` / `v` lines printed | Inspect `notouch-210s` panic/trace for `aks=3/0` and `v.../.../1` before concluding any stall `[U]` |
| First frame on current `main` (`6e23724`) | Tester ran stale `c7488f9` with 210 s deadline | Re-test `main` with `gta4l-touch=0 gta4l-touch-hid=0`, T500 `userdata` LBAs, and no 210 s deadline (or `>=480 s`) `[U]` |
| Linux `go-apfs-v2` 2 GiB Data seed | `docs/building.md:32` flags `go-apfs-v2` as untested through first frame | If a `main` boot stalls past `aks=3/0`, A/B test against a known-good seed `[U]` |
| DDR52 + ADMA2 on SM-T500 eMMC | Audited photo ran `bw=8/8/0/1/0/20` (pre-DDR52 SDR) | Boot `main` (`gta4l-emmc-ddr52=2`) and verify eMMC vendor compatibility + readback `[U]` |
| 64 GB eMMC & 4 GB RAM SKUs | Only 32 GB / 3 GiB SM-T500 tested; the live command line confirms this unit is 3 GB (`dram_info=…,3G`) | Read GPT `last_lba` and EFI memory map / `BIG RUN` on 64 GB / 4 GB units (`board.toml` assumes 3 GiB banks + `owned_memory_size = 0x7c000000`) `[U]` |
| SM-T500 `BOOT` partition size | `board.toml:294` assumes `100,663,296` B (`96 MiB`) | Verify raw GPT `boot` entry size from SM-T500 `[U]` |
| SM-T500 buttons & NT36523 backlight | Never exercised past first frame | Test `gta4l-buttons-hid=1`, `gta4l-backlight=1`, `gta4l-panel-power=1` on `main` `[U]` |
| Novatek NT36523 & FocalTech touch | Only Himax `djn_jdi` has an HID touch driver | Run `gta4l-touch-nt=1` probe, then implement full NT36523 / FT8201AB touch driver `[U]` |

---

## 6. Recommended SM-T500 Bring-Up Sequence

1. **Rebase onto `main` (`6e23724`)** and drop local selector-79 / `GopFramebuffer` modifications so `offline-key-events=1`, `aks=1`, `sheng-pmgr=2`, `sheng-vsync-fixed=1`, DDR52/ADMA2, FairGate, and PR #11 display fixes are all active.
2. **`userdata` geometry (`[S]`, no per-model image):** `Gta4lEmmcBlock::discoverUserdata()` resolves the live partition from the verified GPT by name, so the SM-T500 needs no build-time LBA override. Keep the SM-T505N values in `board.toml` as the host-build reference; a 64 GB table is still unverified. A probe image with `gta4l-emmc-gpt=1` reports the discovered bounds from the panic screen and needs no installed iPadOS `userdata`, so the tester can qualify a wiped or Android unit.
3. **Qualify headless first frame:** boot with `gta4l-touch=0 gta4l-touch-hid=0` and **no** 210 s deadline (use release args or `>=480 s`) to verify first frame, DDR52, buttons, and NT36523 backlight/lock-wake.
4. **Bring up Novatek NT36523 touch separately:** verify chip ID/CRC with `gta4l-touch-nt=1` before adding HID contact reporting.
