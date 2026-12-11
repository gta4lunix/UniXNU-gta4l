# iPadOS 18.7.12 (`22H390`) / `iPad7,11` Migration Runbook for `gta4l`

Dated snapshot: 2026-12-11 (refreshed from 2026-12-09 against `UniXNU-gta4l` `t500/gpt-userdata` `cce8716`, local `UniXNU` `226f822`, upstream `UniXNU/UniXNU` `7b12379`, and Mu-Silicium `gta4l` branch `6ae0956d`).  
Companion audit: [docs/ipados-18.7.12-ipad7-11-audit.md](ipados-18.7.12-ipad7-11-audit.md).  
Status: **Phase 0 host inspection complete** (IPSW fetched, AEA-decrypted and measured; kernelcache and DeviceTree extracted). Zero code changes; zero 18.7.12 images built or booted; zero tablet interaction.

Evidence tags follow [docs/ipados-18.7.12-ipad7-11-audit.md](ipados-18.7.12-ipad7-11-audit.md): `[S]` repository/firmware fact, `[C]` conditional inference, `[H]` existing 17.7.11 hardware baseline, `[U]` unresolved until `22H390` IPSW inspection.

---

## 1. Non-Regression Policy & Scope Rules

1. **Preserve the working `21H461` baseline `[S]`/`[C]`:** `UniXNU/scripts/unixnu/profiles.py` supports multiple OS profiles via `board.toml` `[package.defconfig]` and `[os_overrides."<profile>"]`. Keep `ipados-17.7.11-21H461` buildable throughout bring-up rather than overwriting its pins in place.
2. **Label evidence by OS version `[S]`:** Follow `UniXNU/docs/porting/migration.md` — keep all `21H461` ABI and device records explicitly tagged `21H461`; record new `22H390` (`iPad7,11`) ABI and boot evidence separately.
3. **One question per boot / flashing safety `[S]`:** Observe all rules in `docs/flashing.md`, `AGENTS.md`, and `docs/history.md` (TWRP stays on `RECOVERY`, protected partitions untouched, all preflight gates pass without overrides, one boot per flashed `BOOT` image).
4. **No premature persistence `[C]`:** Do not enable persistent Data (`gta4l-data-persist=1/2/3`) on `22H390` until:
   - exact `22H390` `SHNGROOT` bytes fit comfortably inside `userdata` (`23,484,415,488` bytes), and
   - volatile RAM-seed SpringBoard + touch + SMP are device-verified on `22H390`.

---

## 2. Host Prerequisites

### Primary Build Host (Linux x86_64) `[S]`

Same toolchain documented in `docs/building.md` §1:
- Python 3.11+ (`tomllib`)
- `UniXNU/scripts/linux/setup-toolchain.py` prefix (default `/opt/unixnu-linux`: `clang`, `ld`, `migcom`, `iig`, `lzfse`, `xcrun` shim)
- `qemu-system-aarch64`, 64 MiB AArch64 UEFI image (`QEMU_EFI`), `llvm-dwarfdump`, `llvm-objcopy`, `llvm-nm`
- `dtc` / `fdtget` / `fdtput`, `mtools`

### Helper macOS Host `[S]`

Required for three host-only operations that depend on Apple macOS frameworks/tools:
1. **AEA decryption:** `blacktop/tap/ipsw` (`ipsw fw aea --key`) + `/usr/bin/aea` (`UniXNU/scripts/unixnu/ipsw.py:345-360`).
2. **APFS Data seed creation & Skip-Setup edits:** `hdiutil` + APFS (`UniXNU/scripts/make-data-seed.py`, `scripts/seed-data-skip-setup.py`).
3. **`dyld` shared cache extraction for KeyStore ABI check:** Xcode `dsc_extractor.bundle` to extract `MobileKeyBag` and `AppleKeyStore` (`docs/s5t-key-store-abi.md`).

### Device Inspection & Log Capture Tools (`twrp-gta4l`) `[S]`

- `twrp-gta4l` (`3.7.1_12-gta4lunix`) provides read-only `APFS OS` / `APFS SystemOS` verification mounts (`docs/storage.md:1259-1287`) plus `scripts/pull-gta4l-log.sh` + `scripts/decode-gta4l-log.py` to recover full XNU `dmesg` (`msgbuf`) from the `16 MiB` `gta4l-log=1` eMMC tail-reserve window without UART.

---

## 3. Phased Execution Plan

### Phase 0 — `22H390` IPSW Acquisition, AEA Decryption & Capacity Gate (Zero Code / Zero Device)

**Objective:** Resolve every `[U]` input from `iPad_10.2_18.7.12_22H390_Restore.ipsw` before writing patches or profiles.

1. **Fetch manifest & small components via HTTP Range `[S]`/`[C]`:**
   - Target IPSW: `iPad_10.2_18.7.12_22H390_Restore.ipsw` (SHA-256 `84e7149b6a6ee0762df4629697d2345fe94b12c6e59490ceaf88673544f35f51`, version `18.7.12`, build `22H390`, 7.89 GB). Still the only signed build for `iPad7,11`; public URL `https://updates.cdn-apple.com/2026WinterFCS/97c69315-c496-45a3-9112-dca545d5188f/iPad_10.2_18.7.12_22H390_Restore.ipsw` (re-check before fetching).
   - Verify `BuildManifest.plist` contains Erase identity: `ProductType` includes `iPad7,11`, `DeviceClass == "j171ap"`, `ApChipID == 0x8010` (`32784`), `ApBoardID == 0x1C` (`28`).
   - Extract `KernelCache`, `DeviceTree`, `StaticTrustCache`, and `Cryptex1,SystemTrustCache`, checking member sizes and manifest SHA-384 digests.
   - **Done 2026-12-11:** the manifest carries four identities, `ApChipID 0x8010` and `ApBoardID 0x1C`/`0x1E`; identities 0 and 2 are `j171ap`. `OS` = `094-32804-046.dmg.aea` (5,905,580,032 B), `Cryptex1,SystemOS` = `094-33089-046.dmg.aea` (1,610,612,736 B), `Cryptex1,AppOS` = `094-32850-046.dmg` (16,777,216 B), `DeviceTree` = `Firmware/all_flash/DeviceTree.j171ap.im4p`.
2. **Inspect `DeviceTree` (`j171ap`) `[C]`:**
   - Extract exact `[adt.root]`, `[adt.chosen]`, `[adt.product]` (`product-name`, `product-description`, `artwork-device-subtype`, `artwork-display-gamut`, `compatible-device-fallback`, 20-byte `product-id`), and `[adt.product.audio]` properties.
3. **Decrypt `OS` and `Cryptex1,SystemOS` `.dmg.aea` on macOS `[S]`/`[C]`:**
   - Range-fetch only the `OS` and `Cryptex1,SystemOS` disk image members. The AEA v1 prologue carries `com.apple.wkms.fcs-response` (`enc-request`, `wrapped-key`) and `com.apple.wkms.fcs-key-url`; fetch that PEM P-256 key, unwrap with `dhinakg/aeota` `get_key.py`, then `/usr/bin/aea decrypt -i X.dmg.aea -o X.dmg -key-value 'base64:<key>'`. `ipsw fw aea --key` is not needed.
   - **Done 2026-12-11:** both decrypt to raw `UDRW` images (`CRawDiskImage`): `OS` = 6,845,104,128 B (6,528 MiB), `Cryptex1,SystemOS` = 3,963,617,280 B (3,780 MiB). `SHNGROOT` `image_bytes` = 1 MiB header + both windows = 10,809,769,984 B (10,309 MiB / 10.07 GiB), which is 1,349,627,904 B more than the `21H461` image (9,460,142,080 B). APFS volume UUIDs and the `.vroot` tables are still produced by the Phase 1 trust step.
   - **Hard Capacity Gate 0A — passes, but the 6 GiB store does not:** the `22H390` root is 10,809,769,984 B against the smaller `userdata` (SM-T505N, 23,484,415,488 B; SM-T500, 23,509,057,024 B), so it fits with ~12.67 GB to spare. It does **not** fit above the current store: `root + 4 MiB guard` ends at 4 KiB block 2,640,128, while the 6 GiB store starts at block 2,313,338 (SM-T505N) / 2,319,354 (SM-T500), absolute LBA 33,710,032 (`0x2025FD0`) on both. The store is placed from the end of the partition, so it moves with its own size, not with the root. Below the 1,024 MiB reserve the smaller tablet leaves 2,831,227 store blocks: a 6 GiB store needs 3,158,017 and is short by 326,790 blocks (1.34 GB), so the runtime plan refuses it (`GTA4L_EMMC_STORE_GUARD`). The maximum Data volume on 18.7.12 is 1,410,104 pages = 5,775,785,984 B (5,508 MiB / 5.38 GiB); `seed-data-grow.py --auto` selects 4 GiB. The install therefore requires a freshly seeded store on both units (Phase 4 rollback section), not the existing one.
4. **Inspect decompressed `KernelCache` `[C]`:**
   - Decompress LZFSE `IM4P` → Mach-O (`kernelcache.decompressed`); record `kernelcache_sha256` and exact Darwin/XNU banner version (`xnu-11417.*`).
   - **Done 2026-12-11:** `kernelcache.release.ipad7c` is IM4P `krnl`, compression `bvx2`; the arm64 Mach-O is 48,562,176 B, SHA-256 `6cbf58bc00841c3e76af9c6731a6435a788088b9497c0cd8d675b37fceb0e028`, banner `Darwin Kernel Version 24.6.0: Tue Jul 21 20:48:55 PDT 2026; root:xnu-11417.140.69.706.66~1/RELEASE_ARM64_T8010`. `IOHIDFamily` is `2115.140.4.703.2` (the `21H461` pin is `2031.120.4`), so the HID ABI values must be re-derived, not carried over. `DeviceTree.j171ap.im4p` is 33,890 B (`dtre`).
   - Confirm whether `22H390` `iPad7,11` kernelcache uses coalesced static-prelink segments (`__PRELINK_TEXT`, `__PLK_TEXT_EXEC`, `__PLK_DATA_CONST`, `__PRELINK_DATA`) or fileset collections, and verify `emit_prelink.py` compatibility.
   - Extract AMFI `__realmain` / `early_security_init` VA and exact `roots` kext bundle ID list.
   - Extract `IOHIDFamily` (`IOHIDDevice` instance size, vtable slot count, method VAs, instruction bytes), `ApplePMGR` (`sizeof`, vtable count, `readAon`/`writeAon` slots, helper VAs), and `IOMobileGraphicsFamily` `__TEXT` SHA-256.
5. **Inspect `OS` / `SystemOS` userland `[C]`:**
   - Check `StaticTrustCache` + `Cryptex1,SystemTrustCache` v2 module hashes and `sbin/launchd` CDHash.
   - Extract `MobileKeyBag` & `AppleKeyStore` on macOS (`dsc_extractor.bundle`) to inspect selectors `7, 14, 17, 35` and DER keys.
   - Inspect `private/var` structure and `PurpleBuddy` setup expectations on 18.7.12.

**Gate:** All `[U]` tables from Section 8 of the audit doc are populated and `22H390` `SHNGROOT` fits in `userdata`.

---

### Phase 1 — Upstream `UniXNU` Sync, OS Profile, `xnu-11417` Kernel & Prelink (Host + QEMU)

0. **Sync `gta4lunix/UniXNU` with upstream `UniXNU/UniXNU` (`7b12379`) and qualify `17.7.11` baseline first `[S]`/`[C]`:**
   - Merge/rebase local `226f822` onto upstream `7b12379`. The upstream delta since the previous snapshot is two docs-only commits, but the local side gained `226f822` (extra-boot-args protocol + `Gta4lPanelArgsDxe` consumer), which must survive the sync. Preserve all `gta4l` deltas (`devicetree.py` `AAPL,phandle` rename `65b923b`, Linux `unifdef`/`strlcat` fixes `ca244da`/`a19ca4e`, idempotent `bootimg.py` `24593a9`, bootstrap hashing `f250dae`, `entry_probe_script` `36f8339`, the extra-boot-args protocol `226f822`) while integrating upstream `scripts/unixnu/feeds.py` linked-worktree protection (`a373ed9`, `c8045e7`) and `devicetree.py` updates (`c5e4924`).
   - Reconcile upstream driver pins (`5ab47f0`, `6328f02`: `ArmCpu` `7620b651`, `DarwinBoot` `59fcf5d4`, `GopFramebuffer` `2bb3503f`, `RamBlock` `00a6e5dd`, `AppleKeyStoreState` `309cf585`, `SoftwareAES` `e060206f`, `XnuPrelink` `34c80648`, `VerifiedRoot` `974f043d`) with `gta4lunix`'s board forks (`7912f68`, `3f2f304`, `5d28aff`, `33ed000`) and confirm `21H461` (`17.7.11`) remains green before branching `18.7.12`.
   - **Done 2026-12-11:** merged upstream `7b12379` into `gta4l-sync-20261121` (`cb50c64`), keeping the ArmCpu/DarwinBoot/GopFramebuffer board forks and the extra-boot-args protocol. The `21H461` kernel rebuilds byte-identical (`8386a395`) after the merge.
1. **Create `profiles/os/ipados-18.7.12-22H390/` `[S]`/`[C]`:**
   - Add `profiles/os/ipados-18.7.12-22H390/profile.toml`, `configs/ipados.config`, and `patches/xnu/series` pinning the verified Darwin 24 OSS commits (`xnu-11417.*`, `libplatform`, `libdispatch`, `libpthread`, `AvailabilityVersions`, `IOStorageFamily`, `IOHIDFamily`).
   - **Started 2026-12-11:** the profile exists in `UniXNU` `acd97d0` with the measured IPSW, kernelcache, volume and window pins; `board.toml` maps it to `gta4l_defconfig`. Its header lists what is still open (`early_security_init`, `roots`, payload fixups and trust caches, ADT, ABI pins, 11417 versions of the XnuPrelink patches).
   - Fix `UniXNU/scripts/unixnu/kernel.py` `linux_env()` to honor `UNIXNU_IOS_VERSION` / `ios_version` rather than hardcoding `17.0` `[S]`.
   - Verify `scripts/linux/prepare-xnu.py` and `build-corecrypto-14.py` compile cleanly against `xnu-11417`.
2. **Rebase/port `arm64`, board, and upstream VM/cache XNU patches `[C]`:**
   - Port `profiles/arch/arm64` patches onto `xnu-11417`, adopting `patches/xnu-12377/` patterns where Apple already changed kernel APIs (`CoreEntitlements/V2/API.h`, `TrustCacheMutableRuntime_t`, v5 4 KiB shared-region slide, `preModLoad` lock order, pmap stubs).
   - Port the functional `gta4l` patches first (`sheng-platform-power`, `gta4l-sdhci-*`, `gta4l-emmc-probe`, `gta4l-emmc-block`, `gta4l-s5z25-console-base`, `gta4l-s5z32-smp-secondary`, `gta4l-s5z35-cpufreq`, `gta4l-pcore-preference`, `gta4l-himax-touch`, `gta4l-backlight-report`, `gta4l-handoff-audit`). **`gta4l-cpufreq=1` belongs in Rung 1**, not Rung 4: without it the `21H461` baseline took 5:30+ instead of 3:15 on both tablets, and every early 18.7.12 boot would be slow and noisy. Keep them under an `18.7.12` defconfig / `[os_overrides."ipados-18.7.12-22H390"]`, deferring historical S5z2–S5z26 diagnostic rungs (`gta4l-log=1` captures full `dmesg` cleanly without extra kernel patches). Preserve `[adt.defaults.u32] sleep-disabled = 1`.
   - Stage upstream `UniXNU` `4765758..f383c9f` feature parity in two tiers (deferring `arm64e` PAC and `XNU_TARGET_OS_OSX`-only patches):
     - *Tier A (port into Phase 1/2 `xnu-11417` series):* `arm64-pmap-remove-batch`, `arm64-hotpath-cache-idle` (runtime `CTR_EL0` gated; skips redundant flushes on WC scanout), `host-vm-stats-count-ratelimit`, `arm64-memorystatus-idle-warn`, `switch-memorystatus-clean-warn`, and `arm64-ui-critical-tg-ageout`.
     - *Tier B (qualify in Phase 4 Rung 4b after Rung 3 UI baseline):* `switch-dyld-shared-region-lazy-cow` and `window-outside-memory-adoption` (`darwinboot-memory-outside` to reclaim lower-bank `0x46200000..0x7e580000` DRAM).
3. **Bootstrap compile + Prelink + Entry Probe `[C]`:**
   - Update `patch-gta4l-entry-probe.py` for the new `xnu-11417` VAs and instruction caves.
   - Build bootstrap + prelinked `kernel.macho` via `emit_prelink.py`; confirm zero unexpected `missing`/`stubbed` regressions in `.json` prelink output.

**Gate:** Host kernel build succeeds cleanly; QEMU smoke (`scripts/qemu-smoke.py`) boots the `xnu-11417` prelinked `kernel.macho` to `_bsd_init` without early panic.

**State 2026-12-11:** the host kernel builds and prelinks (sha256 `8975bfa24b0ea8b9e87d9329d78d7a1edcb19ef2cfdbf718873fb461caec73cb`) with `gta4l_18_defconfig` and `patches/xnu/series-18-core` (55 entries). The board ABI archives are Phase 2, so the Phase-1 core series keeps the board source patches out and builds the XNU core plus the shared archives only. Three build fixes were needed for BCM2837 on `xnu-11417`: the machine config restored (`bcm2837-machine-config.patch`), the AMCC generated sources made optional (`apple-amcc-option.patch`), and CPU counters plus scheduler hygiene disabled (`bcm2837-no-cpu-counters.patch`; the QEMU TCG PMU lacks `PMCCNTR_EL0` and the hygiene panic fires under TCG). `linux_env()` now derives the target triple and SDK version from the profile's `ios_version`.
The QEMU gate reaches `_bsd_init` and then fails in `pmap_data_bootstrap`'s `bzero`: the bytes are zeroed at a `phystokv` address beyond the mapped window (`gVirtBase + (0x7077b000 - gPhysBase)`), so the 11417 pmap sizes its bootstrap tables from the DRAM size while the QEMU ADT owns 256 MiB. Raising the owned window to the full RAM stops the boot earlier in DarwinBoot, so the ADT/pmap relation needs its own change; this is QEMU-only and does not block Phase 2. A first 18.7.12 BOOT image is built for Rung 1 provenance: `out/gta4l/combined2/boot-18-core.img`, 85,696,512 bytes, SHA-256 `9bee928d682f308fd59bd717d748b343260a12da9bc1337e919173491c35baa1` (payload 80 MiB, prelink `5b9c46ed`). It carries no board archives yet, so it is not a useful hardware test until Phase 2 restores the display, storage and PMGR archives.

---

### Phase 2 — Binary ABI Re-Qualification (Strictly Ordered, Host + QEMU)

Update the 6 ABI-pinned board builders so target deployment checks (`kernel_target.py`) and `22H390` bindings match:

1. **PMGR Bridge (`scripts/build-platform-power.py`) `[C]`:**
   - Substitute `22H390` `kernelcache_sha256`, `ApplePMGR` size/vtable/VAs, build `libShengPlatformPower.a`, and pass `audit-amfi-pmgr-contract.py`.
2. **eMMC Block Adapter & Log Ring (`scripts/audit-gta4l-storage-interface.py` + `scripts/build-gta4l-emmc-block.py` + `scripts/check-gta4l-log-window.py`) `[S]`/`[C]`:**
   - Regenerate `build/storage-abi/include` from `22H390` `IOStorageFamily` and verify `<sys/msgbuf.h>` `msgbufp` layout for `Gta4lLogRing` (`gta4l-log=1`).
   - Pass 1 (stub) → QEMU storage-ABI audit → Pass 2 (real `libGta4lEmmcBlock.a`) → final exact-kernel QEMU audit + stack-frame bound gate (`check-gta4l-stack-frames.py`) + `check-gta4l-log-window.py`. Note `t500/gpt-userdata` dynamic GPT discovery handles SM-T505N and SM-T500 without rebuilds.
3. **Legacy Display & Backlight (`scripts/build-gta4l-legacy-display.py` + `scripts/check-gta4l-legacy-display.py` + `scripts/build-gta4l-backlight.py` + `scripts/build-gta4l-handoff-audit.py`) `[S]`/`[C]`:**
   - Record a new `22H390` QEMU TCG metaclass reference (`native-owner-mobile-graphics-candidate.macho` + `gdb-stop.json`), verify `IOMobileFramebufferLegacy` (including selector 12 `RequestPowerChange`) & `IOSurfaceRoot` slot layout, confirm `AppleARMBacklight` metaclass/`getMetaClass` slot `7` for `Gta4lBacklight`, update bootstrap `-miphoneos-version-min` flags, and re-run `check-gta4l-legacy-display.py`.
4. **Touch HID (`scripts/gta4l_hid_abi.py` + `scripts/build-gta4l-hid-input.py` + `scripts/check-gta4l-hid-abi.py`) `[S]`/`[C]`:**
   - Update `VPTR`, `SLOTS`, `BINDINGS`, `KEXT_SLOTS`, `OWNED`, `CODE`, and instance size for `22H390` `IOHIDFamily`; confirm `check-gta4l-hid-abi.py` passes (keep `gta4l-touch-hid=0` until Device Rung 4).
5. **AppleKeyStoreState (`scripts/check-gta4l-key-store-abi.py` + `scripts/build-gta4l-key-store.py`) `[S]`/`[C]`:**
   - Re-run `check-gta4l-key-store-abi.py` against `22H390` extracted `MobileKeyBag` & `AppleKeyStore` images to verify selector 7/14/17/35, DER schema (`ss`, `sls`, `sb`, `sfa`, `sgs`, `sas`, `sgpe`, `srcd`, `sms`, `bh`), and refusal contract.
6. **Userland `text_fixups` triage `[C]`:**
   - Start with `text_fixups = []` in `[os_overrides."ipados-18.7.12-22H390"]` rather than copying `21H461`'s 10 entries (including the 5 Phase E/E6 `2732` Display Zoom fixups); add back only fixups proved necessary against `22H390` binaries during Rung 2/3, with an updated per-profile `check-gta4l-text-fixups.py`.

**Gate:** All host unit/ABI checkers (`check-gta4l-hid-abi.py`, `check-gta4l-legacy-display.py`, `check-gta4l-key-store-abi.py`, `check-gta4l-stack-frames.py`, `test-gta4l-emmc-block.py`, `porting-record.py check`) pass on the `22H390` kernel.

---

### Phase 3 — Userdata, Policies, Trust Cache & Fresh `22H390` Data Seed

1. **Build `22H390` `SHNGROOT` & VerifiedRoot Policies `[S]`/`[C]`:**
   - Stage macOS-decrypted `22H390` `OS` and `SystemOS` disk images into `UniXNU` IPSW cache (`ipsw.py:303-325` check).
   - Run `./unixnu build userdata --os ipados-18.7.12-22H390 -D ../UniXNU-gta4l`.
   - Generate `OS.vroot` and `SystemOS.vroot` + C header via updated `scripts/build-gta4l-window-policies.py` using owner key and `22H390` UUIDs/hashes, then rebuild version-2 `userdata-root.img` and rebuild the kernel so it embeds the new `Gta4lEmmcBlockPolicies.h`.
2. **Build `22H390` Trust Bundle `[S]`/`[C]`:**
   - Fetch `22H390` `StaticTrustCache` + `Cryptex1,SystemTrustCache`, verify `22H390` `launchd` CDHash coverage, and build `original-static-system.bundle`.
3. **Create Fresh `22H390` Packed 1 GiB Data Seed (macOS) `[S]`/`[C]`:**
   - Generate base seed from the mounted `22H390` `OS` image (`UniXNU/scripts/make-data-seed.py`), apply Skip-Setup (`scripts/seed-data-skip-setup.py --build=22H390`), bind the new Data volume UUID into the `18.7.12` defconfig, and rebuild kernel + final exact-kernel storage-ABI audit.
4. **Package Diagnostic `boot.img` & Enforce `BOOT` Size Gate `[S]`/`[C]`:**
   - Pack `payload.img` + `boot.img` reusing the existing qualified Mu-Silicium UEFI baseline (`docs/building.md` §5-6).
   - **Hard Capacity Gate 3A:** Confirm `boot.img` is strictly `<= 100,663,296` bytes (`boot_partition_bytes` in `board.toml:297`).
   - Run updated `scripts/check-gta4l-preflash.py` (zero overrides).

---

### Phase 4 — Rollback Prep & Ordered Device Acceptance Rungs

1. **Pre-flash Backup / Rollback Plan `[C]`:**
   - Updating `userdata` replaces the on-device `21H461` `SHNGROOT` windows (and would disturb/overwrite the 6 GiB `21H461` persistent Data store if shrunk or relocated).
   - This applies to **both** tablets (SM-T505N and SM-T500); neither keeps its current 6 GiB store through an 18.7.12 install. The store's absolute start (LBA 33,710,032) lies inside the new root image, which overwrites it, and the remaining space below the reserve holds at most a 5.38 GiB Data volume (4 GiB with `seed-data-grow.py --auto`).
   - Before writing `22H390` `userdata-root.img`, capture/preserve exact hashes & backups of the working `21H461` `BOOT` image, `21H461` `userdata-root.img`, and the full `21H461` persistent Data extent snapshot on each unit. Rollback = re-flash `21H461` `userdata-root.img` + saved `21H461` `BOOT` in TWRP and verify protected hashes (`RECOVERY`, `EFS`, `sec_efs`, GPT).
2. **Device Acceptance Rungs (one boot per image, cumulative `[C]`):**
   - **Rung 1 — Early Boot & Console:** `BOOT <= 100,663,296` B, Mu-Silicium UEFI → DarwinBoot → `xnu-11417` stage bars → kernel video console / panic screen legible. Enable `gta4l-cpufreq=1` here (see Phase 1 step 2).
   - **Rung 2 — Verified Root, TrustCache & `launchd`:** `gta4l-emmc-block=3` + `gta4l-log=1` mounts `22H390` `OS` + `Cryptex1,SystemOS` over VerifiedRoot, validates `StaticTrustCache` + `Cryptex1,SystemTrustCache`, mounts volatile 1 GiB `22H390` Data seed, and execs `/sbin/launchd`; recover full `dmesg` via `scripts/pull-gta4l-log.sh` in TWRP (keeping `userdata` RO APFS mounts available for cross-checks) to determine whether any `text_fixups` are needed on 18.7.12.
   - **Rung 3 — Legacy Display, SpringBoard & Gesture Unlock:** `IOMobileGraphicsFamily` GOP scanout (`1200x2000`), Skip-Setup completes, `backboardd` + `SpringBoard` render Lock Screen / Home Screen with **no** `"Press Home to Open"` prompt (confirming `[adt.buttons] home-button-type = 2` under `iPad7,11`).
   - **Rung 4 — Touch and 8-Core SMP:** Already running with `gta4l-cpufreq=1` and `gta4l-pcore-preference` (`0xF0`) from Rung 1. Enable `gta4l-touch-hid=1` (`NativeHidInput`) and `cpus=8` (`armcpu-timer-intid=19`, `armcpu-spi-ipi-base=536`); verify exact touch taps/gestures on both panel families. The panel token comes from the bootloader through Mu-Silicium and the firmware from the tablet's `vendor` partition; no per-panel boot argument and no embedded blob. Stability inside the DarwinBoot DRAM window.
   - **Rung 4b — Buttons, Backlight & Upstream VM/Memory Features:** Qualify `gta4l-buttons-hid=1`, `gta4l-backlight=1`, and `gta4l-panel-power=1`, then run A/B rungs for upstream Tier B features (`switch-dyld-shared-region-lazy-cow` and `window-outside-memory-adoption` / `darwinboot-memory-outside`).
   - **Rung 5 — Persistent Data Store (Optional, Separate Approval):** Only after exact `22H390` `SHNGROOT` size is known on-device, compute max safe v2 store size inside `userdata` (`<= userdata_bytes - shngroot_bytes - tail_reserve - guard`). For the measured 18.7.12 root that is 5,775,785,984 B (5,508 MiB) on the SM-T505N, so plan a 5 GiB Data volume (4 GiB with `--auto`) and expect the first-init record area to hold the `21H461` store's remains. The `1,024 MiB` tail reserve already holds the `4 MiB` touch-firmware container at its start and the `16 MiB` `gta4l-log=1` window at its end; the store plan must keep both clear. Regenerate/qualify a sized `22H390` Data seed, and on a first mode-2 init zero the 48 MiB record area before arming (the SM-T500 lesson in `docs/storage.md`). Follow the v2 RamBlock qualification cadence.

---

## 4. Deferred Implementation File-Change Matrix

For reference when implementation starts (none of these files were created or edited during this read-only audit):

| Repository | Files Requiring Updates When Implementing `18.7.12` |
| --- | --- |
| `UniXNU` | Sync local `226f822` with upstream `7b12379` (`components.toml`, `scripts/unixnu/devicetree.py` preserving `AAPL,phandle`, `scripts/unixnu/feeds.py`, `drivers/{ArmCpu,DarwinBoot,GopFramebuffer,RamBlock,AppleKeyStoreState,SoftwareAES}`, `kits/{XnuPrelink,VerifiedRoot}`); new `profiles/os/ipados-18.7.12-22H390/{profile.toml,configs/ipados.config,patches/xnu/series}`; new/rebased `xnu-11417` + Tier A/B upstream parity patches under `patches/xnu-11417/` (or `profiles/arch/arm64/patches/xnu/`); `scripts/unixnu/kernel.py` (`linux_env()` `UNIXNU_IOS_VERSION`); `scripts/linux/prepare-xnu.py` if Darwin 24 host rewrites differ. |
| `UniXNU-gta4l` | `board.toml` (`[package.defconfig]`, `[os_overrides."ipados-18.7.12-22H390"]`, `text_fixups`); new `configs/gta4l_18_defconfig`; curated 18.7.12 board patch series under `patches/xnu/`; builders/ABI tables (`build-platform-power.py`, `build-gta4l-backlight.py`, `build-gta4l-handoff-audit.py`, `build-gta4l-emmc-block.py`, `audit-gta4l-storage-interface.py`, `build-gta4l-legacy-display.py`, `check-gta4l-legacy-display.py`, `gta4l_hid_abi.py`, `build-gta4l-hid-input.py`, `check-gta4l-hid-abi.py`, `build-gta4l-key-store.py`, `check-gta4l-key-store-abi.py`); policy/trust/seed/payload/preflash tools (`fetch-gta4l-trust-inputs.py`, `build-gta4l-original-trust.py`, `build-gta4l-window-policies.py`, `seed-data-skip-setup.py`, `build-gta4l-diagnostic-payload.py`, `patch-gta4l-entry-probe.py`, `check-gta4l-text-fixups.py`, `check-gta4l-log-window.py`, `test-gta4l-pcore-preference.py`, `check-gta4l-preflash.py`); `porting.toml` record once verified. |
| `UniXNU-sm6115-common`, `Mu-Silicium` | Expected zero changes for the OS profile (`0` SoC XNU patches; Mu-Silicium UEFI/DTB handoff is OS-independent `[C]`). Mu-Silicium's `gta4l` branch (`6ae0956d`) now forwards the bootloader's panel token; keep it pinned. |
