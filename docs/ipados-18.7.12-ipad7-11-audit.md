# iPadOS 18.7.12 (`22H390`) / `iPad7,11` (`J171AP`) Upgrade Audit for `gta4l`

Dated snapshot: 2026-12-11 (refreshed from 2026-12-09 against `UniXNU-gta4l` `t500/gpt-userdata` `cce8716`, local `UniXNU` `226f822`, upstream `UniXNU/UniXNU` `7b12379`, and Mu-Silicium `gta4l` branch `6ae0956d`).  
Status: **Read-only reference audit** (`ipados-17.7.11-21H461` remains the active build and device baseline; zero code changes made; zero iPadOS 18.7.12 host builds or device boots performed). Phase 0 host inspection is complete: the IPSW was fetched, AEA-decrypted and measured, and its kernelcache and DeviceTree extracted (2026-12-11).

Evidence tags used throughout this document:

- `[S]` Observed directly in repository files (`UniXNU-gta4l`, `UniXNU`, `UniXNU-sm6115-common`, `Mu-Silicium`) or public Apple/community firmware metadata.
- `[C]` Conditional inference or engineering deduction from `[S]`/`[H]` inputs (requires host or device qualification before treating as fact).
- `[H]` Observed on the `gta4l` tablet (SM-T505N) — exists only for the current iPadOS 17.7.11 (`21H461`) baseline.
- `[U]` Unresolved — depends on inspecting the `iPad7,11` iPadOS 18.7.12 (`22H390`) IPSW, decrypted disk images, decompressed kernelcache, `DeviceTree`, or extracted `dyld` shared cache, which are not present in this checkout.

---

## 1. Executive Summary: Why `iPad7,11` + iPadOS 18.7.12

`[S]` Qualcomm SM6115 (4× Cortex-A53 + 4× Cortex-A73) is an ARMv8.0-A SoC with neither Pointer Authentication (`arm64e`) nor Privileged Access Never (`CONFIG_XNU_NATIVE_PAN=n` in `configs/gta4l_defconfig`).  
`[S]` The current `gta4l` OS profile (`profiles/os/ipados-17.7.11-21H461/profile.toml`) targets `iPad7,1` (`J120AP`, Apple A10X / `0x8011`, `arm64`), which reached end-of-support at iPadOS 17.7.11 (`21H461`).  
`[S]` All newer OS profiles already present in local `UniXNU/profiles/os/` (`ipados-26.5.2-23F84`, `ipados-27.0.1-24A446`, `macos-27.3-26C5035r`) target `arm64e` (`iPad17,3` / Apple Silicon) and cannot run natively on ARMv8.0-A SM6115 cores.

`[S]` **`iPad7,11`** (iPad 7th generation Wi-Fi, 10.2-inch, Model A2197, board config `J171AP`, Apple A10 Fusion / T8010 / `0x8010`, plain `arm64`) is the only non-`arm64e` iPad family supported by Apple on iPadOS 18, receiving updates through **iPadOS 18.7.12 (`22H390`, released 2026-11-09)**.  
`[C]` `iPad7,11` + iPadOS 18.7.12 (`22H390`) is therefore the highest reachable iPadOS major branch for `gta4l` without an `arm64e` ISA target.  
`[S]` External UniXNU community ports (`UniXNU-zizhan`, `UniXNU-pong`) have explored `iPad7,11` (`J171`) on iPadOS 18.7.10 (`22H374`) with `xnu-11417.140.69` (Darwin 24.6.0), confirming that the iPad 7th gen iPadOS 18 baseline can be used in UniXNU.

### What Transfers vs. What Breaks

| Subsystem | Transfers Unchanged? | Summary of Impact |
| --- | --- | --- |
| Mu-Silicium UEFI (`gta4lPkg`), BootShim, `boot.dtb` | Yes `[C]` | Bootloader/GOP/DTB handoff is OS-agnostic; only the payload volume content changes. The `gta4l` branch (`6ae0956d`) also forwards the bootloader's panel token into the XNU boot arguments. |
| SM6115 CPU, GICv3, PPI 19 timer, SPI-IPI 536, `qcom,cpufreq-hw`, Himax/Novatek SPI, PM6125 buttons & DSI6G | Mostly yes `[C]` | Hardware descriptions (`dts/gta4l.dts`), `ArmCpu` flags, SDHCI v5 transport (`Gta4lEmmc.c`), dynamic GPT `userdata` discovery + `Gta4lLogRing` codec (`t500/gpt-userdata`, `gta4l-log=1`), both touch drivers (`Gta4lHimaxTouch.c`, `Gta4lNovatekTouch.c`), PM6125 SPMI button polling (`Gta4lHandoffAudit.c`), and DSI6G brightness/sleep (`Gta4lDsiBrightness.c`) stay valid; only XNU patch context (`start.s`, `bsd_init.c`, `<sys/msgbuf.h>`) and target deployment flags change. `gta4l-cpufreq=1` is now known to be mandatory from the first boot: without it the `21H461` baseline took 5:30+ instead of 3:15 on both tablets. |
| Format-2 multi-OS config structure | Yes `[S]` | `UniXNU/scripts/unixnu/profiles.py` supports `[os_overrides."<profile>"]` and `[package.defconfig]`, allowing `18.7.12` to coexist beside `17.7.11`. |
| **OS profile & IPSW ingest** | **No `[S]`** | Local `UniXNU` (`226f822`) and upstream `UniXNU/UniXNU` (`7b12379`) still have no `ipados-18.*` profile; iPadOS 18 rootfs/cryptex DMGs use **AEA (`.dmg.aea`) encryption**, which `UniXNU` can decrypt only on macOS (`platform.system() == 'Darwin'`). |
| **XNU kernel & patches** | **No `[S]`** | Moves from `xnu-10063.141.1` (Darwin 23.6.0) to `xnu-11417.*` (Darwin 24.6.0); all 56 `arm64` XNU patches and relevant board patches must be ported/curated (plus adopting upstream `UniXNU` VM/memory/cache patches); `linux_env()` hardcodes `17.0`. |
| **Kernelcache prelink & all 6 binary ABI archives** | **No `[S]`** | Prelink (`early_security_init`), PMGR bridge, eMMC block (`IOStorageFamily` + `msgbufp` for `gta4l-log=1`), Legacy display (`IOMobileGraphicsFamily` + selector-12 panel power hook), Backlight (`Gta4lBacklight` `AppleARMBacklight` impersonation), Touch HID (`IOHIDFamily`), and `AppleKeyStoreState` are binary-pinned to `21H461` addresses, sizes, and vtables. |
| **Entry probe, `text_fixups`, TrustCache, VerifiedRoot, Data seed** | **No `[S]`** | Kernel VAs, dyld shared cache offsets, trust caches, `OS`/`SystemOS` UUIDs + `.vroot` policies, and the Skip-Setup Data seed are completely `21H461`-specific. |

---

## 2. Target Hardware & ADT Identity (`iPad7,1` vs `iPad7,11`)

`[S]` Comparison between the current `UniXNU/profiles/os/ipados-17.7.11-21H461/profile.toml` baseline and the `iPad7,11` iPadOS 18.7.12 (`22H390`) target:

| Parameter | Current (`ipados-17.7.11-21H461`) | Target (`ipados-18.7.12-22H390`) | Impact on `gta4l` |
| --- | --- | --- | --- |
| `os.darwin` / `os.xnu_version` | `23.6.0` / `10063.141.1` `[S]` | `24.6.0` / `11417.*` (`xnu-11417.140.69` closest macOS OSS tag) `[S]`/`[U]` | Requires OS profile + XNU tree rebase. |
| `os.arch` | `arm64` `[S]` | `arm64` `[S]` | Compatible with SM6115 (A53/A73, no PAC, no PAN). |
| `ipsw.product` | `iPad7,1` `[S]` | `iPad7,11` `[S]` | Model string in `adt.root.string`. |
| `ipsw.version` / `ipsw.build` | `17.7.11` / `21H461` `[S]` | `18.7.12` / `22H390` `[S]` | Changes IPSW identity checks and Data migration build string. |
| `ipsw.device_class` | `j120ap` `[S]` | `j171ap` `[S]` | Selects Erase build identity in `BuildManifest.plist`. |
| `ipsw.chip_id` / `ipsw.board_id` | `32785` (`0x8011`) / `12` (`0x0C`) `[S]` | `32784` (`0x8010`) / `28` (`0x1C`) `[S]` | Must match `BuildIdentities` in `22H390` manifest. |
| Reference SoC / Physical RAM | A10X Fusion / 4 GiB `[S]` | A10 Fusion / 3 GiB `[S]` | 3 GiB matches `gta4l`'s physical DRAM better than `iPad7,1` `[C]`. |
| Reference display geometry | 12.9" 2732×2048, P3, 120 Hz `[S]` | 10.2" 2160×1620, sRGB, 60 Hz, scale `2` `[S]` | Closer to `gta4l`'s 60 Hz 1200×2000 sRGB GOP panel `[C]`. |
| Reference Home button | Mechanical Touch ID (`home-button-type != 2`) `[S]` | Mechanical Touch ID (`iPad7,11` has front Touch ID button) `[S]` | **Critical:** `board.toml` `[adt.buttons] home-button-type = 2` override remains mandatory so SpringBoard uses gesture unlock instead of `"Press Home to Open"`. |

### ADT Properties Audit

`[S]` `profiles/os/ipados-17.7.11-21H461/profile.toml:45-105` defines the OS-level ADT properties merged beneath `board.toml`:

- `[adt.root.string]`: Currently `model = "iPad7,1"`, `target-type = "J120"`, `compatible = "J120AP"`. For `iPad7,11`, these change to `model = "iPad7,11"`, `target-type = "J171"`, `compatible = "J171AP"` `[S]`. Note that `devicetree.py:423-426` prepends `[adt.root.string] compatible` ahead of `dts/gta4l.dts`'s root `compatible`, because audio/media/system servers read the first entry as the hardware model.
- `[adt.chosen.string]` / `[adt.chosen.u32]`: `osenvironment = "main"`, `crypto-hash-method = "sha2-384"`, `certificate-production-status = 0`, `effective-production-status-ap = 0`, `certificate-security-mode = 1`, `effective-security-mode-sep = 1`, `amfi-only-platform-code = 1` match the format used in `ipados-26.5.2-23F84` (`profile.toml:47-59`) `[S]`, subject to `[U]` verification against the `22H390` `J171AP` `DeviceTree` (e.g. `amfi-only-platform-code`).
- `[adt.product.*]`:
  - `product-name` / `product-description`: Update to `iPad (7th generation)` (exact string in `22H390` `DeviceTree` `[U]`).
  - `artwork-device-idiom = "pad"`, `artwork-scale-factor = 2` `[S]`/`[C]`.
  - `artwork-display-gamut`: `"sRGB"` (`iPad7,11` uses sRGB rather than `iPad7,1`'s `"P3"`) `[S]`/`[C]`; check exact `DeviceTree` property (`[U]`).
  - `artwork-device-subtype`, `compatible-device-fallback`, `product-id` (20-byte MobileGestalt SHA-1 hash looked up by `MGGetProductType()`), and `[adt.product.audio]` properties: **`[U]` must be extracted verbatim from the `22H390` `DeviceTree.j171ap.im4p` (or `libMobileGestalt` table)**; do not guess.
- **Display Zoom & `GopFramebuffer` `5d28aff` interaction `[S]`/`[H]`/`[C]`:** PR #11 replaced the earlier unscaled GOP path with Copyback/write-combined fast copy and full-frame Display Zoom scaling (`UniXNU/drivers/GopFramebuffer` `5d28aff`), while `board.toml:167-180` patches `21H461`'s `artwork-device-subtype=2732` MobileGestalt tables and `IOMobileFramebuffer` height setter (5 Phase E/E6 `text_fixups` producing `1200×2000` Standard and `900×1500` Zoomed canvases). None of those `21H461` subtype/dyld-cache offsets transfer to `iPad7,11` (`2160×1620`). Test `22H390` initially with `offline-legacy-unit-scale=1`, an empty `text_fixups` list, and a fresh Data seed with no stale Display Zoom plist, then re-evaluate `iPad7,11`'s `artwork-device-subtype` tables.

---

## 3. IPSW Packaging, AEA Decryption, and Build-Host Implications

### IPSW Metadata

`[S]` Public firmware records for `iPad7,11` iPadOS 18.7.12:
- **Version / Build / Release Date:** `18.7.12` / `22H390` / `2026-11-09` `[S]`
- **Filename:** `iPad_10.2_18.7.12_22H390_Restore.ipsw` (~7.35 GB) `[S]`
- **IPSW SHA-256:** `84e7149b6a6ee0762df4629697d2345fe94b12c6e59490ceaf88673544f35f51` `[S]`
- **Apple CDN URL, inner member names (`KernelCache`, `DeviceTree`, `StaticTrustCache`, `Cryptex1,SystemTrustCache`, `OS` `.dmg.aea`, `Cryptex1,SystemOS` `.dmg.aea`), and member SHA-256s:** `[U]` (inspect `BuildManifest.plist` via HTTP Range before pinning in `profile.toml`).

### AEA Encryption & Linux Host Gap

`[S]` On `21H461`, `OS` (`044-76040-038.dmg`) and `Cryptex1,SystemOS` (`044-76034-038.dmg`) are unencrypted UDIF DMGs, so Linux `udif.py` extracts raw APFS images directly (`UniXNU/scripts/unixnu/userdata.py`).  
`[S]` On iPadOS 18+, Apple wraps rootfs and cryptex DMGs in **Apple Encrypted Archive (`.dmg.aea`)**.  
`[S]` `UniXNU/scripts/unixnu/ipsw.py:298-365` already implements AEA handling inside `Ipsw.disk_image()` and `decrypt_aea()`:
1. Fetches the per-archive FCS key via `ipsw fw aea --key <archive.dmg.aea>` (`blacktop/tap/ipsw`).
2. Decrypts via `/usr/bin/aea decrypt -i ... -o ... -key-value ...` to `<name>.dmg`.
3. Hard-fails on Linux (`ipsw.py:345-346`): if `platform.system() != 'Darwin'`, raises `Error('{path.name} is AEA encrypted; decrypting it needs macOS /usr/bin/aea')`.

`[C]` Impact on `gta4l`'s primary Linux x86_64 host (`docs/building.md`):
- Range-fetching `KernelCache`, `DeviceTree`, `StaticTrustCache`, and `Cryptex1,SystemTrustCache` works identically on Linux (`ipsw.py:194-296`), because `.im4p` kernelcache and trust-cache members are not AEA-wrapped.
- `unixnu build userdata` on Linux will fail unless either:
  1. `OS` and `Cryptex1,SystemOS` `.dmg.aea` are extracted and decrypted once on a macOS host and staged into `$OUT_ROOT/ipsw/22H390/` with matching `.dmg.json` + `.aea.json` metadata (`ipsw.py:317-325`) or as `OS.raw.dmg` / `SystemOS.raw.dmg` pinned by `[root] os_image_sha256` / `systemos_image_sha256` (`ipsw.py:306-311`); or
  2. Cross-platform AEA decryption (e.g., `ipsw fw aea decrypt` on Linux) is added to `UniXNU` later.
- Note that creating the initial 18.7.12 APFS Data seed (`make-data-seed.py`, `seed-data-skip-setup.py`) already requires macOS (`hdiutil` + APFS mount) on `17.7.11` (`docs/building.md` §1).

---

## 4. UniXNU Profile Layer, XNU Source (`10063` → `11417`), and Patch Series

### 4.1 Upstream `UniXNU` Sync, Feature Parity & Toolchain Versioning

1. **Missing OS profile in both trees `[S]`:** Neither local `UniXNU/profiles/os/` nor upstream `UniXNU/UniXNU` (`7b12379`, 2026-12-11) carries an `ipados-18.*` profile; both contain only `ipados-17.7.11-21H461`, `ipados-26.5.2-23F84`, `ipados-27.0.1-24A446`, and `macos-27.3-26C5035r`.
2. **Fork divergence `[S]`:** `gta4l-sync-20261121` is now at `226f822`, which adds the extra-boot-args protocol (a board driver appends the live panel token) on top of `46dfb8c`. Upstream `UniXNU/UniXNU main` is `7b12379` (two docs-only commits since `0ae5817`). `46dfb8c` carries essential `gta4l` infrastructure commits (`devicetree.py` `AAPL,phandle` rename `65b923b`, Linux `unifdef`/`strlcat` fixes `ca244da`/`a19ca4e`, idempotent `bootimg.py` `24593a9`, bootstrap archive hashing `f250dae`, board `entry_probe_script` `36f8339`) plus `gta4lunix` component pins (`ArmCpu` `7912f68`, `DarwinBoot` `3f2f304`, `GopFramebuffer` `5d28aff`, `RamBlock` `33ed000`).
3. **CLI selector (`--os`) `[S]`:** `UniXNU/scripts/unixnu/profiles.py:19-35` resolves `--os 18` cleanly once `profiles/os/ipados-18.7.12-22H390/profile.toml` exists.
4. **Hardcoded iOS 17.0 in Linux build environment `[S]`:**
   - `UniXNU/scripts/unixnu/kernel.py:54-55` exports `UNIXNU_IOS_VERSION` when `os.ios_version` is set in `profile.toml`.
   - `UniXNU/scripts/build-xnu-4k-baseline.sh:17` reads `IOS_VERSION=${UNIXNU_IOS_VERSION:-17.0}` and `scripts/kernel_target.py:10-13` constructs `TRIPLE` and `DEPLOYMENT` from `UNIXNU_IOS_VERSION`.
   - **Gap:** `UniXNU/scripts/unixnu/kernel.py:105-107` (`linux_env()`) currently hardcodes `'UNIXNU_SDK_VERSION': '17.0'` and `'DARWIN_TRIPLE': 'arm64-apple-ios17.0'`, ignoring `os.ios_version`! If the 18.7.12 profile sets `ios_version = "18.0"`, `linux_env()` must read `UNIXNU_IOS_VERSION` (just as the comment on lines 89-90 warns).
5. **Hardcoded `0x110000` (`iOS 17.0`) in `gta4l` archive builders `[S]`:** Seven board scripts hardcode `LC_BUILD_VERSION == (2, 0x110000)`, `--target=arm64-apple-ios17.0`, or `-miphoneos-version-min=17.0` instead of reading `kernel_target.py` (`DEPLOYMENT` / `TRIPLE`):
   - `scripts/build-platform-power.py:43,114,162` (`[(2, 0x110000)]` + `-miphoneos-version-min=17.0`)
   - `scripts/build-gta4l-backlight.py:46` (bootstrap stub `-miphoneos-version-min=17.0`)
   - `scripts/build-gta4l-handoff-audit.py:52` (bootstrap stub `-miphoneos-version-min=17.0`)
   - `scripts/build-gta4l-hid-input.py:125,173` (`[(2, 0x110000)]` + `-target arm64-apple-ios17.0`)
   - `scripts/build-gta4l-emmc-block.py:418` (`--target=arm64-apple-ios17.0`)
   - `scripts/build-gta4l-legacy-display.py:487` (`--target=arm64-apple-ios17.0`)
   - `scripts/build-gta4l-key-store.py:139` (`--target=arm64-apple-ios17.0`)

#### 4.1.1 Upstream `UniXNU` Features to Match (`4765758..7b12379`, `[S]`/`[C]`)

| Upstream Feature / Commit | Target in `18.7.12` (`arm64`) | Relevance & Action for `gta4l` |
| --- | --- | --- |
| `scripts/unixnu/feeds.py` (`a373ed9`, `c8045e7`) | **Adopt directly `[S]`** | Skips `git submodule update` in populated linked worktrees so primary `.git/modules/*/config` is not mutated. |
| `scripts/unixnu/devicetree.py` (`c5e4924`) | **Reconcile carefully `[S]`** | Raises `owned_memory_size` ceiling to 16 GiB; **must preserve** `gta4l`'s `AAPL,phandle` rename (`65b923b`) when syncing, because upstream dropped it (`devicetree.py:219`). |
| Driver/kit pin updates (`6328f02`, `5ab47f0`, `74afade`) | **Reconcile / adopt selectively `[S]`/`[C]`** | Upstream bumped `ArmCpu` (`7620b651`), `DarwinBoot` (`59fcf5d4`), `GopFramebuffer` (`2bb3503f`), `RamBlock` (`00a6e5dd`), `SoftwareAES` (`e060206f`), `AppleKeyStoreState` (`309cf585`, multi-OS ABI), `XnuPrelink` (`34c80648`), and `VerifiedRoot` (`974f043d`). Merge `gta4lunix` board fixes with upstream `ArmCpu`/`DarwinBoot`/`GopFramebuffer`/`RamBlock` rather than overwriting; adopt upstream `XnuPrelink`, `AppleKeyStoreState`, `SoftwareAES`, and `VerifiedRoot` once `22H390` ABIs are verified. |
| `window-outside-memory-adoption.patch` (`c5e4924`) | **Adopt (high priority `[C]`)** | Adopts free DRAM outside `darwinboot-memory-size` (`darwinboot-memory-outside` + safe `ml_memory_probe` external-abort guard). Lets `gta4l` reclaim the fragmented lower bank (`0x46200000..0x7e580000`, `>500 MiB` across non-reserved runs) beyond DarwinBoot's `1,984 MiB` (`0x7c000000`) contiguous window. |
| `switch-dyld-shared-region-lazy-cow.patch` (`400dbbb`) | **Adopt (high priority `[C]`)** | Defers `VM_PROT_COPY` unnesting on `__DATA_CONST` shared-region submaps until write fault (`21H461` `gta4l-log=1` `dmesg` already shows `InputUI`/`kbd` unnesting shared-region ranges); avoids ~100+ MiB COW duplication per process on 3 GiB / 4 KiB-page iPadOS 18. |
| `arm64-memorystatus-idle-warn.patch` (`06e5e42`) & `switch-memorystatus-clean-warn.patch` (`400dbbb`) | **Adopt `[C]`** | Issues one-shot `PROC_LIMIT_WARN` at 80% of inactive limit on dirty->clean transitions so daemons release idle pools early under 3 GiB jetsam pressure. |
| `arm64-ui-critical-tg-ageout.patch` (`06e5e42`) | **Adopt `[C]`** | Exempts UI-critical thread groups (`SpringBoard`/`backboardd`) from priority ageout; complements `gta4l-pcore-preference.patch`. |
| `arm64-pmap-remove-batch.patch` (`1a28bc3`) & `arm64-hotpath-cache-idle.patch` (`06e5e42`) | **Adopt `[C]`** | Enables 128-leaf `pmap_remove_options` batching on `arm64`, runtime `CTR_EL0` PIPT I-cache fast path, non-cacheable WIMG (`IO`/`WCOMB`/`RT`) flush skip (helps WC GOP scanout), and `flush_core_tlb()` on idle. |
| `host-vm-stats-count-ratelimit.patch` (`c5e4924`) | **Adopt `[C]`** | Rate-limits oversized `host_statistics64()` log spam to keep `gta4l-log=1` `msgbuf` readable. |
| `arm64e-workloop-active-eventsource.patch`, `rust-pac-rewrite.py`, `xnuconfig-macos-{idle-compressor,pageout-balance}.patch`, `arm64-ccidx-cache-info.patch`, `Adreno740`/`AdrenoMetal`/`ShengUfs` | **Skip (`N/A`) `[S]`** | `arm64e` PAC-only, `XNU_TARGET_OS_OSX`-only, ARMv8.3 FEAT_CCIDX-only (harmless no-op on ARMv8.0 SM6115), or SM8550 GPU/UFS-specific. |

### 4.2 Apple Open-Source Reference Pins (`xnu-11417`)

`[S]` `UniXNU/scripts/unixnu/kernel.py:29-56` and `build-xnu-4k-baseline.sh:8-15` parameterize Apple OSS reference repos via `[[source]]` in `profile.toml` (as demonstrated in `profiles/os/ipados-26.5.2-23F84/profile.toml:64-105`):

| Source Pin | `17.7.11` (`21H461`) Value `[S]` | `18.7.12` (`22H390`) Status |
| --- | --- | --- |
| `xnu` (`xnu_version` / `xnu_revision`) | `xnu-10063.141.1` / `d8b80295...` | `xnu-11417.140.69` (Darwin 24.6.0, macOS 15.6/15.7) or newer `11417.*` tag matching `22H390` kernelcache banner `[U]` |
| `driverkit_tag` | `xnu-10063.121.3` | `xnu-11417.*` tag carrying `iokit/DriverKit` `[U]` |
| `trustcache_tag` | `xnu-8796.101.5` | Likely stays `xnu-8796.101.5` (`ipados-26.5.2-23F84` still uses `xnu-8796.101.5` `[S]`) |
| `libplatform`, `libdispatch`, `libpthread`, `AvailabilityVersions` | Default macOS 14.6 tags in `build-xnu-4k-baseline.sh` | Must pin matching Darwin 24 / `distribution-macOS` `release.json` commits for `xnu-11417.*` `[U]` |
| `IOStorageFamily`, `IOHIDFamily` | Matched to `2031.120.4` (`IOHIDFamily`) | Must pin Darwin 24 tags matching `xnu-11417.*` (`IOStorageFamily-290.100.6` family `[S]`/`[U]`) |
| `Libc` (`prepare-xnu.py:23`, Linux only) | `Libc-1592.100.35` (`899a3b2d...`) | Host `cc_kext` profiling stub; verify compatibility with `xnu-11417` `[U]` |
| `corecrypto-2023` (`build-corecrypto-14.py`) | `11fba65b...` (module 14.0) | **Verify Darwin 24 KPI `[C]`/`[U]`:** Check whether `xnu-11417`'s `corecrypto` registration/AES/SHA struct layout (`os/crypto` & `libcc_kext`) changed between Darwin 23 and Darwin 24. |

### 4.3 Patch-Series Gap (`profiles/arch/arm64` + `UniXNU-gta4l`)

1. **Architecture `arm64` XNU patch series (`UniXNU/profiles/arch/arm64/patches/xnu/series`) `[S]`:** Contains 56 patches authored against `xnu-10063.141.1`. Because `ipados-26.5.2-23F84` and `ipados-27.0.1-24A446` use `arm64e`, their patches live separately under `UniXNU/patches/xnu-12377/` (74 patches). Inspecting `patches/xnu-12377/` shows which subsystems Apple refactored after `xnu-10063` that must be checked when rebasing onto `xnu-11417`:
   - `public-entitlements-v2-header.patch` (`CoreEntitlements/V2/API.h` omitted from OSS drops).
   - `trustcache-runtime-layout.patch` (`TrustCacheMutableRuntime_t` layout moved into AMFI).
   - `native-4k-shared-region-slide.patch` & `native-4k-block-split.patch` (v5 shared-region slide in 4 KiB parts; 2 MiB block splitting).
   - `native-modload-lock-order.patch` (`OSMetaClass::preModLoad` taking `sKextLock` before `sStalledClassesLock` to prevent IOKit match deadlock).
   - `public-pmap-sart.patch`, `public-pmap-without-monitor.patch`, `apple-only-core-type.patch`, `no-apple-cpu-counters.patch`, `optional-kernel-support-archive.patch`.
   - `native-arm-pan.patch` remains disabled for SM6115 via `CONFIG_XNU_NATIVE_PAN=n` `[S]`.
   - `devicetree.py:313-314` already provides a 256-byte `random-seed` (needed for newer XNU; older kernels read the first 64 bytes) `[S]`.
2. **SoC patch series (`UniXNU-sm6115-common/patches/xnu/series`) `[S]`:** Empty (`0` patches), zero SoC rebase debt.
3. **Board patch series (`UniXNU-gta4l/patches/xnu/series`) `[S]`:** Contains 48 non-comment patches:
   - **Functional/carrier patches** that must be ported to `xnu-11417`: `sheng-platform-power.patch`, `gta4l-sdhci-snapshot.patch`, `gta4l-sdhci-handoff-audit.patch`, `gta4l-emmc-probe.patch`, `gta4l-emmc-block.patch`, `gta4l-s5z25-console-base.patch` (masks bit 0 from `PE_state.video.v_baseAddr`), `gta4l-s5z32-smp-secondary.patch` (`MAX_CPUS=8` + `MPIDR_EL1` `0xFFFF` mask in `start.s`), `gta4l-s5z35-cpufreq.patch`, `gta4l-pcore-preference.patch` (`0xF0` A73 mask via non-Edge perfcontrol stub), `gta4l-himax-touch.patch`, `gta4l-backlight-report.patch`, `gta4l-handoff-audit.patch`, `gta4l-data-canary.patch`. Note that the PR #13 `gta4l-log=1` ring (`Gta4lLogRing.{c,h}` + `Gta4lEmmcBlock.cpp`) adds zero extra kernel patches. Also preserve `board.toml:310-311` (`[adt.defaults.u32] sleep-disabled = 1`).
   - **Bring-up diagnostic patches (`gta4l-owner-root-panic*`, `gta4l-legacy-display-panic`, `gta4l-s5z3`..`gta4l-s5z26`, `gta4l-s5z34`, `gta4l-s5z36`, `gta4l-s5z37-readahead`)**: Touch volatile XNU internals (`bsd_init.c`, `kern_exec.c`, `kern_exit.c`, `turnstile.c`, `sleh.c`, `ubc_subr.c`). Keeping all S5z historical debug patches in the initial 18.7.12 bring-up patch series will multiply rebase conflicts without aiding 18.7.12 bring-up `[C]`.

---

## 5. Kernelcache Prelink & Binary ABI-Pinned Board Archives

Every native driver archive in `UniXNU-gta4l` that subclasses or calls into Apple's closed-source kexts in the IPSW kernelcache is **strictly pinned to `21H461` (`iPad7,1`) binary layout, vtable slots, instruction bytes, and SHA-256s**. Every one of them will fail build gates or panic at runtime until re-audited against the `22H390` kernelcache:

| Component | Governing Script(s) | Exact `21H461` Pins That Break on `22H390` `[S]` | Re-Qualification Requirement |
| --- | --- | --- | --- |
| **Kernelcache Prelink** | `UniXNU/kits/XnuPrelink/emit_prelink.py`, `ipados-.../profile.toml` | `kernelcache_sha256` (`f18b4df8...`), `early_security_init` (`com.apple.driver.AppleMobileFileIntegrity=0xfffffff005ab4ae0`), `slide = "-0x1000000"`, `roots` list (31 kexts). | Decompress `22H390` KernelCache; determine static coalesced vs fileset layout `[U]`; extract new AMFI entry VA & `roots`; verify `native_prelink.py` against `22H390` Mach-O. |
| **Entry Probe & Panic Screen** | `scripts/patch-gta4l-entry-probe.py`, `scripts/test-gta4l-probe-output.py` | 6 hardcoded VAs from 17.7.11 XNU (`ENTRY_VA = 0xFFFFFFF00B9D0488`, `START_FIRST_CPU`, `MMU_ENABLE_VA`, `AFTER_MMU_VA`, `PANIC_VA`, `VINFO_VA`) + `CAVES` / `PANIC_CAVE_END`. | Refuse-on-mismatch by design; recompute VAs/caves from `xnu-11417` Mach-O (or convert script to symbol-lookup). |
| **PMGR Bridge** (`ShengPlatformPower`) | `scripts/build-platform-power.py` | `ORIGINAL_KERNELCACHE_SHA256 = 'f18b4df8...'`; `sizeof(ApplePMGR) == 0x4b8a8`; 340 vtable slots (`readAon`=320, `writeAon`=321); 6 exact VAs (`ApplePMGR` ctor/dtor/meta + vtable + 3 `sheng_original_pmgr_nub_*` helpers); `0x110000` check. | Re-audit `ApplePMGR` in `22H390` kernelcache (`sizeof`, slots, VAs, `IOPMGR` base) + run `audit-amfi-pmgr-contract.py`. |
| **eMMC Block Adapter & Log Ring** (`Gta4lEmmcBlock` / `Gta4lLogRing`) | `scripts/build-gta4l-emmc-block.py`, `scripts/audit-gta4l-storage-interface.py`, `scripts/check-gta4l-log-window.py` | `PROFILE = "ipados-17.7.11-21H461"`, `21H461` kernelcache SHA-256, `SLOT_COUNT = 190`, `PROBE_IMPORTS = 187`, `--target=arm64-apple-ios17.0`, plus `<sys/msgbuf.h>` `msgbufp` struct fields used by `gta4l-log=1`. | Prepare `xnu-11417` `IOStorageFamily` headers (`prepare-storage-headers.py`); verify `<sys/msgbuf.h>` layout; run two-pass QEMU storage-ABI audit on 18.7.12 kernel to re-measure `IOBlockStorageDevice` slots & VAs. Note: `Gta4lEmmc.c` SDHCI transport and `t500/gpt-userdata` GPT `userdata` discovery itself are OS-independent `[C]`. |
| **Legacy Display** (`NativeLegacyDisplay`) | `scripts/build-gta4l-legacy-display.py`, `scripts/check-gta4l-legacy-display.py` | `FAMILY_TEXT_SHA = '2e044ee6...'`, `SLOTS = 358`, `OWNED = [0, 1, 7, 14, 84, 86, 87, 141, 155, 184, 188, 288, 290, 296, 301]`, `out/gta4l/legacy-class-reference/` (`gdb-stop.json` + candidate), `--target=arm64-apple-ios17.0`, plus selector-12 `RequestPowerChange` wrapper (`package/Gta4lLegacyDisplayProbe.cpp:489-496`). | Boot 18.7.12 board kernel under QEMU TCG with metaclass stop to capture new `legacy-class-reference`, verify `IOMobileFramebufferLegacy` (including selector 12) & `IOSurfaceRoot` slot layout, re-run `check-gta4l-legacy-display.py`. |
| **Backlight Service** (`Gta4lBacklight`) | `scripts/build-gta4l-backlight.py`, `package/Gta4lBacklight.cpp` | Impersonates `AppleARMBacklight` metaclass (`320`-slot vtable copy, `kGetMetaClass = 7`), bootstrap `-miphoneos-version-min=17.0`. | Confirm `AppleARMBacklight` metaclass & `getMetaClass` slot index (`7`) on `22H390`, update bootstrap deployment target. `Gta4lDsiBrightness.c` DSI6G path transfers unchanged `[C]`. |
| **Touch HID** (`NativeHidInput` / `Gta4lHidProbe`) | `scripts/gta4l_hid_abi.py`, `scripts/build-gta4l-hid-input.py`, `scripts/check-gta4l-hid-abi.py` | Pinned to `IOHIDFamily-2031.120.4`; the `22H390` kernelcache reports `IOHIDFamily-2115.140.4.703.2`, so every value below moves: `sizeof(IOHIDDevice) == 0xd0`, `SLOTS = 207`, `VPTR`, 4 `BINDINGS`, 56 `KEXT_SLOTS`, 3 exact instruction hex snippets `CODE`, `0x110000` check. Also `NativeHidInput` / `IOHIDEventDriver` edge-gesture assumptions (see `UniXNU/docs/porting/migration.md:501-502`). | Re-audit `IOHIDFamily` (and `IOHIDEventDriver`) in `22H390` kernelcache (`sizeof(IOHIDDevice)`, vtable slots, prologue bytes); update `gta4l_hid_abi.py`. The transport side is now OS-independent: builds carry no panel firmware, the bootloader's panel token (forwarded by Mu-Silicium) selects Himax or Novatek, and the kernel reads `/firmware/<name>.bin` from the tablet's own `vendor` partition at boot (`docs/touch.md`). Rung 4 therefore tests both panel families and no longer needs a per-panel boot argument. |
| **KeyStore State** (`AppleKeyStoreState`) | `scripts/build-gta4l-key-store.py`, `scripts/check-gta4l-key-store-abi.py`, `docs/s5t-key-store-abi.md` | Checker hardcodes `21H461` `MobileKeyBag` SHA-256 (`9ce9a943...`) & `AppleKeyStore` SHA-256 (`2fb0c01d...`), 5 instruction VAs + 10 DER key VAs (`ss`, `sls`, `sb`, `sfa`, `sgs`, `sas`, `sgpe`, `srcd`, `sms`, `bh`), selectors `7, 14, 17, 35`; builder stub uses `--target=arm64-apple-ios17.0`. | Extract `MobileKeyBag` & `AppleKeyStore` from `22H390` `SystemOS` dyld shared cache on macOS (`dsc_extractor.bundle`); re-verify selectors, DER key schema, bit masks, and refusal list (`0xe00002c7`). |

---

## 6. Userland `text_fixups`, Trust Caches, VerifiedRoot, Data Seed & Script Inventory

### 6.1 `text_fixups` (`board.toml:158-181` & `scripts/check-gta4l-text-fixups.py`)

`[S]` `board.toml:158-181` overrides the OS profile's `text_fixups` list with ten `21H461` entries:
1. `dyld_shared_cache_arm64.15,421e8bc,28ad1bb0008544f9,c0035fd6008544f9`
2. `dyld_shared_cache_arm64.13,1b05bec,44008052,24008052`
3. `dyld_shared_cache_arm64.13,1b05b08,44008052,24008052`
4. `BTAudioHALPlugin,38bec,ffc300d1f44f01a9,000080d2c0035fd6`
5. `dyld_shared_cache_arm64.03,f91bd4,970000b4,04000014` (S5z22 CoreServices save UAF bypass)
6. `dyld_shared_cache_arm64.11,587944,...` (Phase E `artwork-device-subtype=2732` Standard `1200×2000`)
7. `dyld_shared_cache_arm64.11,587954,...` (Phase E `artwork-device-subtype=2732` Zoomed `900×1500`)
8. `dyld_shared_cache_arm64.17,2b5fc7c,...` (Phase E6 `IOMobileFramebuffer` setter height branch)
9. `dyld_shared_cache_arm64.17,2b5b840,...` (Phase E6 `w8 = w9*5/3` cave)
10. `dyld_shared_cache_arm64.17,2b5b850,...` (Phase E6 cave return jump)

`[S]` XNU (`native-text-fixup.patch`) applies a fixup only when original bytes at that file offset match verbatim, and `scripts/check-gta4l-text-fixups.py:28-43,88` (`fixup-list-is-ten`) refuses anything other than this exact 10-entry `21H461` list.  
`[C]` On `22H390` (`iPad7,11`), every file offset and split dyld cache slice number is invalid `[U]`, and the `2732` subtype entries belong to `iPad7,1`. During bring-up, start with `text_fixups = []`, determine which underlying issues remain in iPadOS 18.7.12 (for instance `BTAudioHALPlugin`, CoreServices save UAF, or `iPad7,11` Display Zoom tables), and decouple `check-gta4l-text-fixups.py` per OS profile.

### 6.2 Trust Caches & VerifiedRoot Windows

- **Trust caches `[S]`:** `scripts/fetch-gta4l-trust-inputs.py` and `scripts/build-gta4l-original-trust.py` hardcode `17.7.11` / `21H461` / `iPad7,1` / `j120ap` / `0x8011` / `board_id == 12`, plus `EXPECTED_STATIC` (`da88460e...`), `EXPECTED_SYSTEM` (`d121ba89...`), `EXPECTED_BUNDLE` (`7416ca4f...`), and `LAUNCHD_CDHASH` (`1d52c697...`). All four digests and the `iPad7,11` identity check must be updated for `22H390`.
- **VerifiedRoot windows `[S]`:** `scripts/build-gta4l-window-policies.py:39-44` hardcodes the `21H461` `OS` and `SystemOS` volume UUIDs (`04769D26-2CA0-4825-B443-E2E5F88300F2`, `8846FE78-2910-4297-AF97-D59BB6F8FC16`) and SHA-256 digests (`e5634d04...`, `b4908cde...`). Both windows must be re-pinned and re-signed into new `OS.vroot` and `SystemOS.vroot` tables (using the owner signing key) once the `22H390` AEA images are decrypted and packed into `SHNGROOT`. Note `configs/gta4l_defconfig` inherits `os_volume_uuid` / `systemos_volume_uuid` from the OS profile via `UniXNU/scripts/unixnu/kernel.py:60-65`.

### 6.3 Data Seed & Skip-Setup (`21H461` → `22H390`)

`[S]` `configs/gta4l_defconfig:18` pins `CONFIG_XNU_OWNER_DATA_VOLUME_UUID="A3168F05-0F99-42FE-AA9F-F0276C1AFBB1"`, bound to the existing `21H461` 1 GiB Data seed.  
`[S]` `scripts/seed-data-skip-setup.py:39` sets `DEFAULT_BUILD = '21H461'` (writing `com.apple.migration` `LastSystemVersion` and `buildVersion`), and `scripts/build-gta4l-diagnostic-payload.py:218,219,1182` passes `'21H461'` unconditionally.  
`[C]` Upgrading from 17.7.11 to 18.7.12 requires generating a fresh `22H390` Data seed on macOS (`UniXNU/scripts/make-data-seed.py` from the mounted `22H390` `OS` volume's `private/var`, with `--build 22H390 --skip-setup`), binding its new APFS volume UUID in the 18.7.12 defconfig, and verifying whether `com.apple.purplebuddy` (`SetupVersion = 11` in `seed-data-skip-setup.py:70`) requires a bumped version or additional keys on iPadOS 18 `[U]`.

### 6.4 Hardcoded `21H461` / `17.7.11` Script Inventory in `UniXNU-gta4l`

`[S]` A repository scan found hardcoded `17.7.11` / `21H461` / `iPad7,1` / `ios17` pins in `board.toml` plus the following `scripts/` files (list excludes historical `test-gta4l-s5z*` regression scripts that inspect a built tree path):
- Core builders/checkers: `build-platform-power.py`, `build-gta4l-backlight.py`, `build-gta4l-handoff-audit.py`, `build-gta4l-emmc-block.py`, `build-gta4l-legacy-display.py`, `build-gta4l-hid-input.py`, `build-gta4l-himax-touch.py`, `gta4l_hid_abi.py`, `build-gta4l-key-store.py`, `check-gta4l-key-store-abi.py`, `check-gta4l-legacy-display.py`, `check-gta4l-hid-abi.py`, `check-gta4l-text-fixups.py`, `check-gta4l-exit-hook.py`, `check-gta4l-log-window.py`, `check-gta4l-format.py`, `check-gta4l-preflash.py`.
- Trust / policy / seed / payload / packaging: `fetch-gta4l-trust-inputs.py`, `build-gta4l-original-trust.py`, `build-gta4l-window-policies.py`, `seed-data-skip-setup.py`, `build-gta4l-diagnostic-payload.py`, `make-gta4l-adt.py`, `patch-gta4l-entry-probe.py`, `audit-gta4l-storage-interface.py`, `qemu-smoke.py`.
- Workflow/packaging unit tests: `test-gta4l-packaging.py`, `test-gta4l-workflow.py`, `test-gta4l-probe-output.py`, `test-gta4l-panic-bound.py`, `test-gta4l-pcore-preference.py`.

---

## 7. Hardware & Capacity Budget Risks on `gta4l`

### 7.1 `userdata` Partition Capacity (Primary Storage Risk)

- **`userdata` capacity `[S]`/`[H]`:** `23,484,415,488` bytes (~21.87 GiB / 23.48 GB; LBA `0xe7fc00..0x3a3dfde` at 512 B/sector; `porting.toml` storage findings).
- **`17.7.11` layout `[H]`:** Padded `SHNGROOT` (`OS` + `SystemOS` + `.vroot` tables) is ~9.5 GB (~8.85 GiB). The hardware-qualified 6 GiB v2 double-buffered persistent Data store consumes ~12.05 GiB (`526,337`+ pages × 2 slots + records + 1024 MiB tail reserve + 4 MiB guard), bringing combined usage near ~21.5 GB (~20.0+ GiB). Note that PR #13's `gta4l-log=1` window occupies only the final `16 MiB` (`4,096` blocks) inside the already-allocated `1,024 MiB` tail reserve (`docs/log-capture-audit.md`), adding zero extra `userdata` footprint.
- **Existing 6 GiB store `[S]`/`[H]`:** the store is anchored below the 1,024 MiB tail reserve, so its absolute start is LBA `33,710,032` (`0x2025FD0`) on both tablets, which is userdata-relative 4 KiB block `2,313,338` on the SM-T505N and `2,319,354` on the SM-T500. The `21H461` root ends at block `2,309,605`, leaving only 2,709 blocks (10.6 MiB) of headroom above the 4 MiB guard.
- **The `22H390` root overwrites it `[S]`:** the measured root ends at block `2,639,104`; with the guard it needs `2,640,128`. The 6 GiB store's start (and its 48 MiB header/record area) is inside that span, and the store cannot move down: below the reserve the SM-T505N has 2,831,227 store blocks, while a 6 GiB store needs 3,158,017, short by 326,790 blocks (1.34 GB). The maximum Data volume on 18.7.12 is 1,410,104 pages = 5,775,785,984 B (5,508 MiB / 5.38 GiB); `seed-data-grow.py --auto` selects 4 GiB. The install therefore needs a freshly seeded store on both units (plan Phase 4).
- **`22H390` measured `[S]`:** the IPSW is 7.89 GB (SHA-256 verified against `84e7149b…`). `OS` decrypts to a raw `UDRW` image of 6,845,104,128 B (6,528 MiB) and `Cryptex1,SystemOS` to 3,963,617,280 B (3,780 MiB), so `SHNGROOT` `image_bytes` is 10,809,769,984 B (10,309 MiB), 1,349,627,904 B above the `21H461` root. `kernelcache.release.ipad7c` decompresses to a 48,562,176 B arm64 Mach-O (Darwin 24.6.0, `xnu-11417.140.69.706.66`, SHA-256 `6cbf58bc…`). Decryption uses the AEA prologue's `wkms` FCS key (plan Phase 0 step 3).
- **Budget verdict `[S]`:**
  - `22H390` `SHNGROOT` **with a volatile RAM Data seed** (`gta4l-data-persist=0`) leaves about 10.8 GiB below the tail reserve and fits with large margin.
  - `22H390` `SHNGROOT` **cannot coexist with the 12.05 GiB (6 GiB v2) store**. A persistent store on 18.7.12 is capped at 5,775,785,984 B (5,508 MiB) of Data on the SM-T505N; a 5 GiB seed fits with ~0.6 GiB to spare, and `seed-data-grow.py --auto` picks 4 GiB.

### 7.2 `BOOT` Partition Capacity (`100,663,296` bytes)

- **Hard limit `[S]`:** `board.toml:297` enforces `boot_partition_bytes = 100663296` (~96.0 MiB).
- **`17.7.11` baseline `[H]`:** Release/diagnostic `boot.img` is `85,688,320`–`85,696,512` bytes (~81.7 MiB, leaving ~14.27 MiB headroom), achieved using an 80 MiB FAT payload (`board.toml:149`, `size_mib = 80`) and UEFI compression; the default 192 MiB template payload intentionally fails `verify`.
- **`22H390` risk `[C]`/`[U]`:** If the `xnu-11417` prelinked kernel + `22H390` trust caches + `22H390` `1 GiB` Data seed grow beyond the ~14 MiB `BOOT` headroom (e.g., larger dyld/prelinked kexts or larger `private/var` files inside the seed), `boot.img` will fail preflash size checks unless UEFI payload compression is kept enabled and/or the volatile Data seed contents are kept minimal.

### 7.3 DRAM & Jetsam (`1984 MiB` / `2046 MiB` DarwinBoot Window + Outside Adoption)

- **`gta4l` constraint `[S]`/`[H]`:** Physical DRAM is 3 GiB (`0x40000000..0x100000000`), fragmented by stock/UEFI reserved-memory regions (`docs/memory-map.md`). The largest contiguous free bank is `0x80000000..0x100000000`, so the release config sets `owned_memory_size = "0x7c000000"` (`1984 MiB`, `board.toml:286`; volatile T3a used `0x7fe00000` / `2046 MiB`).
- **`22H390` impact & upstream VM match `[S]`/`[C]`:** Moving from `iPad7,1` (4 GiB) to `iPad7,11` (3 GiB) aligns Apple's target jetsam/memory budget more closely with `gta4l`'s 3 GiB physical RAM. However, iPadOS 18's larger `dyld` shared cache, kernel footprint, and daemons still run inside the ~1984–2046 MiB contiguous window (sharing it with the volatile packed Data RAM disk when persistence is off). Matching two upstream `UniXNU` features (`4765758..f383c9f`) directly addresses both sides of this constraint:
  1. Upstream `window-outside-memory-adoption.patch` (`c5e4924`) + `darwinboot-memory-outside` (`devicetree.py` + `DarwinBoot`) reclaims the lower `0x46200000..0x7e580000` non-reserved runs with synchronous external-abort protection (`ml_memory_probe`), adding >500 MiB of managed DRAM without breaking DarwinBoot's contiguous allocation.
  2. Upstream `switch-dyld-shared-region-lazy-cow.patch` (`400dbbb`) + `arm64-memorystatus-idle-warn.patch` (`06e5e42`) + `switch-memorystatus-clean-warn.patch` (`400dbbb`) eliminate unnecessary `__DATA_CONST` COW unnesting and trigger early idle pool release under jetsam.

---

## 8. Unresolved Inputs Required Before Code Changes (`[U]`)

Every item below must be measured from the real `22H390` IPSW / XNU tree / QEMU capture rather than assumed:

1. **IPSW `BuildManifest.plist` (`22H390`, `j171ap`, `0x8010`, `0x1C`):** Exact member paths and SHA-256 digests for `KernelCache`, `DeviceTree`, `StaticTrustCache`, `Cryptex1,SystemTrustCache`, `OS` `.dmg.aea`, and `Cryptex1,SystemOS` `.dmg.aea`.
2. **Decrypted Disk Images:** Raw `OS` and `Cryptex1,SystemOS` APFS image sizes (`bytes`), APFS volume UUIDs (`os_volume_uuid`, `systemos_volume_uuid`), raw image SHA-256s, and combined `SHNGROOT` size vs. `23,484,415,488`-byte `userdata`.
3. **Trust Caches:** Unwrapped version-2 module SHA-256s (`StaticTrustCache`, `Cryptex1,SystemTrustCache`), combined bundle SHA-256, and `22H390` `sbin/launchd` CDHash.
4. **DeviceTree (`j171ap`):** Exact `product-name`, `product-description`, `artwork-device-subtype`, `artwork-display-gamut`, `compatible-device-fallback`, 20-byte `product-id`, `[adt.product.audio]`, and `[adt.chosen]` flags.
5. **Decompressed Kernelcache (`22H390`):** Exact Darwin/XNU version string (`xnu-11417.*`), Mach-O layout (static coalesced vs fileset), `kernelcache_sha256`, AMFI `early_security_init` VA, `roots` kext bundle IDs, `ApplePMGR` layout/VAs, `IOStorageFamily` `IOBlockStorageDevice` vtable count/VAs, `IOHIDFamily` `IOHIDDevice` size/vtable/instructions, and `IOMobileGraphicsFamily` `__TEXT` SHA-256 + `IOMobileFramebufferLegacy` slot count.
6. **Matching Apple OSS Revisions:** Verified `distribution-macOS` tags/commits pairing with `xnu-11417.*` (`libplatform`, `libdispatch`, `libpthread`, `AvailabilityVersions`, `IOStorageFamily`, `IOHIDFamily`, `Libc`), plus `corecrypto-2023` KPI compatibility check.
7. **Extracted Userland Binaries (`22H390`):** `MobileKeyBag` and `AppleKeyStore` SHA-256s + selector/DER-key verification; evaluation of whether any `text_fixups` (such as `BTAudioHALPlugin` or CoreServices save UAF) are still needed; `private/var` layout and `SetupVersion` in `com.apple.purplebuddy` for the fresh Data seed.
