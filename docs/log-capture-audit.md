# gta4l log-capture audit

Status: host-only, read-only audit of `gta4l` firmware/kernel/recovery logging against the UniXNU log-capture contract (`UniXNU/docs/porting/log-capture.md`) `[S]`. The original audit shell had no `adb`; a later read-only TWRP session (2026-12-07) verified the implemented window bit-for-bit and closed the `ramoops` question (`[H]`, §8). The §5.2 recommendation is implemented behind `gta4l-log=1`, host-gated and booted once.

Markers: `[S]` read directly in a checked-in source file, script, firmware config, or DT/GPT capture; `[C]` conclusion derived directly from `[S]`; `[H]` confirmed in prior on-device boots; `[U]` unresolved pending hardware test.

---

## 1. Audited Inputs

| Input | Identity |
| --- | --- |
| UniXNU log-capture contract | `UniXNU/docs/porting/log-capture.md` (`https://unixnu.com/porting/log-capture`), plus `UniXNU/package/UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.inf`, `UniXNU/package/UniXNUPkg/UniXNUPkg.dec`, `UniXNU/scripts/unixnu/payload.py`, `UniXNU/patches/xnu/zzz-boot-progress.patch` `[S]` |
| Port configuration & storage | `board.toml`, `package/Gta4lEmmcStore.h`, `package/Gta4lEmmcBlock.h`, `package/Gta4lEmmcBlock.cpp`, `scripts/audit-gta4l-emmc-data-store.py` `[S]` |
| Kernel panic screen & ADT | `scripts/gta4l-panic-screen.c`, `scripts/patch-gta4l-entry-probe.py`, `scripts/make-gta4l-adt.py` `[S]` |
| Port docs | `docs/flashing.md`, `docs/hardware.md`, `docs/boot-arguments.md`, `docs/storage.md`, `docs/memory-map.md`, `docs/firmware-build-recipe.md` `[S]` |
| Mu-Silicium UEFI platform | `Mu-Silicium/Platforms/Samsung/gta4lPkg/gta4l.dsc`, `gta4l.fdf`, `Include/DXE.inc`, `Library/MemoryMapLib/MemoryMapLib.c`, `Silicon/Silicium/SiliciumPkg/SiliciumPkg.dsc.inc`, `Common/Mu/AdvLoggerPkg`, `Common/Mu/MsGraphicsPkg` `[S]` |
| TWRP & captures | `twrp-gta4l` (`3.7.1_12-gta4lunix` with ADB root, raw block access, and read-only APFS mounts), plus captured SM-T505N `live.dts` and `gta4l-gpt.bin` (device identifiers omitted) `[S]` |

---

## 2. Stage-by-Stage Gap Matrix

| `log-capture.md` Stage | Current `gta4l` Status | Gap Summary |
| --- | --- | --- |
| §1–2 Firmware log exporter (`AdvancedLogDxe` + OneSend QR) | **Missing** `[S]` | Mu `AdvLoggerPkg` & `QrEncoderLib` exist in `Mu-Silicium/Common/Mu`, but `gta4l.dsc`/`gta4l.fdf` do not wire `AdvancedLogDxe.inf`, `PcdUniXNUDeviceModel`, or `tools = true` |
| §3 Kernel handoff diagnostics | **Working (panic screen + eMMC `msgbuf` window)** `[S]`/`[H]` | `panic_screen = true` + `gta4l-deadline=`/`gta4l-sample=`/`gta4l-emmc-stats=` capture compact summaries without UART; `gta4l-log=1` now keeps the full `msgbuf` (`dmesg`) in the eMMC window (§8) |
| §4 Persistent log writer & reader | **Working (implemented and booted)** `[S]`/`[H]` | `twrp-gta4l` provides ADB root and raw `/dev/block/by-name/*`, so no Linux CDC-ACM reader is needed; the raw eMMC window, XNU ring writer, read-only pull and host decoder are in place (§8) |
| §5 Manual capture cycle | **Working (TWRP read-only hash/overlay workflow)** `[S]`/`[H]` | Used for BOOT readbacks and `SHNGDATA` overlay pulls; `scripts/pull-gta4l-log.sh` adds the `dd` raw log pull and `scripts/decode-gta4l-log.py` the host decoder (§8) |
| §6 Automated reboot cycle (`fastboot boot`) | **N/A (Samsung ABL & owner-boot policy)** `[S]` | Samsung ABL lacks Qualcomm `fastboot boot`, and `docs/flashing.md:23-25` reserves all reboots for the physical device holder `[S]` |

---

## 3. Stage 1–2: Firmware Log Export (`AdvancedLogDxe` + OneSend QR)

- **Present in tree `[S]`:**
  - `UniXNU/package/UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.inf` (consumes `gAdvancedLoggerProtocolGuid`, produces `gUniXNUMenuPluginProtocolGuid`).
  - Required Mu libraries exist in `Mu-Silicium/Common/Mu/`: `AdvLoggerPkg/Library/AdvancedLoggerAccessLib/AdvancedLoggerAccessLib.inf`, `MsGraphicsPkg/Library/QrEncoderLib/QrEncoderLib.inf`, `BaseDebugLibAdvancedLogger.inf`, and `AdvancedLoggerLib/Dxe/AdvancedLoggerLib.inf`.
- **Missing in `gta4l` `[S]`:**
  1. `Mu-Silicium/Platforms/Samsung/gta4lPkg/gta4l.dsc` and `gta4l.fdf` do not include `UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.inf`, map `AdvancedLoggerAccessLib` / `QrEncoderLib`, or route `DebugLib` through an `AdvLoggerPkg` producer (`SiliciumPkg/SiliciumPkg.dsc.inc:162-166` selects `FrameBufferSerialPortLib` or `BaseDebugLibNull`).
  2. `gta4l.dsc` does not set `gUniXNUPkgTokenSpaceGuid.PcdUniXNUDeviceModel|"gta4l"` (defaults to `"UniXNU"` in `UniXNU/package/UniXNUPkg/UniXNUPkg.dec:52`).
  3. `board.toml` `[payload]` does not set `tools = true` (`UniXNU/scripts/unixnu/payload.py:364-365`).
- **Caveats `[S]`/`[C]`:**
  - `MemoryMapLib.c:24` (`Log Buffer`, `0x5FFF7000`, `32 KiB`) is Qualcomm's runtime log region, not the Mu `AdvLoggerPkg` memory buffer.
  - Because `gta4l.fdf` compresses `FVMAIN` into `FVMAIN_COMPACT`, adding `AdvancedLogDxe` and QR/logger libraries grows the decompressed inner FV. Keep Clang/LLD pinned to `22.1.8` (`b3abae9`) so `DXE Heap` (`40 MiB`, `MemoryMapLib.c:14`) does not run out before `ShmBridgeDxeLA` (`Include/DXE.inc:93`).

---

## 4. Stage 3: Kernel Handoff & Panic Screen

- **Working `[S]`/`[H]`:**
  - `board.toml:180,183` enables `panic_screen = true` and `scripts/patch-gta4l-entry-probe.py` (`scripts/gta4l-panic-screen.c`), rendering early entry checkpoints and compact diagnostic panic lines on the GOP framebuffer (`gta4l-deadline=`, `gta4l-sample=`, `gta4l-emmc-stats=`; `docs/boot-arguments.md:62-70`).
- **Gap `[S]`:**
  - `board.toml:185` passes `serial=3` and `live.dts` carries `earlycon=msm_geni_serial,0x4a90000`, but tablet bring-up has no wired UART adapter. Without persistent storage logging, full `msgbuf` (`dmesg`) text, pre-panic driver logs, and hang traces (where no panic screen triggers) are lost.

---

## 5. Stage 4: Persistent Log Storage & TWRP Recovery Reader

### 5.1 Reader environment: TWRP already satisfies `log-capture.md §4` (`[S]`)

- Unlike ports that build a minimal Linux CDC-ACM reader kernel, `gta4l` already runs `twrp-gta4l` (`3.7.1_12-gta4lunix`) on `RECOVERY` with:
  - Rooted `adb shell` access and direct raw block device reads (`/dev/block/by-name/userdata` etc.) `[S]`.
  - Built-in read-only APFS FUSE mounts (`APFS OS` at `0x104400`, `APFS SystemOS` at `0x16a600000`, `docs/storage.md:1259-1287`) for verifying installed OS/SystemOS cryptex files without touching writes `[S]`.
- Reconstructing the `SHNGDATA` 6 GiB two-copy page overlay just to read logs is unnecessary overhead when a raw fixed eMMC log window can be pulled directly via `dd` in seconds `[C]`.

### 5.2 Candidate log regions against `gta4l` storage geometry (`[S]`)

On SM-T505N (`gta4l-gpt.bin` + `package/Gta4lEmmcStore.h:34-41`), `userdata` spans LBAs `0xe7fc00..0x3a3dfde` (`45,867,999` sectors = `5,733,499` 4 KiB blocks, `21.872 GiB`):

| `userdata` / Device Region | Size | LBA Range (512 B) / Phys Addr | Notes |
| --- | --- | --- | --- |
| `SHNGROOT` (`OS` + `SystemOS` + `.vroot`) | `8.807 GiB` (`0x2339e5000`) | `userdata` 4 KiB blocks `0..2,308,580` | Signed verified-root image + `4 MiB` guard (`1,024` blocks) `[S]` |
| Unallocated middle gap | `14.6 MiB` (`3,733` blocks) | Between guard and `SHNGDATA` | Too small / tight if `SHNGROOT` grows `[S]`/`[C]` |
| `SHNGDATA` (6 GiB two-copy store) | `12.047 GiB` (`3,158,017` blocks) | `0x2025fd0..0x383dfd7` | Protected by `Gta4lEmmcStore.c`; do not overload `[S]` |
| **`SHNGDATA` tail reserve (`GTA4L_EMMC_STORE_DEFAULT_RESERVE_MIB`)** | **`1,024 MiB` (`262,144` blocks)** | **`0x383dfd8..0x3a3dfde`** (`2,097,159` sectors) | **Unused tail inside `userdata` (`Gta4lEmmcStore.h:34-38`) `[S]`** |
| Dedicated Samsung GPT partitions (`log`, `debug`, `cache`) | `64` / `10` / `200 MiB` | `0x1e1a00..`, `0xe7ac00..`, `0xdec000..` | Outside `userdata`; breaks `userdata`-only write rule (`storeVerifyGpt`) `[S]` |
| `ramoops@71300000` (`live.dts:493-500`) | `1 MiB` (contiguous DRAM) | `0x71300000..0x71400000` | Reserved in `scripts/make-gta4l-adt.py:33`; TWRP attaches it at `/sys/fs/pstore`, but a cold power-cycle leaves DRAM bit-rot in `console-ramoops-0` (`hEalth@2.1-cerv`), so it is not a log store `[H]` |

**Recommendation `[C]`:** Carve a small fixed raw log window (for example `16 MiB` = `4,096` 4 KiB blocks, matching a fraction of the `1,024 MiB` reserve) at a fixed offset inside `userdata`'s tail reserve, strictly above `storePlan.last_lba` and verified by `storeVerifyGpt()`.
- Preserves the `userdata`-only media boundary (never touches Samsung partitions).
- Leaves >1,000 MiB of tail reserve free and stays completely disjoint from `SHNGROOT` and `SHNGDATA`.
- Avoids depending on SM-T505N vs SM-T500 hardcoded LBAs once derived relative to `partition_first_lba` / `partition_last_lba`; the merged driver now discovers `userdata` by its GPT name and gates on the partition ending at the last usable sector, so the window and the store follow the live layout on both models `[S]`.
- **`ramoops` is not a complement:** the live check closed the retention question with DRAM bit-rot after a cold power-cycle, so the eMMC window is the only trustworthy path `[H]`.

### 5.3 Kernel writer design aligned with `log-capture.md §4` (`[S]`/`[C]`)

1. **Reuse `Gta4lEmmcBlock`'s ADMA2 4 KiB write path (`storeGate` + `storeVerifyGpt`):** enforce an independent, fail-closed LBA bounds checker (`[log_first_lba, log_last_lba]`) strictly disjoint from `SHNGROOT` and `SHNGDATA`, independent of `gta4l-data-persist` mode.
2. **Structured binary layout:** 4 KiB header (magic, version, `build-tag` / boot ID, write count/status, message-buffer byte offset & length), periodic diagnostic checkpoints/snapshots, and a bounded `msgbuf` region.
3. **Incremental flush + panic flush:** mimic `log-capture.md:182-187` — flush only new `msgbuf` blocks on a low-rate ticker (~7 KiB/s or a few KiB per second to avoid contending with `SHNGDATA` / verified-root reads) and flush the latest window synchronously on panic / `gta4l-deadline=`.
4. **Tail-preservation pitfall (`UniXNU` reference record):** when `msgbuf` wraps past the log region's capacity `cap`, copy the **newest** `cap` bytes ending at `msg_bufx` (`msg_bufx + size - cap`), never the oldest prefix from the start of boot.
5. **Userland logs:** keep `syslog`/`os_log` bounded inside `logd` and avoid unbounded log files on Data. `UniXNU/patches/xnu/zzz-boot-progress.patch` (`boot_progress_exit`) can be hooked if per-process exit records are later needed without custom `kern_exec.c` patches.

---

## 6. Stage 5–6: Manual Capture Cycle, Return Path, and Automation Limits

### 6.1 Recommended manual read-only TWRP capture sequence (`[S]`/`[C]`)

Following `docs/flashing.md` and `log-capture.md §4–5` (keeping all media writes explicit and holder-initiated):

```sh
scripts/pull-gta4l-log.sh --out "out/logs/$(date -u +%Y%m%dT%H%M%SZ)"
```

The script verifies `gta4l` and `*gta4lunix`, unmounts Data, reads the window to `/tmp`, pulls it, hashes it and runs the decoder; it never writes a block device. The equivalent manual read is `dd if=/dev/block/by-name/userdata bs=4096 skip=5729403 count=4096` (the last 4096 4 KiB blocks).

- When verifying root or cryptex contents alongside the log, mount `APFS OS` / `APFS SystemOS` read-only in TWRP (`docs/storage.md#twrp-apfs-access`) and unmount cleanly afterward.
- Pair `log.bin` with the exact preflight report, BOOT SHA-256, and host decoder output in `out/logs/<boot-id>/`.

### 6.2 Why `sheng`-style unattended automation does not apply (`[S]`)

1. **No `fastboot boot` RAM-boot on Samsung ABL:** `gta4l` flashes `BOOT` in TWRP (`docs/flashing.md:61-85`) or Odin Download Mode rather than streaming `boot.img` over `fastboot`.
2. **Holder-initiated boot rule:** `docs/flashing.md:23-25` explicitly forbids tools/agents from issuing `reboot`, `adb reboot`, `fastboot reboot`, or unattended reboot loops.
3. **Unverified programmatic reset-to-recovery:** `live.dts:812-862` exposes `restart_reason@65c` (IMEM), `pshold@440b000`, `tcsr-boot-misc-detect@3d3000`, and PM6125 `pon@800`, and XNU does not yet wire Samsung ABL's recovery-cookie / reboot path (`[U]`). Keep manual holder power-cycling / key entry into TWRP.

---

## 7. Recommended Next Steps

1. **Implement a `16 MiB` raw eMMC log window in `userdata`'s `1,024 MiB` tail reserve + TWRP `dd` pull + host decoder:** delivers full XNU `msgbuf` (`dmesg`) and crash/hang traces with zero UART hardware and without modifying `SHNGROOT` or `SHNGDATA`. Implemented and booted once; see §8.
2. **Keep `AdvancedLogDxe` (`§3`) optional:** add it to `gta4l.dsc`/`gta4l.fdf` (with Clang `22.1.8`) only when diagnosing UEFI DXE or DarwinBoot handoff failures.
3. **Test `ramoops@71300000` retention (`[H]`, closed):** TWRP attaches `ramoops: 0x100000@0x71300000, ecc: 0/0` at `/sys/fs/pstore`, but `console-ramoops-0` shows heavy DRAM bit-rot after a cold power-cycle (`hEalth@2.1-cerv`, `batp_capaciTi`). It is not a trustworthy log store; the eMMC tail-reserve window is the supported path.

---

## 8. Implemented Window (`[S]`, `[H]`)

Step 1 of §7 is implemented and merged to `main` (PR #13) behind `gta4l-log=1` (off by default).

**Layout.** The window is the last `4096` 4 KiB blocks (`16 MiB`) of `userdata`, inside the store's `1,024 MiB` tail reserve. Blocks `0` and `1` are header slots carrying a generation, the window first LBA and a CRC32; the boot picks the newest valid generation and writes the next one to the other slot. Blocks `2..4095` are data blocks with a 32-byte header (generation, sequence, `msgbuf` offset, length, flags, payload CRC32) and `4,064` payload bytes. The plan refuses a window that leaves the reserve, reaches the padded root image plus its guard, or crosses the partition end; a write also passes an independent sector bound check immediately before the command. The window inherits the store's fixed SM-T505N `userdata` bounds, and `storeVerifyGpt()` refuses any other layout, so the SM-T500 case fails closed instead of landing at the wrong LBA.

**Writer.** `Gta4lLogRing.c` is pure policy and codec code. `Gta4lEmmcBlock` starts the window after the verified windows are published, requires both GPT copies and a cache-disabled card, writes the first header, dumps the retained `msgbuf` and then flushes only new bytes every second through the same gate-protected ADMA2 4 KiB slot path as the Data store. The copy always runs forward from the last read position, so it keeps the newest bytes ending at `msg_bufx`, never the oldest prefix. If the producer laps the reader between ticks (more than one `msgbuf` of text in a second), the copied bytes stay in order but the start of that burst is already gone; the writer cannot observe that without a producer-side counter, and the decoder has no truncation flag for it. A log write failure latches the window closed without touching the Data store's write latch. A `gta4l-deadline=` boot is complete up to the last second before the panic; the panic line itself remains screen-only because panic-context media I/O is not qualified, and that is the deliberate v1 limit. The flush lives in the driver thread, not in the panic patch, so no shared panic patch is touched.

**Reader.** `scripts/pull-gta4l-log.sh` verifies `gta4l` and `*gta4lunix`, unmounts Data, `dd`s the window to `/tmp` and pulls it; it never writes a block device. `scripts/decode-gta4l-log.py` picks the newest valid header, keeps that generation's blocks, verifies every payload CRC, prints the text in sequence order and records holes, torn blocks, any truncation flag and the window hash in JSON. A blank window or a missing valid header is an error, not an empty success.

**Evidence.** `scripts/test-gta4l-log-ring.py` checks the reference plan (`first_block=5,729,403`, LBA `61,038,552..61,071,319`), the refusals, the wrap arithmetic, the text start, both codecs, five source mutations, and a synthetic `16 MiB` window that the Python decoder must reproduce with one hole and one torn block. `scripts/check-gta4l-log-window.py` pins the kernel symbols, the one-second deadline tick, the opt-in release arguments and the shared geometry. `docs/storage.md` and `docs/boot-arguments.md` document the run path.

**Step 0 `[H]`.** A read-only TWRP session found `userdata` at 5,733,499 4 KiB blocks; the window is blocks 5,729,403..5,733,498 and the store plan ends at block 5,471,355, so the regions are 258,048 blocks apart. The last 16 MiB hashed to `080acf35…` and contained zero nonzero bytes before the write.

**Diagnostic image `[H]`.** Kernel `6584abf1`, payload `2d3abe05`, BOOT `1a34e7e6` (85,696,512 bytes), 37/37 preflight, exact-kernel storage audit `6584abf1`. One BOOT-only write with full readback: p69 `d57352be…` → `4e1543bd…`, image region and tail matched, and RECOVERY, EFS, sec_efs, the manifest, both vroots and the still-zero window were unchanged. The tablet was not rebooted; the owner starts the boot.

**First boot `[H]`.** The owner booted the diagnostic once and returned to TWRP. The decoder reads generation 1, slot 1, `first_lba` 61,038,552: **212 blocks, 233,528 bytes, 0 missing, 0 torn, 0 truncated**, with the start marker and the writer's `GTA4L-LOG: gen=1 slot=1 lba=61038552 blocks=4096 reserve=262144 deadline=480` line. The text is real `dmesg`, from `[25.969150]` through `[513.032914]`; the last retained line is the second the deadline fired, and the panic line itself is after the last tick, as designed. The window SHA-256 is `9ca3e1e6…`, and the manifest, both vroots, RECOVERY, EFS, sec_efs and the diagnostic BOOT (`4e1543bd…`) all matched.

The captured window is kept outside the tracked tree as `out/logs/2026-12-07-first-boot/` (`log.bin`, `log.sha256`, `log.log`, `log.json`; `out/` is ignored) because the raw `dmesg` carries the build path. A fresh TWRP read of the same window matched `9ca3e1e6…` bit-for-bit. The text starts at XNU's first line (`vm_cache_geometry_colors`, `kprintf initialized`, `initialize_screen`); the `25.969` timestamp is elapsed time that includes UEFI and DarwinBoot, not missing kernel log. The 128 KiB `msgbuf` bounds what the window can hold between reads, which is why the writer ticks every second. Future pulls default to `out/logs/<UTC>/` through `scripts/pull-gta4l-log.sh`.

**Open `[U]`.** Nothing outstanding for v1. A panic-context flush and the firmware QR exporter stay out of scope; the release arguments leave the window off.
