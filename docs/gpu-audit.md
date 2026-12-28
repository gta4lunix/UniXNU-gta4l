# gta4l Adreno 610 GPU Bring-Up Audit

Status: **audit, G0 inventory (SM-T505N), and G1/G2/G3 rungs host-verified**
(`[S]` source/DT/documentation verified, `[C]` derived engineering conclusion,
`[H]` hardware observation, `[U]` unresolved). Sections 1–7 are the original
audit. Section 8 is the G1 read-only probe. Section 9 holds the G0 inventory
and the G2/G3 rungs. Section 10 records hardware runs.

Branch baseline: `bringup/gpu` fast-forwarded to `org/main` (`61f00d7`,
`Merge pull request #19 from gta4lunix/bringup/wifi` on
`https://github.com/gta4lunix/UniXNU-gta4l`). Target scope covers both
**SM-T500 (`gta4lwifi`)** and **SM-T505N (`gta4l`)** with zero firmware
redistribution; SM-T500 firmware/fuse deltas are tracked explicitly as `[U]`.

Mandatory upstream GPU references:
- [UniXNU GPU and NativeMetal adaptation](https://unixnu.com/porting/gpu)
- [UniXNU/LLM-Docs English Index](https://github.com/UniXNU/LLM-Docs/blob/main/en/README.md)
  (and linked `en/native-metal/README.md`, `en/native-metal/HYBRID_PAGE_TABLE_AND_DPU.md`,
  `en/native-metal/MACOS_METAL_BUNDLE_CONTRACT.md`, `en/m2v/GPU_BOOT_ARGS_REFERENCE.md`,
  and `en/CONTRIBUTING.md`)

Repository cross-references: [porting.toml](../porting.toml),
[board.toml](../board.toml), [hardware.md](hardware.md),
[memory-map.md](memory-map.md), [archlinux-gta4l-evidence.md](archlinux-gta4l-evidence.md),
[rpm-power-interface.md](rpm-power-interface.md), [wifi-bringup-plan.md](wifi-bringup-plan.md),
[wifi-w0-audit.md](wifi-w0-audit.md), [ipados-18.7.12-ipad7-11-audit.md](ipados-18.7.12-ipad7-11-audit.md),
[boot-dtb-provenance.md](boot-dtb-provenance.md), [boot-arguments.md](boot-arguments.md),
[t500-audit.md](t500-audit.md), [linuxforgta4l-org-audit.md](linuxforgta4l-org-audit.md),
[building.md](building.md).

---

## 1. Executive Summary & Architectural Conclusions

Five verified findings govern the `gta4l` GPU bring-up:

1. **GPU is the primary remaining UI bottleneck (`[H]`):**
   Both iPadOS 18.7.12 (`22H390`, active development profile) and iPadOS 17.7.11
   (`21H461`, default profile) reach SpringBoard using QuartzCore's CPU renderer
   over the GOP framebuffer (`0x5c000000`, `1200×2000`, `stride=4800`), with
   ~4:10–4:25 first-frame times on 18.7.12 and ~4.62 ms mean CPU scanout copies
   on the B fast path (`porting.toml`, `docs/hardware.md`). CPU frequency and
   P-core placement tuning confirmed that the GPU-less software renderer is the
   bottleneck (`[H]`).

2. **Follow mainline `NativeMetal`; reject deprecated `m2v`/`AdrenoMetal` (`[S]`/`[C]`):**
   Both [unixnu.com/porting/gpu](https://unixnu.com/porting/gpu) and
   [UniXNU/LLM-Docs](https://github.com/UniXNU/LLM-Docs/blob/main/en/README.md)
   explicitly deprecate `metal2vulkan` + Turnip (`UniXNU/AdrenoMetal`) and
   direct all new ports to the mainline **`NativeMetal`** architecture (direct
   `AIR -> NIR -> IR3 + PM4`, zero Vulkan/Turnip/`libLLVM` runtime dependency).
   This also aligns with `gta4l`'s tight memory budget (`3 GiB` DRAM,
   `1,984 MiB` DarwinBoot owned window), where `NativeMetal`'s measured `829 MiB`
   lower wired footprint and `3.7×` smaller peak BO footprint over `m2v` on
   `sheng` (`LLM-Docs` `en/native-metal/README.md` §5) are decisive (`[C]`).

3. **Adreno 610 (SM6115, Gen6, GMU-less) is NOT a drop-in for `Adreno740` or `pm4-a740` (`[S]`/`[C]`):**
   Upstream UniXNU's GPU stack targets **Adreno 740/750** (SM8550, Gen7, full
   GMU/HFI, 3 MiB GMEM, UBWC 4.0, 48-bit VA). SM6115 carries an **Adreno 610**
   (`chip_id = 0x06010000`, `ADRENO_6XX_GEN1`, **no real GMU** — host-managed
   `qcom,adreno-gmu-wrapper` + `gpucc` + `rpmpd SM6115_VDDCX`, **132 KiB GMEM**,
   **UBWC 1.0 `hbb=14`**, **`ADRENO_QUIRK_4GB_VA`**, `a630_sqe.fw` + TZ-signed
   `a610_zap` at `PAS_ID=13`). Direct inspection confirms:
   - `UniXNU/Adreno740` (`NativeAdrenoA740HwInit.h`, `NativeAdrenoCpInit.cpp`,
     `NativeAdrenoGmu*`) is A740/SM8550-specific, though its **`NativeAdrenoABI.h`
     v2 wire protocol**, **`AGXAccelerator` / `IOAcceleratorES` pattern**, and
     VM/BO/fence lifecycle design can be reused (`[S]`/`[C]`).
   - `UniXNU/NativeMetal` (`cpp/air-to-nir/src/air_to_nir_cabi.cpp:268,279`)
     explicitly rejects any `chip_id` other than A740/A750 and requires
     `fd_dev_gen() == 7`, even though its underlying Mesa `ir3` compiler
     natively supports A610 (`gen == 6`) (`[S]`).
   - `UniXNU/NativeMetal` (`cpp/pm4-a740/src/emitter.cpp`) uses 95 `CP_SET_AMBLE`
     sites, `A7XX_*` registers, 3 MiB GMEM, and UBWC 4.0 with zero A610 paths,
     even though it already vendors Mesa's generated `a6xx.xml.h`,
     `a6xx-pack.xml.h`, `a6xx_descriptors.xml.h`, and `adreno_pm4.xml.h` (`[S]`).
   - Therefore, bringing up Adreno 610 requires: (a) an **SM6115/A610 kernel GPU
     backend** speaking `NativeAdrenoABI` v2 and reusing `ArmSmmu4K` +
     `AdrenoPM4` packet encoders, and (b) **A610 (`gen=6`) support in
     `NativeMetal`** (`air-to-nir` + `pm4-a610` emitter) (`[C]`).

4. **CPU page granule, ABI, and display pipeline differ from `sheng` (`[S]`/`[C]`):**
   - **4 KiB CPU + 4 KiB GPU (1:1):** SM6115's Cortex-A53/A73 (ARMv8.0) lacks
     16 KiB CPU page tables, PAN, and PAC (`arm64e`). `gta4l` already runs
     `LLM-Docs` `HYBRID_PAGE_TABLE_AND_DPU.md` §1.2's supported **4 KiB CPU +
     4 KiB SMMU fallback profile** (`CONFIG_XNU_ARM64_16K_PAGES=n`,
     `CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`) and needs **no `arm64e` PAC
     wrappers** (`RustPacBoundary.c` / `rust-pac-rewrite.py`) (`[S]`/`[C]`).
   - **OS ABI target (`22H390` / `21H461` vs `24A446` / `26C5035r`):** Upstream
     `NativeMetal` targets iPadOS/macOS 27 (`AIR 2.9`). `gta4l` boots iPadOS
     18.7.12 (`22H390`, `iPad7,11`, `chip_id=0x8010`) and 17.7.11 (`21H461`,
     `iPad7,1`, `chip_id=0x8011`), both of which already prelink
     `com.apple.iokit.IOGPUFamily`, `com.apple.iokit.IOMobileGraphicsFamily`,
     and `com.apple.iokit.IOSurface`. Bringing up GPU on **18.7.12 (`22H390`)
     first** (matching the Wi-Fi W1–W5 strategy and avoiding 17.7.11's nearly
     full 972/1,024 B explicit boot-arg line) requires verifying `22H390`'s
     `IOAcceleratorES` ABI, Metal bundle discovery path, and `MTLCompiler` AIR
     version in Stage G0 (`[C]`/`[U]`).
   - **GOP scanout first, MDSS/DPU later:** `gta4l` has no SM6115 MDSS/DPU
     direct-scanout driver yet (`docs/hardware.md`, `porting.toml`). Initial GPU
     bring-up should present linear GPU-rendered `IOSurface` frames through the
     existing `IOMobileFramebufferLegacy` / `GopFramebuffer` path (avoiding
     coupling GPU bring-up to MDSS/DPU bring-up); hardware DPU scanout, real
     VBLANK, and UBWC 1.0 scanout belong in a separate follow-on phase (`[C]`).

5. **Substantial SM6115 platform infrastructure is already hardware-verified (`[H]`):**
   Wi-Fi W1–W5 and display/storage work on `gta4l` have already proven on
   SM-T505N hardware:
   - **RPM-GLINK (`rpm_requests`, `RPMPD_RWCX` / `SM6115_VDDCX`, `QCOM_SMD_RPM_MISC_CLK`)** (`package/Gta4lWifiMpss.c`, `package/Gta4lWifiCore.c`),
   - **TrustZone SCM / PIL PAS (`pas_init_image`, `pas_mem_setup`, `pas_auth_and_reset`, SMCCC interrupted-session resume)** (`package/Gta4lWifiMpss.c`),
   - **ARM `qsmmu-v500` 4 KiB stage-1 programming** (proven on `apps_smmu@0x0c600000`, informing `adreno_smmu@0x059a0000`),
   - **Read-only GPT/FAT16/MDT and `super/vendor` firmware loading** (`package/Gta4lWifiMpss.c`, `package/Gta4lTouchVendor.c`),
   - **`HAS_UCNORMAL_MEM=1`** (`patches/xnu-11417/bcm2837-machine-config.patch` — fixing `VM_WIMG_RT` Normal-NC mapping for QuartzCore `IOSurface`s),
   - **`ml_io_map_unmappable`** (preventing 8 MiB `io_submap` exhaustion), and
   - **`NGPUADD2` boot-time addon unpacking and union mounts** (`patches/xnu/series-18-core` `zzy-native-gpu-addon-mount.patch`, `scripts/build-gta4l-diagnostic-payload.py --gpu-addon`).

---

## 2. Pinned References & Provenance

No GPL code is imported into BSD/MIT kernel or userspace sources. Linux, Mesa
reference documentation, and postmarketOS sources below are used strictly for
hardware registers, clock/GDSC tables, firmware discovery paths, and behavioral
verification.

| Reference | Revision / URL | Scope & Role in This Audit |
| --- | --- | --- |
| `gta4lunix/UniXNU-gta4l` | `org/main` (`61f00d7`) `[S]` | Device config (`board.toml`, `porting.toml`, `dts/gta4l.dts`), memory map (`docs/memory-map.md`), RPM-GLINK/PAS/SMMU/NGPUADD2 infrastructure (`docs/wifi-bringup-plan.md`, `package/Gta4lWifi*`) |
| `gta4lunix/UniXNU-sm6115-common` | `4137c1c1fbe2b3693e5a61985fd01bbacc8fdabc` (`feeds.toml`) `[S]` | Shared SM6115 DTSI (`dts/sm6115.dtsi`), `soc.toml`; currently has CPU/PSCI/GIC/timer/UFS only — no GPU/GPUCC/SMMU nodes yet |
| `gta4lunix/UniXNU` vs `UniXNU/UniXNU` | `persistence/userdata-store` (`46dfb8c`) vs upstream `main` `[S]` | `components.toml` diff: upstream adds `NativeMetal` (`677cdbbb`), `Adreno740` (`0bd6c5e4`), `ArmSmmu4K` (`caa70b01`), `AdrenoPM4` (`282606b5`), `AdrenoFirmware` (`20ad3d7a`), `AirNir` (`69ae6f36`), `GopFramebuffer` (`46de7847`) |
| UniXNU GPU Porting Guide | `https://unixnu.com/porting/gpu` `[S]` | Official GPU porting procedure, `NativeMetal` mainline mandate, `AdrenoMetal` deprecation, `ArmSmmu4K` low-overhead rules, offline test commands |
| `UniXNU/LLM-Docs` | `https://github.com/UniXNU/LLM-Docs/blob/main/en/README.md` (`main`) `[S]` | Mainline `NativeMetal` architecture (`en/native-metal/README.md`), 16K/4K hybrid page table & DPU (`HYBRID_PAGE_TABLE_AND_DPU.md`), bundle & SPI contract (`MACOS_METAL_BUNDLE_CONTRACT.md`), boot-args (`m2v/GPU_BOOT_ARGS_REFERENCE.md`), PR Draft & cross-link rules (`CONTRIBUTING.md`) |
| `UniXNU/Adreno740` | `main` (`0bd6c5e4`) `[S]` | Kernel GPU reference (`NativeAdrenoABI.h`, `NativeAdrenoAccelerator.cpp`, `NativeAdrenoA740HwInit.h`, `NativeAdrenoCpInit.cpp`, `NativeAdrenoSmmuService.cpp`, `NativeAdrenoGmuPlatform.h`) |
| `UniXNU/NativeMetal` | `main` (`677cdbbb`) `[S]` | Mainline Metal frontend (`objc/NativeAdrenoMetalV2`, `cpp/air-to-nir`, `cpp/pm4-a740`, `rust/metal-plan`, `rust/backend-xnu-adreno`, pinned Mesa `85fda3b36405` XML headers) |
| `UniXNU/ArmSmmu4K`, `AdrenoPM4`, `AdrenoFirmware`, `AdrenoMetal` | `main` (`caa70b01`, `282606b5`, `20ad3d7a`, `a28c12ee`) `[S]` | Reusable 4 KiB SMMU builder (`ArmSmmu4K.h`), PM4 packet encoders, `OriginalAcceleratorABI.h` (`IOAcceleratorES` 136 B) |
| `limonabisi/linux-gta4l` | `gta4l-7.2-clean` (`65019bffbcb96e497606da579731c984b4d053d0`) `[S]` | SM6115/gta4l hardware contract: `sm6115.dtsi`, `sm6115-samsung-gta4l.dts`, `gpucc-sm6115.c`, `gcc-sm6115.c`, `a6xx_catalog.c`, `a6xx_gpu.c`, `a6xx_gmu.c`, `adreno_gpu.c`, `ubwc_config.c` |
| `limonabisi/archlinux-on-gta4l` & `limonabisi/pmaports-gta4l` | `main` (`docs/archlinux-gta4l-evidence.md`, `gta4l-firmware-import`, `firmware-samsung-gta4l/APKBUILD`) `[S]` | Working-stack evidence (Adreno 610 + freedreno/Turnip + Plasma Wayland on SM-T500) and stock partition firmware paths (`a610_zap.mbn` from `apnhlos`/`modem`, `firmware-qcom-adreno-a610` for `a630_sqe.fw`) |

---

## 3. SM6115 / `gta4l` Adreno 610 Hardware Contract

### 3.1 GPU Identity, Capabilities & Hardware Init Parameters

Verified from `limonabisi/linux-gta4l` (`a6xx_catalog.c:681-715`, `a6xx_gpu.c`,
`adreno_gpu.c`, `ubwc_config.c:150`) `[S]`:

| Parameter | Adreno 610 (SM6115 / `gta4l`) | Notes & Constraints |
| --- | --- | --- |
| Compatible | `qcom,adreno-610.0`, `qcom,adreno` `[S]` | Integrated SM6115 (Bengal) GPU |
| Chip ID / Family / Rev | `chip_id = 0x06010000`, `ADRENO_6XX_GEN1`, `revn = 610` `[S]` | Shared across SM6115 (Bengal), SM6125 (Trinket), SM6225 (Khaje); speed-bin table is Bengal-specific |
| On-chip GMEM | `132 KiB` (`SZ_128K + SZ_4K` = `0x21000`) `[S]` | Mapped in GPU VA at `[0x100000 .. 0x120fff]` (`UCHE_GMEM_RANGE_MIN = SZ_1M`) |
| Virtual address quirk | `ADRENO_QUIRK_4GB_VA` (`4 GiB` private VM size) `[S]` | `adreno_private_vm_size()` caps userspace TTBR0 VM to `SZ_4G` (`0x100000000`) |
| UBWC configuration | `UBWC_1_0`, `highest_bank_bit = 14` (default; overridable by SMEM DRAM HBB) `[S]` | `ubwc_config.c` (`qcom,sm6115` -> `ubwc_1_0_hbb14`); no UBWC 4.0 `rgb565_predicator` |
| GMU model | **GMU-less** (`qcom,adreno-gmu-wrapper`, `a6xx_gmuwrapper_funcs`) `[S]` | No GMU microcontroller, no GMU firmware, no HFI, no RSCC/PDC/cmd-db |
| 64-bit addressing | Explicit software enable required (`!adreno_is_a7xx`) `[S]` | Must write `0x1` to all 12 `*_ADDR_MODE_CNTL` registers (`CP`, `VSC`, `GRAS`, `RB`, `PC`, `HLSQ`, `VFD`, `VPC`, `UCHE`, `SP`, `TPL1`, `RBBM_SECVID_TSB`) |
| HWCG / Clock control | `hwcg = a612_hwcg`, `RBBM_CLOCK_CNTL = 0xaaa8aa82`, `gmu_cgc_mode = 0x00020202` `[S]` | Does **not** touch `GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL` (`adreno_is_a610_family`) |
| CP register protection | `protect = a630_protect` (32 entries, last entry infinite range) `[S]` | `CP_PROTECT_CNTL` = `ACCESS_PROT_EN \| ACCESS_FAULT_ON_VIOL_EN \| LAST_SPAN_INF_RANGE` |
| GBIF / UCHE config | `GBIF_QSB_SIDE0..3 = 0x00071620`, `RBBM_GBIF_CLIENT_QOS_CNTL = 0x3`, `UCHE_FILTER_CNTL = 0x804`, `UCHE_CACHE_WAYS = 0x4` `[S]` | Plus `UCHE_WRITE_RANGE_MAX = trap_base + 0xfc0`, `UCHE_CLIENT_PF = BIT(7) \| 0x1` |
| CP ROQ / Mem pool / PrimFIFO | `CP_ROQ_THRESHOLDS_1 = 0x40201b16`, `CP_ROQ_THRESHOLDS_2 = 0x00800060`, `CP_MEM_POOL_SIZE = 48`, `CP_MEM_POOL_DBG_ADDR = 47`, `PC_DBG_ECO_CNTL = 0x00080000` `[S]` | Distinct from A630/A640/A740 values |
| Hang detection | `RBBM_INTERFACE_HANG_INT_CNTL = (1 << 30) \| 0x3ffff` `[S]` | Much shorter threshold than A740 (`0xcfffff`) |
| CP init packet | `a6xx_cp_init()`: `CP_ME_INIT` (8 words: `0x0000002f`, `0x3`, `0x20000000`, `0`, `0`, `0`, `0`, `0`) `[S]` | No `CP_THREAD_CONTROL` concurrent-binning disable, no `pwrup_reglist`, no BV/BR split |
| Secure-mode exit | TZ PAS `GPU_PAS_ID = 13` (`a610_zap`), then PM4 `CP_SET_SECURE_MODE(0)` `[S]` | Never write `RBBM_SECVID_TRUST_CNTL` directly when ZAP is enforced by TZ |

### 3.2 MMIO Windows & Interrupts

Verified from `limonabisi/linux-gta4l` `sm6115.dtsi` `[S]`. **Critical XNU
constraint (`[H]`):** per Wi-Fi W5 (`porting.toml`), `ml_io_map()` draws from
a fixed 8 MiB `io_submap` that panics SPMI/buttons when exhausted. Every GPU,
GMU-wrapper, GPUCC, GCC, QFPROM, and `adreno_smmu` mapping **must** use
`ml_io_map_unmappable(..., 7u)` with paired `ml_io_unmap()` cleanup (`[C]`).

| Block | Physical Base | Size | Interrupts (GIC SPI) | Role |
| --- | --- | --- | --- | --- |
| `gpu` (`kgsl_3d0_reg_memory`) | `0x05900000` | `0x40000` (256 KiB) | SPI `177` (`LEVEL_HIGH`) | Core Adreno 610 RBBM/CP/UCHE/RB/SP/TPL1/GBIF registers `[S]` |
| `gpu` (`cx_dbgc`) | `0x05961000` | `0x800` (2 KiB) | — | CX debug controller window `[S]` |
| `gmu_wrapper` (`gmu@596a000`) | `0x0596a000` | `0x30000` (192 KiB) | None | GMU register wrapper (CX/GX power domain owner, AO counter, CGC) `[S]` |
| `gpucc` (`clock-controller@5990000`) | `0x05990000` | `0x9000` (36 KiB) | — | GPU PLL0/PLL1, RCGs, branch clocks, `GPU_CX_GDSC`, `GPU_GX_GDSC`, `GPU_GX_BCR` `[S]` |
| `gpu` (`cx_mem`) | `0x0599e000` | `0x1000` (4 KiB) | — | GPU CX misc registers `[S]` |
| `adreno_smmu` (`iommu@59a0000`) | `0x059a0000` | `0x10000` (64 KiB) | Global SPI `163`; 8× CB SPIs `167..174` (`LEVEL_HIGH`) | Dedicated GPU `qcom,sm6115-smmu-500` (`arm,mmu-500`), separate from `apps_smmu@0x0c600000` `[S]` |
| `gcc` (`clock-controller@1400000`) | `0x01400000` | `0x1f0000` | — | Global GPU/BIMC/MEMNOC/SNOC/GPLL0 parent & bus clocks `[S]` |
| `qfprom` (`qfprom@1b40000`) | `0x01b40000` | `0x7000` | — | `gpu_speed_bin` at offset `+0x6006` (2 bytes, bits `[5..12]`) `[S]` |

### 3.3 Reserved Memory & the `pil_gpu_mem` Address Trap

| Region | Physical Base | Size | Source & Verification |
| --- | --- | --- | --- |
| **`pil_gpu_mem` (CORRECT `gta4l` address)** | **`0x55615000`** | **`0x2000` (8 KiB)** | `sm6115-samsung-gta4l.dts:130-133` (`/delete-node/ &pil_gpu_mem;` overriding mainline `sm6115.dtsi`'s `0x56115000`), matching captured SM-T505N `live.dts` (`docs/memory-map.md`: `IPA firmware/GSI/GPU 0x55600000..0x55617000` = `0x10000` IPA fw + `0x5000` IPA GSI + `0x2000` GPU ZAP) `[S]` |
| Mainline `sm6115.dtsi` `pil_gpu_mem` (**WRONG for `gta4l`**) | `0x56115000` | `0x2000` | **DO NOT USE:** copying mainline `sm6115.dtsi` blindly would pass the wrong physical address to TZ PAS `mem_setup(13, ...)` `[S]`/`[C]` |
| DarwinBoot owned XNU window | `0x80000000` | `0x7c000000` (1,984 MiB) | `board.toml` + `docs/memory-map.md`; all GPU/IPA/splash/SMEM reservations stay strictly below `0x80000000` `[S]`/`[H]` |

### 3.4 Power Domains, Clocks, PLLs & OPP Table (GMU-Wrapper Model)

Because Adreno 610 has **no real GMU**, the host kernel drives power, clocks,
and voltage corners directly in the order established by Linux `a6xx_pm_resume()`
and `gpucc-sm6115.c` (`[S]`):

1. **RPM-GLINK voltage corner (`SM6115_VDDCX`):**
   Vote `RPMPD_RWCX` (`0x78637772`, `id = 0`, key `vlvl = 0x6c766c76`) over
   `rpm_requests` (`rpm_msg_ram` `0x045f0000`, `apcs_glb` ch `0`, SPI `194`) —
   the exact RPM-GLINK transport already verified on hardware in Wi-Fi W2
   (`docs/wifi-bringup-plan.md` §3.5, `package/Gta4lWifiMpss.c`) (`[S]`/`[H]`).
   Ensure `RPM_SMD_XO_CLK_SRC` (`QCOM_SMD_RPM_MISC_CLK`, `id = 0`, key `ENABLE`)
   is voted active (`[S]`).
2. **GCC parent & bus clocks (`0x01400000`):**
   - `GCC_GPU_CFG_AHB_CLK` (`+0x36004`, critical),
   - `GCC_GPU_MEMNOC_GFX_CLK` (`+0x3600c`, voted),
   - `GCC_GPU_SNOC_DVM_GFX_CLK` (`+0x36018`),
   - `GCC_BIMC_GPU_AXI_CLK` (`+0x71154`),
   - `GCC_GPU_GPLL0_CLK_SRC` (`+0x79004` bit 15) and `GCC_GPU_GPLL0_DIV_CLK_SRC` (`+0x79004` bit 16),
   - `GCC_GPU_IREF_CLK` (`+0x36100`), `GCC_GPU_THROTTLE_CORE_CLK` (`+0x36048`) (`[S]`).
3. **`gpucc` PLLs & branch configuration (`0x05990000`, `gpucc-sm6115.c`):**
   - Configure `gpu_cc_pll0` (`+0x0`, 1200 MHz: `l=0x3e, alpha=0, alpha_hi=0x80, vco=0, config_ctl=0x4001055b, test_ctl_hi1=1`) and `gpu_cc_pll1` (`+0x100`, 640 MHz: `l=0x21, alpha=0x55555555, alpha_hi=0x55, vco=2, config_ctl=0x4001055b, test_ctl_hi1=1`).
   - Set wakeup/sleep `0xf` on `gpu_cc_cx_gmu_clk` (`+0x1098`); set `force_mem_core` and `force_periph_on` on `gpu_cc_gx_gfx3d_clk` (`+0x1054`).
   - Enable `GPU_CX_GDSC` (`+0x106c`, `gds_hw_ctrl=+0x1540`, votable), then `GPU_GX_GDSC` (`+0x100c`, `clamp_io_ctrl=+0x1508`, reset `GPU_GX_BCR=+0x1008`, parent `GPU_CX_GDSC`).
   - Enable branch clocks: `gpu_cc_cxo_aon_clk` (`+0x1004`), `gpu_cc_gx_gfx3d_clk` (`+0x1054`, RCG `+0x101c`), `gpu_cc_gx_cxo_clk` (`+0x1060`, critical), `gpu_cc_ahb_clk` (`+0x1078`, critical), `gpu_cc_cx_snoc_dvm_clk` (`+0x108c`), `gpu_cc_sleep_clk` (`+0x1090`), `gpu_cc_cx_gmu_clk` (`+0x1098`, RCG `+0x1120` = 200 MHz from `GPLL0/3`), `gpu_cc_cxo_clk` (`+0x109c`), `gpu_cc_cx_gfx3d_clk` (`+0x10a4`), and `gpu_cc_hlos1_vote_gpu_smmu_clk` (`+0x5000`, voted) (`[S]`).
4. **QFPROM speed-bin & OPP table (`sm6115.dtsi:1756-1807`, `a6xx_catalog.c:708-714`):**
   - Read 8-bit speed bin from `qfprom@0x01b40000 + 0x6006` bits `[5..12]`; Bengal mapping: `{0 -> bin 0 (mask 0x01), 206 -> bin 1 (0x02), 200 -> bin 2 (0x04), 157 -> bin 3 (0x08), 127 -> bin 4 (0x10)}`.

| OPP Frequency | `gpu_cc_gx_gfx3d_clk_src` Parent / Div | Required `SM6115_VDDCX` Corner | `opp-supported-hw` Mask |
| ---: | --- | --- | --- |
| 320 MHz | `GPU_CC_PLL1_OUT_AUX` / 2 | `low_svs` | `0x1f` (all bins) `[S]` |
| 465 MHz | `GPU_CC_PLL1_OUT_AUX` / 2 | `svs` | `0x1f` (all bins) `[S]` |
| 600 MHz | `GPU_CC_PLL0_OUT_AUX2` / 2 | `svs_plus` | `0x1f` (all bins) `[S]` |
| 745 MHz | `GPU_CC_PLL0_OUT_AUX2` / 2 | `nom` | `0x0f` (bins 0–3) `[S]` |
| 820 MHz | `GPU_CC_PLL0_OUT_AUX2` / 2 | `nom_plus` | `0x07` (bins 0–2) `[S]` |
| 900 MHz | `GPU_CC_PLL0_OUT_AUX2` / 2 | `turbo` | `0x07` (bins 0–2) `[S]` |
| 950 MHz | `GPU_CC_PLL0_OUT_AUX2` / 2 | `turbo_plus` | `0x04` (bin 2 only) `[S]` |
| 980 MHz | `GPU_CC_PLL0_OUT_AUX2` / 2 | `turbo_plus` | `0x03` (bins 0–1) `[S]` |

Bring-up recommendation: start Stages G2–G3 at a conservative, universal bin
(`320 MHz` / `low_svs` or `465 MHz` / `svs`) before adding speed-bin-gated OPP
scaling and TSENS thermal throttling (`[C]`). Whether BIMC/DDR interconnect
bandwidth votes over RPM-GLINK are required for full GPU throughput remains
`[U]` until G2/G3 hardware testing.

### 3.5 Dedicated `adreno_smmu@0x059a0000` (`qcom,sm6115-smmu-500`)

| Property | Value | Notes |
| --- | --- | --- |
| Compatible | `qcom,sm6115-smmu-500`, `qcom,adreno-smmu`, `qcom,smmu-500`, `arm,mmu-500` `[S]` | Dedicated GPU SMMU instance, separate from `apps_smmu@0x0c600000` |
| MMIO & IRQs | `0x059a0000+0x10000`; global SPI `163`, CB0..CB7 SPIs `167..174` `[S]` | Power `GPU_CX_GDSC` and enable `mem`/`hlos`/`iface` SMMU clocks **before** touching any register `[C]` |
| Stream specifier | `iommus = <&adreno_smmu 0 1>` (SID `0`, mask `1`) `[S]` | Matches SIDs `0` and `1` |
| Page table model | 4 KiB LPAE stage-1 (`ArmSmmu4K`), 1:1 with 4 KiB CPU pages `[S]`/`[C]` | Per-process TTBR0 switching via `CP_SMMU_TABLE_UPDATE` on Context Bank 0 (`a6xx_gpu.c:292-299`), kernel global space on TTBR1 or shared CB `[C]` |
| Address width & VA cap | `ADRENO_QUIRK_4GB_VA` (`4 GiB` user TTBR0) `[S]`; actual `ID0`/`ID1`/`ID2` IAS/OAS on `0x059a0000` pending G1 probe `[U]` | Note: Wi-Fi W4 proved `apps_smmu` on SM6115 has 36-bit IAS/OAS (`TCR 0x0080351c`, `TCR2 0x00038011`) and faulted when programmed for 39/40-bit (`porting.toml`) `[H]`. G1 must read `adreno_smmu` `ID0..ID2` before writing any register `[C]` |

### 3.6 Firmware Inputs & Zero-Redistribution Path

| Firmware | Purpose | Expected Location on Device | Provenance & Open Audit Items |
| --- | --- | --- | --- |
| `a610_zap.mbn` or split `a610_zap.mdt` + `a610_zap.b00..b02` | TrustZone-signed GPU ZAP shader (`GPU_PAS_ID = 13`, loaded to `pil_gpu_mem` `0x55615000`, `0x2000`) `[S]` | `apnhlos` (`p42`, FAT16 `/image`) per `pmaports-gta4l` `gta4l-firmware-import` (`sm6115-samsung-gta4l.dts` uses `qcom/sm6115/Samsung/gta4l/a610_zap.mbn`) `[S]` | Exact filenames, byte sizes, ELF segments, and SHA-256 hashes on SM-T505N and SM-T500 are `[U]` (Stage G0 TWRP read-only inventory). Load read-only on boot via existing GPT/FAT16/MDT loader (`package/Gta4lWifiMpss.c`), never redistribute `[C]` |
| `a630_sqe.fw` | Adreno 610 CP SQE microcode (`CP_SQE_INSTR_BASE` `0x0830`) `[S]` | `linux-firmware` (`firmware-qcom-adreno-a610` -> `qcom/a630_sqe.fw`) and/or stock `super/vendor/firmware/a630_sqe.fw` `[S]` | Presence and SHA-256 inside stock SM-T505N/SM-T500 `super/vendor` vs `linux-firmware` are `[U]` (Stage G0). Record pin & provenance in `proprietary-files.txt`, never commit binary blob `[C]` |
| GMU firmware | **None** (`[S]`) | N/A | Adreno 610 uses `qcom,adreno-gmu-wrapper`; no `gmu_gen*.bin` exists or is needed `[S]` |

---

## 4. Component-by-Component Audit Against Upstream UniXNU & `LLM-Docs`

### 4.1 Hardware & Platform Comparison: `sheng` (Adreno 740) vs `gta4l` (Adreno 610)

| Dimension | Upstream Reference (`sheng`, SM8550) | Target (`gta4l`, SM6115) | Porting Impact |
| --- | --- | --- | --- |
| GPU Silicon | Adreno 740 (`0x43050a01`, Gen7 / A7xx Gen2) `[S]` | Adreno 610 (`0x06010000`, Gen6 / A6xx Gen1) `[S]` | New A610 HW init, CP init, and PM4 emitter required `[C]` |
| GMU / Power Control | Full GMU + HFI + RSCC/PDC/RPMh `cmd-db` (`Sm8550Platform`, `AdrenoFirmware`) `[S]` | GMU-less (`gmu_wrapper`) + host `gpucc`/`gcc` + RPM-GLINK `SM6115_VDDCX` `[S]` | Drop `AdrenoFirmware`/`Sm8550Platform`; reuse `gta4l` RPM-GLINK + add SM6115 `gpucc` `[C]` |
| GMEM Size & VA | `3 MiB` (`0x300000`) @ `0x01000000` (`SZ_16M` range) `[S]` | `132 KiB` (`0x21000`) @ `0x00100000` (`SZ_1M` range) `[S]` | 23.3× smaller GMEM; A610 tile planner needs small tiles & tight CCU carveout `[C]` |
| UBWC | UBWC 4.0 (`hbb=16`, `swizzle=6`, `macrotile=1`) `[S]` | UBWC 1.0 (`hbb=14`, SMEM HBB override) `[S]` | Start linear-only; UBWC 1.0 is a later optimization `[C]` |
| GPU VA Space | 48-bit (`0x1_0000_0000 .. 0xffff_ffff_ffff`) `[S]` | 4 GiB (`ADRENO_QUIRK_4GB_VA`) `[S]` | Clamp `NativeAdrenoAbiParams.input_bits` and VA allocator to 4 GiB `[C]` |
| CPU / SMMU Page Granule | 16 KiB CPU + 4 KiB SMMU hybrid (4×4 KiB expansion) `[S]` | 4 KiB CPU + 4 KiB SMMU (1:1; ARMv8.0 A53/A73 has no 16K) `[S]` | Supported natively by `ArmSmmu4K` and `LLM-Docs` fallback profile (`CONFIG_XNU_ARM64_16K_PAGES=n`) `[C]` |
| CPU ISA / PAC | `arm64e` (PAC; needs `RustPacBoundary.c` + `rust-pac-rewrite.py`) `[S]` | Plain `arm64` (ARMv8.0; no PAC, no PAN) `[S]`/`[H]` | Simpler bundle link — no PAC symbol rewriting needed `[C]` |
| OS Profiles | macOS 27.3 (`26C5035r`) & iPadOS 27 (`24A446`, AIR 2.9) `[S]` | iPadOS 18.7.12 (`22H390`, active) & 17.7.11 (`21H461`, default) `[S]` | Audit `22H390` `IOAcceleratorES`, bundle discovery, private SPIs, and AIR 2.7 vs 2.9 `[C]`/`[U]` |
| Display Pipeline | SM8550 DPU 9.0 (multi-layer, QSEED4, YUV/UBWC 4.0, hw VBLANK, 120 Hz) `[S]` | GOP framebuffer (`0x5c000000`, `1200×2000`, linear `BGRA8`, `IOMobileFramebufferLegacy`, fixed 60 Hz) `[H]` | Present linear `IOSurface` via GOP first; SM6115 MDSS/DPU direct scanout is a separate phase `[C]` |
| DRAM / Owned Window | 8–16 GiB RAM `[S]` | 3 GiB split DRAM; `1,984 MiB` (`0x7c000000`) DarwinBoot window `[H]` | Strict BO/cache/shader-pool caps; zero unnecessary staging buffers `[C]` |
| BOOT Partition / Payload | Larger UEFI storage / UFS `[S]` | 100,663,296 B BOOT partition; 80 MiB FAT16 payload `[H]` | Must budget `NativeAdrenoMetal.bundle` size inside `NGPUADD2` / 80 MiB payload `[C]` |

### 4.2 Upstream UniXNU Component Audit (`components.toml`)

1. **`gta4lunix/UniXNU` Pin Drift (`[S]`/`[C]`):**
   Comparing `gta4lunix/UniXNU` (`persistence/userdata-store`, `46dfb8c`) against
   upstream `UniXNU/UniXNU` `main` shows `gta4lunix/UniXNU` is missing the
   `NativeMetal` component entry (as well as `NativeIOA2Audio`,
   `QcomSdx70Baseband`, `QcomIris`) and pins older `Adreno740`, `ArmSmmu4K`,
   `AdrenoPM4`, and `GopFramebuffer` revisions. Syncing `gta4lunix/UniXNU`
   (already listed as a `next_action` in `porting.toml` `configuration`) or
   explicitly pinning `ArmSmmu4K`, `AdrenoPM4`, and `NativeMetal` is a clean
   prerequisite before Stage G2/G5 (`[C]`).

2. **`UniXNU/ArmSmmu4K` (`caa70b01`) — REUSE (`[S]`/`[C]`):**
   Pure-C, allocation-free ARM LPAE stage-1 4 KiB page-table builder supporting
   `input_bits = 32..48`, `output_bits = 32,36,40,42,44,48`, both TTBR0
   (`ArmSmmu4KBuild`) and TTBR1 (`ArmSmmu4KBuildUpper`), 2 MiB block entries,
   64 KiB contiguous runs, partial-unmap splitting, and explicit cache/shareability
   validation (`ArmSmmu4K.h`). It matches `unixnu.com/porting/gpu` §3's
   low-overhead rules (exclusive owned-memory batch mapping, TLBIVAL <= 512
   pages vs ASID invalidation, no unconditional submit TLB flush) and runs 1:1
   with `gta4l`'s 4 KiB CPU pages. Verify `adreno_smmu@0x059a0000` IAS/OAS and
   SMR/CB count in G1 before wiring live MMIO programming (`[C]`/`[U]`).

3. **`UniXNU/AdrenoPM4` (`282606b5`) — PARTIAL REUSE (`[S]`/`[C]`):**
   `AdrenoPM4Type4` and `AdrenoPM4Type7` packet encoders (`AdrenoPM4.c`) are
   architecturally shared across A6xx and A7xx. A740-specific raster/VPC/shader
   helpers (`AdrenoRaster.c`, `AdrenoVPC.c`, `AdrenoShader.c`) must not be
   assumed valid for A610 without checking each register offset against Mesa's
   `a6xx.xml` (`[C]`).

4. **`UniXNU/AdrenoFirmware` (`20ad3d7a`) & `UniXNU/Sm8550Platform` (`507be685`) — DO NOT USE (`[S]`/`[C]`):**
   Both implement SM8550 GMU cold start, HFI messaging, and `cmd-db` votes.
   Adreno 610 has no GMU or HFI; SM6115 GPU clock/GDSC/RPM-GLINK helpers belong
   in `UniXNU-sm6115-common` (for shared SM6115 resources per `AGENTS.md`) and
   board-specific firmware/DT wiring in `UniXNU-gta4l` (`[C]`).

5. **`UniXNU/Adreno740` (`0bd6c5e4`) — REUSE ABI & LIFECYCLE, IMPLEMENT A610 HW BACKEND (`[S]`/`[C]`):**
   - **Reusable contract:**
     - `NativeAdrenoABI.h` (ABI v2: `AGXAccelerator` `open_type=0x4147`, tunnel
       selector `0`, magic `0x4e544e4c`, Methods 1–21 including `BoAlloc`,
       `BoImport`, `BoMap`, `Submit`, `SubmitManifestFlex`, `WaitFence`,
       `GetTimestamp`, `GetStatus`, `GetDeviceInfo`, RO shared status page, and
       capability flags). Keeping exact wire compatibility lets
       `NativeMetal`'s `rust/backend-xnu-adreno` work without forking the user-kernel
       protocol (`[C]`).
     - `NativeAdrenoAccelerator.cpp` + `OriginalAcceleratorABI.h` (`IOAcceleratorES`
       136 B base, `AGXAccelerator` class name so Apple sandbox profiles allow
       opens without loading Apple's AGX kext) — subject to `22H390`/`21H461`
       binary ABI qualification (`[S]`/`[U]`).
     - `NativeAdrenoSmmuService.cpp`, `NativeAdrenoHandleIndex.h`,
       `NativeAdrenoVm.h`, `NativeAdrenoBoard.h` patterns.
   - **A740-only code that MUST NOT be executed on A610:**
     - `NativeAdrenoA740HwInit.h` (A740 registers, `a740_hwcg`, 48-entry `a730_protect`),
     - `NativeAdrenoCpInit.cpp` (emits `CP_THREAD_CONTROL` `CONCURRENT_BIN_DISABLE`,
       7-word A7xx `CP_ME_INIT` with `pwrup_reglist_iova`),
     - `NativeAdrenoGmu*` / `NativeAdrenoPwrup*` (GMU/HFI/power-up reglist),
     - `NativeAdrenoPreempt.cpp` (two-ring A740 preemption; defer until single-ring A610 is solid).

6. **`UniXNU/NativeMetal` (`677cdbbb`) — MAINLINE FRONTEND TARGET (`[S]`/`[C]`):**
   - **Directly reusable layers:**
     - `schema/` (`NmCommandBatch`, `FenceToken`, `ResourceContract` — Contracts 1–3 in `LLM-Docs`),
     - `rust/metal-plan`, `rust/backend-xnu-adreno`, `rust/native-metal-v2-ffi`,
     - `objc/NativeAdrenoMetalV2` — already contains `#if !TARGET_OS_OSX` iPadOS
       support (flat bundle layout `NativeAdrenoMetal.bundle/NativeAdrenoMetal`,
       `IOAcceleratorES` discovery, `backboardd` shader cache path, `IOSurface`
       import handling, `OpenGLES.framework` / `MTLCompiler` lookup, and Apple2
       `supportsFamily:` for CoreImage) (`[S]`),
     - `cpp/pm4-a740/third_party/mesa-registers/` — already vendors Mesa
       `85fda3b36405` generated `a6xx.xml.h`, `a6xx-pack.xml.h`,
       `a6xx_descriptors.xml.h`, `a6xx_enums.xml.h`, and `adreno_pm4.xml.h` (`[S]`).
   - **Required A610 & iPadOS 18/17 adaptations (`[S]`/`[C]`):**
     - **`cpp/air-to-nir` (`air_to_nir_cabi.cpp:268,279`):** Add
       `NM_AIR_CHIP_ADRENO_610` (`0x06010000`) and permit `fd_dev_gen() == 6`.
       Audit every gen-7 assumption in `ir3_pipeline.cpp` (e.g., `has_early_preamble`,
       `has_alias_rt`, `lower_fs_deriv_to_shfl_xor` already guards
       `chip_id < 0x43050000u`, `load_global_ir3` `ldg.a`/`stg.a` offsets,
       `widen_fp16_div_for_ftz` already applies to `compiler->gen < 8`, bindless
       descriptor slot layout, UBO/const/imageblock handling). Also verify
       `mtlb_parser.cpp` / `air_to_nir.cpp` accept iPadOS 18.7.12 (`22H390`)
       AIR bitcode (AIR 2.7 vs macOS/iPadOS 27's AIR 2.9) (`[U]`).
     - **A610 PM4 emitter (`cpp/pm4-a610` or gen-dispatched emitter):**
       `cpp/pm4-a740/src/emitter.cpp` contains 95 `CP_SET_AMBLE` calls and
       A740-only registers/constants (`NM_A740_GMEM_TOTAL_BYTES = 3 MiB`,
       `NM_A740_TILE_ALIGN_W = 96`, UBWC 4.0). An A610 emitter consuming the
       same `NmCommandBatch` ABI must emit A6xx Gen1 packets (no `CP_SET_AMBLE`,
       no BV/BR split, no concurrent binning, A6xx descriptor/register encodings,
       `132 KiB` GMEM tile planner at `0x100000`, linear surfaces first, optional
       UBWC 1.0 `hbb=14` later), verified offline with ASan/UBSan and Mesa
       `cffdump` (`[C]`).
     - **`objc/NativeAdrenoMetalV2` on `22H390` `arm64`:** Build for plain
       `arm64` (no `arm64e` PAC shims needed), verify `IOGPUMetalDevice` /
       `_MTLDevice` / `MTLCompiler` SPI compatibility against `22H390` SDK/dyld
       shared cache, and verify 19-protocol conformance (`MACOS_METAL_BUNDLE_CONTRACT.md`
       §1–§2) (`[C]`/`[U]`).

7. **`UniXNU/AdrenoMetal` (`a28c12ee`) — REJECTED (`[S]`/`[C]`):**
   Deprecated by both `unixnu.com/porting/gpu` and `LLM-Docs/en/README.md`.
   Do not adopt `metal2vulkan-runtime` or `libvulkan_freedreno.dylib` for
   `gta4l`; keep `AdrenoMetal/OriginalAcceleratorABI.h` only as a 21-line
   reference for `IOAcceleratorES` sizing (`[C]`).

8. **`UniXNU/GopFramebuffer` (`gta4lunix` `5d28aff` vs upstream `46de7847`) — DISPLAY BRIDGE (`[S]`/`[C]`):**
   `gta4l` currently runs `IOMobileFramebufferLegacy` on GOP `0x5c000000`
   (`package/Gta4lLegacyDisplay22.cpp`, `package/Gta4lLegacyDisplayProbe.cpp`)
   with CPU copy (~4.62 ms mean). Upstream `GopFramebuffer` adds
   `NativeGOPWire.h` (`fb-gpu=1`) and `NativeAdrenoScanoutSync.h` for
   bidirectional GPU/DPU fence synchronization. For `gta4l`, initial GPU
   rendering should target **linear `BGRA8` `IOSurface`s** handed to the
   existing `IOMobileFramebufferLegacy` GOP scanout path with explicit GPU
   fence wait + cache invalidation before CPU copy (`[C]`). That cleanly
   decouples GPU bring-up from a full SM6115 MDSS/DPU/DSI scanout driver,
   which can follow later to eliminate the 4.6 ms copy and tearing (`[C]`).

---

## 5. `gta4l`-Specific Hazards, Budgets & Governance

1. **Memory & Payload Budgets (`[H]`/`[C]`):**
   - **Runtime RAM:** XNU owns `1,984 MiB` (`0x7c000000` at `0x80000000`) out of
     3 GiB physical DRAM (`docs/memory-map.md`). GPU kernel pools, BO caches,
     and userspace shader/descriptor arenas must use tight caps (`NativeAdrenoParamsMemoryPressure`
     reclamation wired from day one; never mirror `sheng` 8–16 GiB cache sizes).
   - **BOOT image & `NGPUADD2` size:** `BOOT` is `100,663,296 B`, payload is
     `80 MiB` (`board.toml`), and current 18.7.12/17.7.11 BOOT images are already
     ~`85.7 MiB` (`porting.toml`). Static Mesa compiler archives (`libvtn.a`,
     `libnir.a`, `libfreedreno_ir3.a`, `libir3encode.a`, etc.) linked into
     `NativeAdrenoMetal.bundle` can be tens of megabytes; Stage G0 must measure
     the stripped `arm64` bundle size and confirm whether it fits inside the
     80 MiB payload (`NGPUADD2`) or requires staging on the Data volume /
     re-evaluating payload size within the `100,663,296 B` BOOT ceiling (`[C]`/`[U]`).
2. **Boot-Argument Budget (`[S]`/`[C]`):**
   - `GTA4L_BOOT_LINE_LENGTH` is fixed at `1,024 B`. On 18.7.12, the worst
     diagnostic line is `457 B` (`porting.toml`), leaving ample headroom for a
     default-off diagnostic `gta4l-gpu=1..5` rung switch. On 17.7.11, the
     explicit line is already `972 B` (`984 B` with `gta4l-log=1`), so GPU
     bring-up **must target 18.7.12 (`22H390`) first** and keep GPU strictly
     default-off until hardware-qualified (`[C]`).
3. **Security & Isolation Invariants (`[S]`/`[C]`):**
   - Never expose `/dev/pmem` or raw physical memory/SMC/RPM writes to userland.
   - Never run `adreno_smmu@0x059a0000` in bypass (`CB_SCTLR.M=0`); enforce
     4 KiB stage-1 translation (`ArmSmmu4K`) with bounded IOVA ranges and
     per-process TTBR0 isolation (`CP_SMMU_TABLE_UPDATE`).
   - On GPU fault or hang, mark the session poisoned, capture fault registers
     (`RBBM_STATUS`, `RBBM_INT_0_STATUS`, `CP_HW_FAULT`, `adreno_smmu`
     `GFSR`/`CB_FSR`/`CB_FAR`), reset `GPU_GX_GDSC`/`GPU_GX_BCR`, and rebuild
     cleanly (`LLM-Docs` Contracts 5–6).
4. **SM-T500 (`gta4lwifi`) vs SM-T505N (`gta4l`) Parity (`[S]`/`[U]`):**
   - Both variants share SM6115 / Adreno 610 and the same GPT partition names
     for `apnhlos`, `modem`, and `super` (`docs/t500-audit.md`,
     `docs/wifi-bringup-plan.md` §3.6).
   - Firmware hashes (`a610_zap*`, `a630_sqe.fw`), QFPROM speed-bin value, and
     SMEM DRAM HBB can differ across units/variants and must be verified on both
     SM-T505N and SM-T500 before hard-pinning single-variant constants (`[U]`).
5. **Privacy & `LLM-Docs` Contribution Governance (`[S]`):**
   - Follow `AGENTS.md` privacy rules strictly (no serials, unique chip IDs,
     usernames, hostnames, emails, IPs, or absolute home paths; no committed
     proprietary firmware).
   - Per [LLM-Docs/en/CONTRIBUTING.md](https://github.com/UniXNU/LLM-Docs/blob/main/en/CONTRIBUTING.md),
     any upstream PR to `UniXNU/NativeMetal`, `UniXNU/Adreno740`,
     `UniXNU/ArmSmmu4K`, or `UniXNU/GopFramebuffer` stays in `Draft` until
     tested and is cross-linked with a `UniXNU/LLM-Docs` progress update.

---

## 6. Phased Bring-Up Roadmap (Stages G0–G6)

Following the staged, host-tested, default-off diagnostic methodology proven in
Wi-Fi W0–W5 (`docs/wifi-bringup-plan.md`) and [unixnu.com/porting/gpu](https://unixnu.com/porting/gpu):

| Stage | Goal | Key Gates & Exit Criteria |
| --- | --- | --- |
| **G0: Host & Read-Only Device Inventory** | Close every `[U]` input with zero boot/kernel code changes | (1) Read-only TWRP inventory of SM-T505N (and SM-T500 when available) `apnhlos` (`a610_zap*`) and `super/vendor/firmware` (`a630_sqe.fw`) with SHA-256 pins; (2) Static audit of `22H390` `IOGPUFamily` (`IOAcceleratorES` size/vtable), Metal bundle search path, and `MTLCompiler` AIR version; (3) Prototype stripped `arm64` `NativeAdrenoMetal.bundle` size check against 80 MiB payload budget; (4) Plan `gta4lunix/UniXNU` sync to upstream `UniXNU` `main` |
| **G1: Read-Only Hardware Probe (`gta4l-gpu=1`)** — implemented, host-verified (section 8) | Confirm live SM6115 GPU/GPUCC/SMMU/QFPROM/TZ state on 18.7.12 | Map via `ml_io_map_unmappable`; read QFPROM `gpu_speed_bin` (`0x01b46006`), SMEM DRAM HBB, `gcc`/`gpucc` initial GDSC/PLL/branch state, `PAS_IS_SUPPORTED(13)`, and (only if `GPU_CX_GDSC`/SMMU clocks are already on, or after safe read-only check) `adreno_smmu@0x059a0000` `ID0`/`ID1`/`ID2`/`SMR`/`S2CR`/`CB`. Zero writes, zero panic, clean TWRP return |
| **G2: Power, Clocks, `adreno_smmu` & ZAP Auth (`gta4l-gpu=2`)** | Bring Adreno 610 out of reset, configure SMMU, and authenticate ZAP | Reuse RPM-GLINK `SM6115_VDDCX` (`low_svs`/`svs`) + `gpucc` PLL0/PLL1 + `GPU_CX_GDSC` + `GPU_GX_GDSC` + GCC/GPUCC clocks; read `RBBM_CHIP_ID` (`0x06010000`); program `adreno_smmu` stage-1 via `ArmSmmu4K` (SID `0`/`1`, verified IAS/OAS, 4 GiB cap); load pinned `a610_zap` from `apnhlos` into `0x55615000` (`0x2000`) and pass TZ `pas_init_image`/`mem_setup`/`auth_and_reset(13)` with `GFSR=0` |
| **G3: SQE Boot, CP Init & Fence Submission (`gta4l-gpu=3`)** | Prove live PM4 command execution and IRQ/fence completion | Execute A610 `hw_init` (12× `*_ADDR_MODE_CNTL`, `a612_hwcg`, `a630_protect`, `GBIF`, `UCHE_GMEM_RANGE`, `CP_MEM_POOL_SIZE=48`, `ROQ`, `UBWC 1.0 hbb=14`), load `a630_sqe.fw`, run `a6xx_cp_init` + `CP_SET_SECURE_MODE(0)`, submit bounded PM4 `CP_MEM_WRITE` + timestamp fence, verify GIC SPI `177` completion, and test timeout/hang recovery |
| **G4: `AGXAccelerator` & `NativeAdrenoABI` v2 (`gta4l-gpu=4`)** | Expose kernel GPU user-client to userspace | Publish `22H390`-qualified `AGXAccelerator` (`IOAcceleratorES` subclass, `0x4147` tunnel, `NativeAdrenoABI` v2 Methods 1–21, RO status page, per-process `CP_SMMU_TABLE_UPDATE`, `IOSurface` import with `ArmSmmu4K` + bounded cache maintenance, strict 1.98 GiB RAM pressure hooks) |
| **G5: `NativeMetal` A610 Bring-Up (`gta4l-gpu=5`)** | Hardware-accelerated Metal rendering into SpringBoard | Add `chip_id=0x06010000` (`gen=6`) in `NativeMetal/cpp/air-to-nir` + A610 PM4 emitter (`cpp/pm4-a610`, 132 KiB GMEM, no `CP_SET_AMBLE`, linear-first); pass all offline `NativeMetal` suites (`verify_schemas.py`, `run_cpp_tests.py`, `cargo test`, `verify_rust_cpp_e2e.py`, `run_air_tests.py`, `cffdump`); stage `arm64` `NativeAdrenoMetal.bundle` via `NGPUADD2` + 4K trust cache; pass compute/blit/3D golden tests, then render `backboardd`/SpringBoard onto linear `IOSurface` -> `IOMobileFramebufferLegacy` GOP |
| **G6: Tuning, DCVS, UBWC 1.0 & Optional MDSS/DPU** | Performance, thermals, and tear-free presentation | Enable speed-bin-gated GPU OPP scaling (`320..980 MHz`) with TSENS thermal ceiling, UBWC 1.0 (`hbb=14`) for private render targets, persistent Format-v3 shader cache on Data, optional two-ring preemption, and (in a separate display track) SM6115 MDSS/DPU direct scanout + hardware VBLANK |

---

## 7. Open Questions Requiring Stage G0/G1 Closure (`[U]`)

1. **Stock firmware inventory (SM-T505N & SM-T500):** Exact filenames, byte
   sizes, and SHA-256 hashes of `a610_zap*` in `apnhlos` (`p42`) and whether
   `a630_sqe.fw` exists in `super/vendor/firmware` or must be staged from
   `linux-firmware` (`[U]`).
2. **`adreno_smmu@0x059a0000` hardware capabilities & TZ policy:** Actual
   `ID0`/`ID1`/`ID2` (SMR count, CB count, IAS/OAS bit widths) and whether EL1
   has direct read/write access to global `adreno_smmu` registers on Samsung's
   TZ/HYP build (`[U]`).
3. **TZ PAS ID 13 (`a610_zap`) behavior:** Confirm `pas_init_image(13)`,
   `pas_mem_setup(13, 0x55615000, 0x2000)`, and `pas_auth_and_reset(13)` succeed
   with the SMCCC resume loop (noting `PAS_IS_SUPPORTED(4)` returned 0 for MPSS
   even though PAS 4 worked) (`[U]`).
4. **QFPROM speed bin & SMEM DRAM HBB:** Live `gpu_speed_bin` (`0x01b46006`)
   and SMEM HBB values on SM-T505N and SM-T500 (confirming max legal OPP and
   whether HBB stays 14) (`[U]`).
5. **BIMC/DDR interconnect bandwidth:** Whether firmware/RPM defaults leave
   sufficient GPU-to-DDR bandwidth or require explicit RPM-GLINK interconnect
   votes (`[U]`).
6. **`22H390` (and `21H461`) Metal & `IOGPUFamily` ABI:** Exact `IOAcceleratorES`
   size/vtable/metaclass, userspace Metal bundle discovery path
   (`/System/Library/Extensions/` vs `/Library/GPUBundles/`), `MTLCompiler`
   emitted AIR bitcode version (2.7/2.6 vs 2.9), and Seatbelt/Launch-Constraint
   requirements (`no-lc=1` vs signed bundle/trust-cache) (`[U]`).
7. **Bundle binary footprint vs 80 MiB payload:** Stripped `arm64` size of
   `NativeAdrenoMetal.bundle` (with static Mesa `ir3`/NIR compiler archives)
   versus remaining headroom inside the 80 MiB FAT16 payload and 100,663,296 B
   BOOT partition (`[U]`).

---

## 8. G1 Implementation (read-only probe, host-verified)

| File | Role |
| --- | --- |
| `package/Gta4lGpuCore.{h,c}` | Portable core: register map from section 3, branch/GDSC/alpha-PLL/RCG decoders, read-access gates, QFPROM speed-bin and OPP table, SMMUv2 `ID0`/`ID1`/`ID2`/SMR/S2CR decoding, read-only SCM call builders |
| `package/Gta4lGpuProbe.c` | Kernel G1 probe started from `bsd_init` when `gta4l-gpu=1`; one kernel thread, `GTA4L-GPU` log lines |
| `scripts/build-gta4l-gpu.py` | Builds `build/gta4l-gpu/libGta4lGpu.a` from the `bsd_init.o` compile record (no-op bootstrap stub on the first pass) |
| `patches/xnu/gta4l-gpu-probe.patch` | Calls `gta4l_gpu_probe_start()` right after the Wi-Fi W1 hook; last entry of `series`, `series-18` and `series-18-core` |
| `scripts/test-gta4l-gpu.py`, `scripts/test-gta4l-gpu-core.c`, `scripts/test-gta4l-gpu-adapter.c` | Host tests (below) |

The archive is listed in both `board.toml` archive plans and force-loaded by
`gta4l_defconfig` and `gta4l_18_defconfig`. No shipped command line or default
sets `gta4l-gpu`; `scripts/check-gta4l-payload.py` recognises `gta4l-gpu=1` as
the `gpu-g1` diagnostic. Pass it with `--kernel-arg gta4l-gpu=1`.

### 8.1 Probe order and access rules

1. **GCC** (always clocked): each GPU branch (`0x36004`, `0x3600c`, `0x36018`,
   `0x36040`, `0x36048`, `0x36100`, `0x71154`) and the vote registers
   `0x79004`/`0x7900c` are read by mapping only the 4 KiB page that holds them.
2. **QFPROM**: the word at `0x01b46004`. Bits `[5..12]` of its upper half are
   the `gpu-speed-bin@6006` cell. The fuse is decoded to the Bengal bin,
   `opp-supported-hw` mask and maximum OPP. An unknown fuse falls back to
   `BIT(0)`, as the Linux driver does.
3. **GPUCC** is read only if `gcc_gpu_cfg_ahb_clk` reports running
   (`CLK_OFF` clear). A read behind a gated AHB interface clock can hang the
   bus. When it is read, the probe logs both PLLs (decoded rate: PLL0
   `1,200,000,000` Hz and PLL1 `639,999,999` Hz for the Linux
   configurations), both GDSCs (CX `PWR_ON` from `GDS_HW_CTRL` because CX is
   votable), both RCGs and all eleven branches.
4. **`adreno_smmu`** is mapped only if CX GDSC is on and `gpu_cc_ahb`,
   `gpu_cc_hlos1_vote_gpu_smmu`, `gcc_gpu_memnoc_gfx`, `gcc_gpu_snoc_dvm_gfx`
   and `gcc_gpu_cfg_ahb` all report running. In that case it reads `sCR0`,
   `ID0/1/2/7`, `sGFSR` and `sGFSYNR0`. It decodes the geometry and rejects
   any layout larger than the 64 KiB window before reading SMR/S2CR or
   context banks. It logs every SMR that matches stream 0 or 1
   (`<&adreno_smmu 0 1>`) and the context bank it translates to, or CB0 if
   no SMR matches.
5. **Adreno core** (`RBBM_STATUS`, `RBBM_INT_0_STATUS`, `CP_HW_FAULT`,
   `CP_SQE_INSTR_BASE`) is read only if both GDSCs and the core, iface,
   mem_iface, alt_mem_iface, gmu and xo clocks report running.
6. **TrustZone**: `IS_CALL_AVAIL(PIL, PAS_IS_SUPPORTED)`, then
   `PAS_IS_SUPPORTED(13)` if that call is available. The SCM call builders
   are byte-identical to the hardware-verified Wi-Fi W1 builders (checked by
   the host test).

A skipped block logs `need=0x…`, using the `GTA4L_GPU_NEED_*` bits in
`Gta4lGpuCore.h`. The probe has exactly one MMIO accessor, and it only loads.
It makes no GCC, GPUCC, GDSC, PLL, SMMU, RPM, PON, IMEM or TCSR write, loads
no firmware and performs no PAS state change or reset. Every mapping uses
`ml_io_map_unmappable(..., 7u)` and is unmapped before the thread exits.

### 8.2 Host verification

`python3 scripts/test-gta4l-gpu.py --require`:

- Static rules: the single load-only MMIO accessor, five maps paired with
  five unmaps, each gate before its window's map, no firmware/RPM/PAS
  mutation symbols, default-off boot argument, the 17/18 series positions,
  the defconfig and `board.toml` wiring.
- `test-gta4l-gpu-core.c` (ASan/UBSan, `-pedantic`): 241 checks plus
  200,000 fuzz rounds. Every decoded SMMU layout keeps CB and S2CR reads
  inside the mapped window.
- `test-gta4l-gpu-adapter.c` (ASan/UBSan): runs the real
  `Gta4lGpuProbe.c` against simulated GCC/QFPROM/GPUCC/SMMU/KGSL windows for
  five power states (argument absent, zero or unsupported; everything off;
  GPUCC only; CX + SMMU clocks; fully powered). It checks that every window is
  byte-identical after the probe, every map is unmapped, and no unpowered
  window is mapped. Two mutants (an injected GPUCC store and a bypassed SMMU
  gate) both fail the suite.

The kernel objects build with the 17.7.11 `bsd_init.o` compile record
(`-Weverything -Werror`). They import only symbols the Wi-Fi probe already
uses on both profiles.

### 8.3 What G1 does not settle yet

Hardware results, the live speed-bin fuse, `adreno_smmu` IAS/OAS and SMR/CB
counts, PAS 13 support and the boot-time power state of GPUCC are all `[U]`
until an owner boot with `gta4l-gpu=1`. If the bootloader leaves
`gcc_gpu_cfg_ahb_clk` or `GPU_CX_GDSC` off, G1 records only the GCC, QFPROM
and TrustZone results. The SMMU ID registers then move to G2, after the power
sequence in section 3.4. The SMEM DRAM highest-bank-bit read (UBWC) and the G0
firmware inventory are not implemented.

---

## 9. G0 Inventory and the G2/G3 Rungs

### 9.1 G0 read-only firmware inventory (SM-T505N, 2026-12-22) `[H]`

Read in TWRP without writing to the tablet. `apnhlos` was already mounted by
TWRP. The `vendor` logical partition (`dm-1`, ext4, 772,083,712 bytes) was
copied to the flash host and read with `debugfs`, so nothing was mounted on the
device. The files stay outside the tree.

| File | Location | Bytes | SHA-256 |
| --- | --- | ---: | --- |
| `a630_sqe.fw` | `vendor` `/firmware/` (inode 1105, one 8-block extent) | 32,264 | `57eece0d8032b0ab2467d856c304ce22f502ae8d4b2f8169b9d1ca890ceb463c` |
| `a610_zap.mdt` | `apnhlos` `/image/` | 6,860 | `f7674f763597b0d8a946a2ca3564135405834bcb6639a895d9250824d4316e0e` |
| `a610_zap.b00` | `apnhlos` `/image/` | 148 | `422ed7993d7cd924ba3200b1acd18c120b0a40f4357b55362eddcbe4a0c8e019` |
| `a610_zap.b01` | `apnhlos` `/image/` | 6,712 | `53d6b246fa7512ffbe7db30ddb868ba0532552f5a89e96804873fb7fff612373` |
| `a610_zap.b02` | `apnhlos` `/image/` | 2,096 | `84c657996f3ec60a90d0c7223faad9b0700074fe00dc55596e0d3ba69b914d33` |

- The SQE microcode version (`buf[0] & 0xfff` after the file header dword) is
  `0x197`. That is at least `0x190`, so `CP_WHERE_AM_I` and the rptr shadow
  are supported (`a6xx_ucode_check_version`). No `linux-firmware` copy is
  needed.
- `a610_zap.mdt` is `.b00` + `.b01` (ELF header/phdrs + hash segment) and is
  the PAS metadata as is. The hardware-verified Wi-Fi MDT parser reports
  three phdrs and one loadable segment (index 2, paddr `0x5000`, 0x830
  bytes). The image is relocatable with span `0x1000`, so it loads at offset
  0 of `pil_gpu_mem` `0x55615000` and `mem_setup(13, 0x55615000, 0x1000)`
  applies.
- The vendor partition also carries `a620/a650/a702` ZAP images and
  `a650_gmu.bin`. They are not used.
- SM-T500 hashes are still `[U]`. A mismatch fails closed at the pin check.

### 9.2 Implementation

| File | Role |
| --- | --- |
| `package/Gta4lGpuHw.{h,c}` | Step-program interpreter. G2 power-up and G3 `hw_init` programs as data. PM4 type-4/7 encoders and ring emitters (`CP_ME_INIT`, `CP_SET_SECURE_MODE`, `CP_WHERE_AM_I`, `CP_MEM_WRITE`, `CP_REG_TO_MEM`, `CACHE_FLUSH_TS`). SMMU SMR/CB selection. SMMU-aperture SCM encoding. Firmware pins. SQE version check |
| `package/Gta4lGpuBringup.c` | Kernel G2/G3 rungs, entered from the G1 thread after the baseline for `gta4l-gpu=2/3` |
| `scripts/test-gta4l-gpu-hw.c` | Interpreter, power-order model, `hw_init` table, PM4, SMMU/SCM/firmware tests. `--verify-dir DIR` checks the pins against stock files |
| `scripts/test-gta4l-gpu-bringup.c` | The real rung against GCC/GPUCC, SMMU (stage-1 walker over the rung's own tables), TrustZone and CP models |

**G2 power-up** (order from `gpucc-sm6115.c`, `gdsc.c`, `clk-alpha-pll.c`,
`clk-branch.c`, `clk-rcg2.c` and the GMU-wrapper resume):

1. GCC: `gcc_gpu_cfg_ahb`, the GPLL0 source votes, `memnoc_gfx`,
   `snoc_dvm_gfx` and `bimc_gpu_axi`.
2. Configure PLL0 (1,200 MHz) and PLL1 (640 MHz). A running PLL is skipped.
3. CBCR wakeup/sleep and GX retention settings.
4. CX GDSC: `gdsc_init` waits, collapse clear, `GDS_HW_CTRL` `PWR_ON`.
5. CX clocks, with the GMU RCG set to 200 MHz from GPLL0/3.
6. GX GDSC: BCR pulse, clamp release, collapse clear, `PWR_ON`.
7. PLL1 enable (bypass, 5 µs, reset release, lock, output).
8. gfx3d RCG at 320 MHz (PLL1 aux/2), then the GX/CX gfx3d branches.

Every poll is bounded. A failure logs the step name and the last value read.
The GPU is then checked with a `CP_SCRATCH(7)` round trip.

**G2 SMMU:**

- Stop on `sCR0.CLIENTPD`, a missing stage-1 or 4 KiB capability, or OAS
  below 36 bits. `sCR0` is never written.
- Reuse an existing GPU SMR (stream 0, mask 1), otherwise take the first
  free one. Use context bank 0, unless another stream already uses it.
- Build the stage-1 tables with the Wi-Fi W4 builder over one contiguous
  256 KiB pool at IOVA `0xa0000000` (inside the 4 GiB A610 VA). The bank
  is programmed with the hardware-verified W4 register order and values,
  followed by TLBIASID, sync and readback.
- Call `QCOM_SCM_MP_CP_SMMU_APERTURE_ID` for bank 0 when TrustZone offers it.

**G3:**

1. Read `a630_sqe.fw` through GPT → `super` → LP metadata → `vendor` →
   ext4, check its pin, and copy it minus the header dword.
2. Run the static A610 `hw_init` program: GBIF halts, TSB, 12×
   `ADDR_MODE_CNTL`, GMU-wrapper CGC plus `a612_hwcg` plus
   `RBBM_CLOCK_CNTL=0xaaa8aa82` (skipped when already set), GBIF QSB, QoS,
   UCHE trap/write/GMEM ranges, ROQ, memory pool, primFIFO, UBWC 1.0
   `hbb=14` (`0xb`/`0xa00000`), hang detect `0x4003ffff`, `a630_protect`
   and the interrupt mask.
3. Program the SQE and ring bases and `RB_CNTL=0x0800020c` (no-update plus
   the WHERE_AM_I shadow), start the SQE and send `CP_ME_INIT`. The rung
   then waits for idle (rptr = wptr, RBBM idle except the CX AHB master, no
   hang).
4. ZAP: GPT → `apnhlos` FAT16, read the pinned `.mdt` into contiguous PAS
   metadata, `init_image(13)` and `mem_setup(13, 0x55615000, 0x1000)`. Load
   the pinned `.b02` into the cacheable-mapped carveout, clean it to PoC and
   call `auth_and_reset(13)`. Then `CP_SET_SECURE_MODE(0)`. Without the PAS
   information call, the rung falls back to the Linux direct
   `RBBM_SECVID_TRUST_CNTL=0`.
5. Two fenced submissions, each with `CP_MEM_WRITE`, a `CP_REG_TO_MEM` of
   `CP_SCRATCH(7)` and `CACHE_FLUSH_TS`. The rung polls each fence and
   checks both values through the CPU after invalidating its cache.

Each failure stops the rung with a status dump: RBBM/CP status, rptr/wptr,
`sGFSR` and the CB0 FSR/FAR/FSYNR0. The GPU, its buffers and the SMMU bank
are left in place for the rest of the boot. No IRQ handler is installed;
completion is polled.

### 9.3 Host verification

`python3 scripts/test-gta4l-gpu.py --require` now also runs:

- **`test-gta4l-gpu-hw.c`** (37,980 checks). The power program runs against
  a GCC/GPUCC model that rejects any GPUCC access with the GPU AHB off, CX
  clocks before the CX GDSC, GX before CX, GX with the clamp or reset
  asserted or without a reset pulse, a PLL leaving bypass after reset,
  output before lock, gfx3d switched to a stopped PLL, and branches enabled
  before their RCG. The final tree decodes to PLL1 639,999,999 Hz, gfx3d
  ~320 MHz and GMU 200 MHz. The `hw_init` table is compared register by
  register with independently written Linux values. The PM4 parity is
  checked against a brute-force reference.
- **`test-gta4l-gpu-bringup.c`** (119 checks, six scenarios):
  - Full G3. Every packet is parity-checked and executed through the
    rung's real page tables. The PAS calls carry the exact metadata and
    carveout arguments, and memory writes are dropped until the secure-mode
    exit.
  - G2 only.
  - GX stuck: no KGSL or SMMU access.
  - `CLIENTPD`: no SMMU write.
  - SQE pin mismatch: no `hw_init`.
  - Dead CP: idle timeout and dump.
  - No PAS information: direct trust release.
  - PAS authentication refused: no submission.
  - Mutants that drop the secure-mode exit or corrupt the opcode parity
    both fail the suite.
- `GTA4L_GPU_FIRMWARE_DIR=<stock dir>` verifies the three pins against the
  inventoried files.

The four objects build with the 17.7.11 kernel compile record
(`-Weverything -Werror`). All their imports resolve in the kernel link
archive or in the force-loaded Wi-Fi and eMMC archives.

Not covered by host tests: the VDDCX corner (G2 relies on the boot-time CX
level for 320 MHz/`low_svs`; an RPM vote shares the Wi-Fi RPM-GLINK channel
and is deferred), BIMC/DDR bandwidth votes, GPU IRQs, GPU power-down, OPP
scaling, and every userspace layer (section 6 G4–G6).


### 9.4 G3b: the 2D engine (`gta4l-gpu=4`)

`gta4l-gpu=4` runs G3, then renders with the A6xx 2D engine
(`gta4l_gpu_emit_2d_init()` / `gta4l_gpu_emit_2d_fill()` in
`Gta4lGpuHw.c`). The sequence follows the pinned Mesa `85fda3b36405` turnip
`r2d_*` and gallium `fd6_blitter.cc` clear path, with the A610 values from
`freedreno_devices.py`:

1. Static state: the raw magic registers and `RB_DBG_ECO_CNTL=0x04100000`,
   `RB_RBP_CNTL=1`.
2. Per fill:
   1. CCU clean/invalidate events.
   2. `CP_SET_MARKER(RM6_BLIT2DSCALE)`.
   3. WFI, then `RB_CCU_CNTL=0x01000001` (sysmem: fast clear off, color CCU at
      `0x2000` after the one 8 KiB depth cache).
   4. `GRAS_A2D_DEST_TL/BR`, `RB_A2D_CLEAR_COLOR_DW0..3`, and
      `RB_A2D_BLT_CNTL`/`GRAS_A2D_BLT_CNTL=0x00f03080` (mask 0xf,
      `FMT6_8_8_8_8_UNORM`, `R2D_UNORM8`, solid color).
   5. `SP_A2D_OUTPUT_INFO=0xf180` and `RB_A2D_PIXEL_CNTL=0`.
   6. Linear BGRA8 destination (`0x430`, WXYZ swap) with zeroed flag
      buffers.
   7. `CP_BLIT(BLIT_OP_SCALE)`, WFI, `PC_CCU_FLUSH_COLOR_TS`, WFI.

The rung fills a 128×128 surface in the pool with `(0x20,0x40,0x80)`, then
fills the inner 64×64 square at (32,16) with `(0xff,0,0)`. The CPU checks
every pixel after invalidating its cache. It then fills a 256×64 rectangle
at (472,60) directly in the GOP framebuffer. The first 1 MiB of
`0x5c000000` is mapped at IOVA `0xa0100000` before the bank is enabled, and
the CPU reads the rectangle back through an uncached mapping.

The host CP model runs type-4 register writes and a 2D engine that buffers
pixels in a model CCU until `PC_CCU_FLUSH_COLOR_TS`. It rejects a blit
without the sysmem CCU value, the 2D marker, the A610 blit/output/destination
values or `RB_DBG_ECO_CNTL`.

---

## 10. Hardware Runs (SM-T505N, iPadOS 18.7.12 22H390)

Each image is written once to BOOT only, with full readback and with RECOVERY,
EFS, sec_efs, the userdata manifest and both vroots verified unchanged. It is
booted through `twrp reboot` and returns to TWRP after `gta4l-usb-return=600`.
The `GTA4L-GPU` lines are read from the eMMC log window
(`scripts/pull-gta4l-log.sh`). Command line additions: `gta4l-log=1
gta4l-buttons-log=1 gta4l-usb-return=600 gta4l-gpu=3`. No Wi-Fi rung was
enabled.

### 10.1 `gpu1` — BOOT `135e4367…`, kernel `4f7f8b80…` (AMFI copy `c7463d70…`), payload `3c388d2c…`

Preflight: 17/17 gates, including `test-gta4l-gpu.py`. iPadOS came up
(Apple USB at 188 s) and the tablet returned to TWRP at 665 s.

- **G1 baseline `[H]`:**
  - The bootloader leaves the GPU off. Both GDSCs are collapsed (GDSCR
    `00222001`, clamp asserted) and PLL0/PLL1 are unconfigured (mode/L 0).
    Both RCGs run from XO.
  - `gcc_gpu_cfg_ahb` runs (`00000009`), so GPUCC was readable. The SMMU
    (`need=0x7c`) and core (`need=0xfac`) reads were skipped.
  - Several branches are enabled but report `CLK_OFF`: GCC `memnoc_gfx`
    `80004221` and GPUCC `ahb`/`cxo`/`gx_cxo` `80000001`.
- **Speed bin `[H]`:** QFPROM word `0x19010000` gives fuse 200, Bengal bin 2,
  `opp-supported-hw` 0x4, 7 OPPs, maximum 950 MHz.
- **TrustZone `[H]`:** the PIL `PAS_IS_SUPPORTED` information call is
  available, and `PAS_IS_SUPPORTED(13)` returns 0. The MPSS query gives the
  same answer, yet MPSS boots through PAS, so G3 does not treat this as
  unsupported.
- **G2 `[H]`:** the power program stopped at step 7, the
  `gcc-gpu-snoc-dvm-gfx-on` poll, with the branch still `80000001` after
  enable. No KGSL or SMMU register was touched and the boot continued
  normally.
  - Cause: with `GPU_CX_GDSC` collapsed, the GCC GPU NoC/BIMC branches do
    not leave `CLK_OFF` (see the baseline above). Linux powers the GDSCs
    before enabling these clocks.
  - Fix: the GCC `memnoc_gfx`/`snoc_dvm_gfx`/`bimc_gpu_axi` enables now
    follow `cx-gdsc-on`. Both host models enforce the same rule, so the old
    order fails the suite.

### 10.2 `gpu2` — BOOT `b98b74c0…`, kernel `ea18aa41…` (AMFI copy `e933dd7a…`), payload `448de7d2…`

Preflight: 17/17 gates. The SSH session dropped while issuing `twrp reboot`,
but the reboot ran: iPadOS came up and the tablet auto-returned to TWRP.

- **G2 passed on hardware `[H]`:**
  - All 68 power steps: CX `GDS_HW_CTRL` `80001fe0`, GX GDSCR `f8282000`,
    PLL1 mode `c0000007`, gfx3d CFG `0x303` (320 MHz).
  - `RBBM_STATUS` `00000001`, and the `CP_SCRATCH(7)` round trip matches.
- **`adreno_smmu` `[H]`:**
  - `sCR0` `002f0406` (CLIENTPD clear); 4 SMRs and 5 context banks.
  - IAS/OAS 36 bits, UBS 48 bits, stage-1 with 4 KiB tables, no EXIDS.
  - SMR 0/CB0 programmed and read back (TCR `0080351c`, TCR2 `00038011`,
    SCTLR `00000067`).
  - TrustZone accepted `CP_SMMU_APERTURE(0)` (status 0, result 0).
- **G3 `[H]`:**
  - The eMMC driver was ready after 2.75 s. `super` was found through the
    GPT, and `a630_sqe.fw` read from vendor matched its pin (version
    `0x197`).
  - The 141-step `hw_init` passed with no out-of-window access, and the SQE
    and ring were programmed.
  - `CP_ME_INIT` then did not complete: `RBBM_STATUS` `00800005`, `INT_0`
    `00800200` (hang detect + CP hardware error), `CP_INTERRUPT_STATUS`
    `00000080`.
  - CB0 reported `FSR` `00000408` (permission fault, AArch64 format),
    `FAR` `0xa0008000` (the SQE base) and `FSYNR0` `00000043` (level-3
    **instruction** fetch).
  - Cause: the CP fetches the SQE microcode as instruction accesses, and the
    shared W4 table builder marks every leaf PXN/UXN.
  - Fix: `gta4l_gpu_smmu_allow_exec()` clears XN on the GPU pool's leaves
    (Linux `io-pgtable-arm` sets XN only for `IOMMU_NOEXEC`). The host SMMU
    walker now faults instruction fetches on XN pages.

### 10.3 `gpu3` — BOOT `d14358fc…`, kernel `0475f26a…` (AMFI copy `71539bde…`), payload `6121f7e9…`

Preflight: 17/17 gates, with `gta4l-usb-return=150`. iPadOS came up at
189 s and the tablet was back in TWRP at 222 s.

- **G2:** passed again with the same values `[H]`.
- **`CP_ME_INIT` completed `[H]`:** idle after 1 ms, rptr = wptr = 12. The
  SQE now runs from the executable pool.
- **The WHERE_AM_I rptr shadow read 0 `[H]`.** `gpu4` shows the shadow
  updating before the ZAP exit, so this was caused by the SQE fault below,
  not by secure mode.
- **Second SMMU fault `[H]`:** CB0 `FSR` `00000408`, `FAR` `0xa000a260`
  (inside the SQE), `FSYNR0` `00000063`, a level-3 **privileged** instruction
  fetch.
  - Cause: under stage-1 rules, memory writable at EL0 is implicitly PXN, and
    the W4 leaves set `AP[1]` (EL0 read/write).
  - Fix: `gta4l_gpu_smmu_set_readonly()` sets `AP[2]` on the SQE pages, as
    Linux maps the `MSM_BO_GPU_READONLY` microcode BO.
- **ZAP `[H]`:** stopped at the `apnhlos` mount with status 3 (`BOUNDS`).
  - Cause: the stock FAT16 boot sector claims more sectors than the GPT
    partition holds. The Wi-Fi W3 BDF path handles the same partition.
  - Fix: mount with the FAT-claimed size from
    `gta4l_gpu_fat_mount_bytes()`, with every read bounded to the partition
    end.
- **Host models now enforce both rules:** privileged SQE fetches fault on
  XN or EL0-writable leaves, and the eMMC stub serves an over-claiming
  `apnhlos` boot sector while counting any read past the partition.

### 10.4 `gpu4` — BOOT `04e6087b…`, kernel `1ec16894…` (AMFI copy `984c37b2…`), payload `623f4420…`: **G3 passed**

Preflight: 17/17 gates. iPadOS came up at 190 s and the tablet was back in
TWRP at 222 s. G2 was unchanged. Every G3 step passed on hardware `[H]`:

- **SQE and CP:** SQE `0x197` pinned and run from read-only executable
  pages. The 141-step `hw_init` passed. `CP_ME_INIT` went idle after 1 ms
  with rptr = shadow = 12.
- **`apnhlos`:** GPT partition 100,663,296 B; the FAT claims 188,743,680 B
  and is mounted with reads bounded to the partition.
- **ZAP:** `a610_zap.mdt` (6,860 B) and `.b02` (2,096 B) matched their pins.
  `PAS_INIT_IMAGE(13)`, `PAS_MEM_SETUP(13, 0x55615000, 0x1000)` and
  `PAS_AUTH_AND_RESET(13)` all returned status 0, result 0, even though
  `PAS_IS_SUPPORTED(13)` answers 0. `CP_SET_SECURE_MODE(0)` went idle after
  1 ms (rptr = 17).
- **Fenced submissions:** two submissions each completed in 1 ms through
  adreno_smmu CB0. `CP_MEM_WRITE` wrote `c0ffee01`/`c0ffee02`, and
  `CP_REG_TO_MEM` copied `CP_SCRATCH(7)` = `47544134`. The CPU read both back
  after invalidating its cache.
- **Final state:** `RBBM_STATUS` `00000001`, `INT_0` 0, `CP_HW_FAULT` 0,
  `sGFSR` 0, CB0 `FSR` `00000400` (format field only, no fault), rptr = wptr
  = 49. The boot continued to iPadOS normally.

The source state behind this image is recorded outside the tree as a single
SHA-256 over `git rev-parse HEAD`, `git diff` and the untracked GPU files.


### 10.5 `gpu5` — BOOT `f1a0a393…`, kernel `f1be6371…` (AMFI copy `5ca7b1fe…`), payload `39105b2e…`: **G3b rendered**

`gta4l-gpu=4`, preflight 17/17 gates. The tablet returned to TWRP at 220 s.
The 5-second USB poll did not catch the Apple device window this time, but
the return timing matches the earlier runs. G1 to G3 repeated the `gpu4`
results. G3b on hardware `[H]`:

- **Off-screen surface:** the 128×128 BGRA8 surface held exactly 12,288
  pixels of `ff204080` and 4,096 of `ffff0000` (the inner 64×64 square at
  32,16), with 0 wrong pixels. The fill fence completed in 1 ms.
- **GOP framebuffer:** the 256×64 rectangle at (472,60) read back as
  `ff3090ff` in all 16,384 pixels, and the pixel above it was untouched
  (`ff000000`). The fence completed in 1 ms.
- **Final state:** `RBBM_STATUS` `00000001`, no interrupt, no CP hardware
  fault, `sGFSR` 0, CB0 `FSR` `00000400` (no fault), rptr = wptr = 249.

This meets the porting record's first rendering milestone: the A610
renders a known image through the CP, the 2D engine, the CCU and
adreno_smmu, and the CPU checks it pixel by pixel.

### 10.6 `gpu6` — BOOT `52308fdf…`, kernel `624afc32…` (AMFI copy `57389ebd…`), payload `4d23fc9d…`: **G4a service published**

`gta4l-gpu=5`, preflight 17/17 gates. BOOT was the only partition written;
EFS, sec_efs and RECOVERY matched before and after, and the post-write full
p69 hash was `820ebbb8…`. The tablet left TWRP at 2 s, showed the Apple
device at 189 s and returned to TWRP at 215 s `[H]`:

- G1 to G3b repeated the `gpu5` results. The surface had 0 wrong pixels, and
  the GOP rectangle was `ff3090ff` with 0 wrong pixels. The owner saw the
  blue 256×64 rectangle above the Apple logo on the panel. That is the first
  GPU-rendered output seen on the display, not only read back.
- `g4 service Gta4lGpu registered`, `g4 service ready=1 published=1`, and
  `g5 done ok=1 bad=0`. Final state: `RBBM_STATUS` `00000001`, no interrupt
  or CP fault, `sGFSR` 0, CB0 `FSR` `00000400` (no fault), rptr = wptr = 249.
- Publishing the service did not change the boot: the OS reached userspace
  and the timed USB return worked as before.

After this run, the G4a user client was restricted to administrator (root)
tasks (`clientHasPrivilege(kIOClientPrivilegeAdministrator)`). Submitted PM4
runs in the one shared GPU address space, which includes the ring, the
memptrs and the GOP.

## 11. Userspace GPU path: NativeMetal only

The owner chose the **NativeMetal** architecture for all userspace GPU
work (2026-12-22). UniXNU's LLM-Docs index (`90f1a31`) calls it the active
mainline: native Metal → Adreno, with no metal2vulkan, Vulkan/Turnip or
libLLVM. It marks `m2v` (metal2vulkan + Turnip + AdrenoMetal) as deprecated,
not for new ports. This port therefore does not use AdrenoMetal, Turnip or
metal2vulkan. That includes the older a6xx Turnip-based trees: OnePlus 6T
`johnpanos/NativeMetal` `fajita-a630`, IOS-26-Hot (A640), and nabu (A640).
Those trees remain hardware references only, for A6xx register and packet
behaviour.

**Gap analysis, NativeMetal `main` (`7b8620c`) against gta4l** `[S]`:

| Layer | NativeMetal today | gta4l needs |
| --- | --- | --- |
| Kernel ABI | `UniXNU/Adreno740`: `AGXAccelerator` (`IOAcceleratorES`, open type `0x4147`, tunnel selector 0, magic `0x4e544e4c`), NativeAdrenoABI v2 up to Method 21 `SubmitManifestFlex` | The same ABI from a GMU-less A610 backend over the hardware-verified G2/G3 sequences (power, adreno_smmu, SQE, ZAP, hw_init, ring, fences). `xVanTuring/Adreno610` (`3ef7068`) adds an A6xx generation (`setGeneration(6)`) to Adreno740's ring, CP init and IRQ decode; this is a host-tested starting point. |
| PM4 emitter | `cpp/pm4-a740` | A6xx gen1 emitter (A610: 1 CCU, 128 KiB GMEM, no `CP_SET_AMBLE`, no BV/BR split, no APRIV), using the same pinned Mesa `a6xx.xml.h` / `fd6_pack.h` |
| Compiler | `cpp/air-to-nir` (AIR 2.9 → NIR → IR3) | IR3 for `chip_id 0x06010000` (gen 6), and AIR as emitted by the 22H390 `MTLCompiler` |
| Frontend | `objc/NativeAdrenoMetalV2`: `IOGPUMetalDevice` subclass, macOS 27 / iOS 27 arm64e, PAC boundary | iPadOS 18.7.12 (22H390) arm64 (no PAC). Requires the `IOGPUMetalDevice` contract and private SPI of that OS. |
| Delivery | `NativeAdrenoMetal.bundle` through the NGPUADD2 addon, `gpu-addon=1`, owner trust | The same: the existing `zzy-native-gpu-addon-mount.patch` `addons/` → `/System/Library/Extensions` mount, 4 KiB-signed, CDHashes appended to the 22H390 trust bundle |

The board-specific G4a user client (`Gta4lGpu`, section 9) stays a
diagnostic rung. The NativeMetal kernel interface replaces it, and its
userspace probe (G4b) was not flashed.

**Scope:** iPadOS 18.7.12 (22H390) only. iPadOS 17.7.11 gets this later
through a static backport; no 17 inputs are produced now (owner,
2026-12-22).

### 11.1 Kernel reference: a GMU-less A610 already runs NativeAdreno

`xVanTuring/UniXNU-tb128fu` (`a9c3863`, Lenovo TB128FU, SM6225, A610 v2
`0x06010001`, no GMU, iPadOS 17.7.11) builds **Adreno610** `[S]`. Adreno610
is the `tb128fu` branch of `xVanTuring/Adreno610`, pinned at `43848231`: a
GMU-less a6xx build of Adreno740's NativeAdreno (`scripts/build-adreno610.py`).
It links only the GPU half: context, SMMU context/memory, memory, CPU, VM,
ring, submit, timer, user client, publish, CP init and IRQ. It also uses the
ArmSmmu4K fork `b464afc9` and AdrenoPM4. Its board probe
(`package/GpuProbe.cpp`, stage 7) makes these calls in order:

1. `NativeAdrenoGpuContextBringup(smmu, 0x10000, bank 0, asid, slot 0/SID 0,
   slot 1/SID 1)`. ArmSmmu4K claims context bank 0 and the five kernel
   buffers: SQE, ring, memptrs, power-up list and scratch
   (`NativeAdrenoGpuContextBuffers`).
2. Board hw_init. The SQE goes into NativeAdreno's buffer, then
   `NativeAdrenoRing` attaches and `NativeAdrenoCpInit` runs generation 6:
   `CP_ME_INIT` alone, `A6XX_INT_MASK` `0x03d0e242`, the fence as
   `CACHE_FLUSH_TS`.
3. ZAP and `CP_SET_SECURE_MODE(0)` through the ring, then
   `NativeAdrenoTimer`.
4. The staged `AGXAccelerator` static initializer, then
   `native_adreno_publish(vm, submit, ring, clock, timer, device_info, …)`.
   Device info: chip `0x06010001`, GMEM `0x21000` at `0x1000000`, UCHE trap
   `0x1fffffffff000`, client IOVA window `0x20000000`+`0x60000000`, highest
   bank bit 14, client-chosen IOVAs.

Its README reports the A610 powered, the SMMU context, ZAP, CP and
interrupt up, NativeAdreno published, and the user-client self test passing
on hardware. Its userspace was the m2v stack, which this port does not
reuse.

### 11.2 Plan for the 22H390 NativeMetal kernel rung (`gta4l-gpu=6`)

| Step | Work | Exit |
| --- | --- | --- |
| N1a | Fetch Adreno610 `43848231`, the ArmSmmu4K fork `b464afc9` and AdrenoPM4 `282606b5` as pinned inputs. Build the GPU half with the `bsd_init`/`IOPlatformExpert` recipes, plus the staged `AGXAccelerator` against the recorded **22H390** `IOAcceleratorES` bindings (`gpu-original-bindings.S/.json`). | Archive builds; every `NativeAdreno`/`ArmSmmu4K`/`AdrenoPM4` symbol resolves; ABI check against the 0x88-byte, 168-slot base |
| N1b | `gta4l-gpu=6`: G1, the verified G2 power, then steps 1–4 of 11.1 with gta4l's inputs: adreno_smmu `0x059a0000`, SID 0 mask 1 → slots 0/1, the verified A610 `hwinit_steps`, the pinned `a630_sqe.fw`, the ZAP through TZ PAS 13, and chip `0x06010000` (v1, GMEM 132 KiB). | Host model passes; on hardware `AGXAccelerator` is published and a NativeAdreno IB completes |
| N2 | NativeMetal userspace for A610 (gen 6) on 22H390 arm64: the PM4 emitter, IR3 for gen 6, and the frontend's `_MTLDevice` discovery contract on iPadOS 18 | Offline NativeMetal suites, then device discovery and a known image |

### 10.7 `gpu7` — BOOT `352d3089…`, kernel `c219a9c4…` (AMFI copy `89ccfb9b…`), payload `bdd5dc44…`: **NativeAdreno runs the A610**

`gta4l-gpu=6`, preflight 17/17 gates. BOOT was the only partition written;
EFS, sec_efs and RECOVERY matched, and the post-write full p69 hash was
`aa2adc3d…`. The tablet left TWRP at 2 s and returned at 216 s `[H]`.

Linking `libGta4lNativeAdreno.a` moved `__TEXT_EXEC` up by 0x4000. The
22H390 panic-screen cave moved with it, from `0xfffffff0074ca04c` to
`0xfffffff0074ce04c` (the same 0xfb5-byte zero run), and the 18 profile
`entry_probe_panic_cave` was updated. The first gpu7 payload build had
stopped on the old address, before any flash.

| Step | Result |
| --- | --- |
| G1 + G2 power | Same as `gpu4`–`gpu6`. SQE read from vendor and pin OK (`0x197`, WHERE_AM_I). |
| NativeAdreno context | `NativeAdrenoGpuContextBringup` status 0: ArmSmmu4K took CB0 (OAS 36) with a 128 MiB BO pool. CB0 `ACTLR` `3 → 1` (CPRE off), TLB sync 0. Kernel buffers: SQE `0x100000` (`0x13000`), ring `0x200000` (32 KiB), memptrs `0x300000`, power-up list `0x301000`, scratch `0x302000`. |
| hw_init | gta4l's 141-step program, 0 failed, 0 bad accesses; GMEM then moved to 16 MiB. |
| CP | Generation-6 `CP_ME_INIT` fence 1 seen. The `CP_MEM_WRITE` scratch read back `a6100c0d`. `RBBM_STATUS` `00000001`, rptr = wptr = 27, no CP or SMMU fault. |
| ZAP | PAS 13 init, mem_setup and auth all ok. `CP_SET_SECURE_MODE(0)` through the NativeAdreno ring completed. |
| Publish | `NativeAdrenoSubmit` and the CP timer attached; `native_adreno_publish` 0; the service is published. |
| User-client self test | Round 1: 4/4 dwords, 18/18 steps. Round 2: 4/4, 18/18. The second round shows the client slot and IOVAs are reused after `clientClose`. Final rptr = wptr = 70, no fault. |

This is the NativeAdrenoABI v2 kernel path NativeMetal's
`backend-xnu-adreno` uses (open type `0x4147`, BO alloc/map, CPU views,
submit, fence wait, timestamp), running on gta4l under 22H390. What remains
before Metal: the GPU interrupt (fences poll at 20 µs today), registering
the staged `AGXAccelerator` (already linked, its initializer outside
`__mod_init_func`) once the bundle exists, and the NativeMetal userspace
(section 11, N2).

### 10.8 `gpu8` — BOOT `87c1dd85…`, kernel `5a329743…` (AMFI copy `3a774160…`), payload `b7f9c9d1…`: **SPI 177 interrupt-driven fences**

`gta4l-gpu=6`, preflight 17/17 gates. BOOT was the only partition written;
EFS, sec_efs, RECOVERY, the userdata manifest and both vroots matched
before and after, and the post-write full p69 hash was `1d180058…`. The
tablet left TWRP at 2 s and returned at 218 s (log generation 241: 264
blocks, 180,945 B, 0 missing, 0 torn) `[H]`.

`package/Gta4lGpuNative.cpp` attaches the stock `kgsl_3d0_irq` line
(SPI 177, level-high, INTID 209) via `armcpu_spi_attach` after
`CP_SET_SECURE_MODE(0)`. The handler clears `RBBM_INT_0_STATUS` via
`RBBM_INT_CLEAR_CMD`, guards against repeating non-timestamp error storms
(>100,000 repeats masks `RBBM_INT_0_MASK`), and wakes fence waiters with
`thread_wakeup`. `naIdle` sleeps up to 100 µs on that event when
interrupts/preemption allow, falling back to 20 µs spin before attach
(`gta4l-gpu-irq=0` forces polled fences).

- **IRQ attach & probe:** `irq attach=0x0 readback=a002 router=0 count=1->2
  seen=00100000 masked=0 fence=1 int0=00000000 sleeps=1`. The pending
  `CACHE_FLUSH_TS` (bit 20, `0x00100000`) fired IRQ #1 on attach and
  cleared cleanly; the `CP_NOP` fence fired IRQ #2 and woke the sleeper.
- **User-client self test:**
  - Round 1: `matched=4/4 steps=18/18 first-error=0x0 irqs=3 sleeps=2
    spins=3` (all 3 spins were pre-attach; 0 post-attach spins).
  - Round 2: `matched=4/4 steps=18/18 first-error=0x0 irqs=4 sleeps=2
    spins=3`.
- **Final state:** `rbbm-status=00000001 rptr=78 wptr=78 hw-fault=00000000
  cp-int=00000000 int0=00000000 cb0-fsr=00000400`, `native done ok=1`.

The NativeAdreno kernel rung (power, ArmSmmu4K CB0, A610 `hw_init`, gen-6
CP, ZAP/secure exit, SPI 177 IRQ-driven fences, NativeAdrenoABI v2 publish
and user-client self test) is now complete on hardware; only registering
the staged `AGXAccelerator` (held until the NativeMetal bundle is built)
and N2 userspace remain.

### 11.3 N2 inventory: NativeMetal userspace for A610 on 22H390 `[S]`

Sources: NativeMetal `main` `7b8620c`, upstream UniXNU `main` `484b8a6`
(`scripts/build-native-metal-plugin.py`, 1,199 lines, targets `macos27`
and `ios27`, both arm64e), and the sheng board's `gpu_backend = "native"`.

| Piece | Size | A610 / 22H390 work |
| --- | --- | --- |
| `objc/NativeAdrenoMetalV2` | 48.6k lines ObjC++ | On iOS the principal class is a `_MTLDevice` subclass entered through `initWithAcceleratorPort:`, backed by a dynamically built device class (`nm_v2_metal_device_class`). This is the same discovery contract the iPadOS 17 AdrenoMetal plugin used (`IOAcceleratorES` → `MetalPluginName` → bundle → principal class). Port it to the 22H390 `_MTLDevice`/`IOGPU` private SPI, built as arm64 without the PAC boundary. |
| `cpp/air-to-nir` | AIR → Mesa NIR → IR3 | Chip-parametric through Mesa `fd_dev_info` (`nm_air_compiler_create` today accepts only the A740 and A750). Allow `0x06010000` (A610, gen 6), audit the A7xx-only options (preamble constants, SALU, scalar ALU), and check AIR as the 22H390 `MTLCompiler` emits it. |
| `cpp/pm4-a740` | 26.6k lines C++ | The A740 emitter: GMEM/binning, sysmem 3D, descriptors, UBWC 4.0 and the IB writer. Needs an A6xx gen-1 backend: one CCU, 132 KiB GMEM, no BV/BR, no `CP_SET_AMBLE`, UBWC 1.0, a6xx register variants from the same pinned Mesa `a6xx.xml.h`. Linear/sysmem first, GMEM later. |
| `rust/metal-plan`, `backend-xnu-adreno` | Rust | Planner and the NativeAdrenoABI v2 backend, whose kernel side runs on gta4l (10.7). Check the chip and limit tables. |
| Build | upstream `build-native-metal-plugin.py` | Add an `ios18` target: `arm64-apple-ios18.0`, Rust `aarch64-apple-ios`, Mesa compiler archives for that triple, the iPhoneOS SDK (Xcode 27.1 on the build Mac), 4 KiB signing. The build Mac now has Rust 1.100.1 with `aarch64-apple-ios` and a venv with mako/pyyaml (2026-12-22). |

### 11.4 A610 buffer blits and segment synchronization

NativeMetal component work started from `7b8620cbd28a257d87d67d1ce3298dd4ad7f8911`.
The pinned Mesa register reference is `85fda3b36405bcaea8bffc64aa4f2651dc90770d`.
The gpu8 kernel and its interrupt handler were already validated on 22H390
in section 10.8.

- NativeAdreno's gen-6 framed ring writes the IBs between UCHE/CCU
  invalidation at entry and a kernel-owned `CP_EVENT_WRITE(CACHE_FLUSH_TS |
  IRQ)` at exit. The exit event writes the fence page observed by the
  waiter. Its opcode is also 0x46 on gen 7, with a different payload.
- The initial emitter draft reused the A740 prologue and post-barriers.
  Its event translation needed a writable GPU sequence-number address,
  but the A610 FFI configuration disabled the VSC buffer used for that
  address. The A740 prologue also programs generation-specific registers.
- The A610 path accepts aligned linear buffer fill and non-overlapping
  copy, plus barriers and NOPs. It uses `CP_MEM_WRITE` and
  `CP_MEM_TO_MEM` and checks each span against the batch's buffer
  references. It drains CP writes with `CP_WAIT_MEM_WRITES` before a
  dependent operation and before an IB ends with outstanding writes.
  This covers both an IB split within one kernel submission and the final
  return to the kernel ring. It requires one reserved dword per segment
  for the drain. Each segment retains the BO references it uses.
- Shader dispatch and raster commands return unsupported until the
  generation-specific pipeline and cache ownership are implemented.
  Timestamped userspace cache events, when needed for those operations,
  require a mapped scratch allocation retained through the fence.

The changes are in the local NativeMetal component checkout at
`.cache/gpu-native/NativeMetal`. The next device check is to submit a fill
followed by a copy through NativeAdreno on 22H390, force an IB split, and
compare the destination after the IRQ fence. This precedes bundle discovery
and `AGXAccelerator` registration.

**Host verification.** NativeMetal's `tools/run_cpp_tests.py` C++ test
binaries passed under Clang ASan/UBSan, including the new
`test_a610_cp_blit_segment_sync` case. Both A610 chip IDs produced the
expected packet sequence in one IB and across a forced split. The test also
covers BO references, a barrier-only batch, out-of-range buffer spans,
and a rejected compute dispatch. The external `cffdump` fixture comparison
requires the upstream capture tools. `tools/verify_schemas.py` passed.
The Rust workspace passed 129 tests with
`CCACHE_DISABLE=1 CXX=g++ RUSTFLAGS="-C link-arg=-no-pie" cargo test --workspace --offline`
on Linux with loopback TCP available for the RPC test.

Adreno610 `43848231e83ab219fe0852437dce2d42d41d0fcf`'s
`tests/test_ring.cpp` passed under Clang ASan/UBSan
with its host IOKit fixture, including the gen-6 prologue and IRQ fence
packet layout. The board's `scripts/test-gta4l-gpu.py` passed. Host
sanitizer runs disabled leak detection because the sandbox blocks its
process inspection. `scripts/porting-record.py check --device` reported
14 areas checked.

A separate Clang ASan/UBSan smoke test linked the AIR compiler to the
pinned Mesa host libraries. It supplied function constant 0 as uint32 value
5 to the existing synthetic AIR 2.8 fixture `fc_spec_fs`. Both A610 chip IDs
returned 128 bytes of IR3 with matching chip reflection. The iPadOS 18
`MTLCompiler` corpus and shader execution remain pending.

**QEMU.** This userspace stream has host coverage only.

**Hardware.** The last hardware result remains the gpu8 SM-T505N kernel
self-test on 22H390. SM-T500 and userspace fill/copy readback still need
hardware evidence.

### 11.5 Mode 6 two-IB readback diagnostic on 22H390

The second mode-6 user-client self-test round in
`package/Gta4lGpuNative.cpp` now submits a fill IB and a copy IB in
the same `NativeAdrenoMethodSubmit`. It runs after the existing
three-write test and reuses the two mapped BOs. The copy IB begins 64
bytes after the fill IB, and both IBs end with `CP_WAIT_MEM_WRITES`.
The ring receives two indirect buffers and appends one completion fence.

The diagnostic uses the packet layout tested in NativeMetal's
`test_a610_cp_blit_segment_sync` with the self-test's mapped IOVAs.
It waits once, then checks the source and destination for `0x12345678`
and four surrounding guard words for `0xdeadbeef`. It logs the result,
fence and IRQ counts in `GTA4L-GPU g6 split-blit`. A submission error,
fence error or readback mismatch fails the second round. The hardware
acceptance line is `split-blit ok=1 ibs=2`, with matching source and
destination, `guards=4/4`, ring progress and no GPU fault.

This diagnostic exercises the compiled kernel submission and the A610
packets independently of loading the userspace bundle. Its device
result will cover command-stream execution. The userspace bundle and
Metal discovery remain separate milestones.

**Host.** Rebuilt the `gta4l_18_defconfig` 22H390 kernel with
`unixnu build kernel --os ipados-18.7.12-22H390` from board base
`61f00d7566ffdc1fe07464847f7f25b4d3a0b7de` and the working tree.
The 25-object NativeAdreno archive built, and the linked kernel
contains the split-blit diagnostic. The GPU host suite and a Clang
ASan/UBSan model of the new diagnostic passed, including the two IBs,
wait timeout, submit failure and guard mismatch. The `gpu9` mode-6
preflight passed 17/17 gates and its hashes matched the staged files.

| Artifact | SHA-256 |
| --- | --- |
| `out/gta4l/combined2/boot-18-gpu9.img` (85,700,608 bytes) | `32aeb1223bd32f25999106eef8a7c154a3788c775fdce8a7a4aa5f74274d5e3b` |
| Kernel used for payload staging | `9c9e7b87a3044ea0154b9f4ce158133a00aed48cb2c74c316a601efa06964154` |
| Kernel build output | `cc94624374a1d829f71ab4e6e77df7bbbd259518239c86f9ec809bd5abce642a` |
| Payload | `268979e6965f1a77be5200e97ef7ba3eb9763ef1b7b5dbb6eb57b3ca59e12972` |

The preflight report is a local artifact at
`/tmp/opencode/variants/preflight-gpu9.json`.

**QEMU.** The 22H390 storage-interface audit stopped at `bsd_init` on
the kernel build output and verified the live IOKit block and service
ABI with 4 KiB pages. This checks storage ABI continuity for the kernel
build. The A610 packet execution still requires the tablet.

**Hardware preparation.** The owner approved the `gpu9` BOOT-only write
on the SM-T505N. The existing EFS/CPEFS backup hashes matched the live
partitions before the write. The tablet's `gpu8` BOOT hash matched the
previous flash record. The `gpu9` image region and preserved tail
passed readback. The full BOOT readback matched the predicted SHA-256
`b1e0a17a71ecd0cc025fc45895957207c246f42c81ed2cf86fb6b01a2da64f19`.
RECOVERY, EFS, CPEFS, the userdata manifest and both VerifiedRoot
objects matched before and after. The staging files were removed.
The flash record is `out/gta4l/combined2/boot-18-gpu9.flash.json`.
**Hardware result `[H]`.** The tablet booted `gpu9` through the
approved TWRP reboot path. It left TWRP at 3 s, enumerated as the Apple
device at 189 s, and returned to TWRP at 216 s. The log was read back
from TWRP. G1, G2, the NativeAdreno context, hw_init, CP init, ZAP and
the secure exit repeated `gpu7`/`gpu8`. The interrupt attached
(`readback=a002`) and fired for the NOP fence (`count=1->2`,
`seen=00100000`).

| Line | Result |
| --- | --- |
| `selftest round=1` | 4/4 dwords, 18/18 steps, 3 IRQs, 2 fence sleeps |
| `split-blit` | `ok=1 ibs=2 fence=7 src=12345678 dst=12345678 guards=4/4 irqs=4->5` |
| `selftest round=2` | 4/4 dwords, 19/19 steps |
| Final state | `RBBM_STATUS` `00000001`, rptr = wptr = 99, no CP hardware fault, no CP interrupt, `RBBM_INT_0_STATUS` 0, CB0 `FSR` `00000400` (no fault) |
| `g6 done` | `ok=1 bad=0` |

The A610 fill and copy packets, emitted by NativeMetal's A610 path,
executed from two user BOs in one NativeAdrenoABI v2 submission:
- The copy read the fill's result after the fill IB's
  `CP_WAIT_MEM_WRITES`.
- The guard words on both sides of both targets were untouched.
- The single ring fence completed on the GPU interrupt.

This is the first NativeMetal-emitted command stream executed on gta4l.
Shader-based compute and rendering, the userspace bundle and Metal
discovery remain.

### 11.6 NativeAdreno moves to Adreno740 main (the ABI NativeMetal is written against)

gpu7–gpu9 ran the GPU half of `xVanTuring/Adreno610` `43848231`, which
implements NativeAdrenoABI methods 1–16 and one capability bit. NativeMetal
`7b8620c` (`rust/backend-xnu-adreno`) is written against UniXNU/Adreno740
main, which adds the following. Several are used without a capability check
(`set_priority`, scoped submits, and the GOP hand-off range).
- Methods 17–21: SetPriority, Note, SubmitManifest, GetSurfaceGen and
  SubmitManifestFlex.
- Nine capability bits.
- Scoped host-import submits.
- Per-process GPU address spaces.

The kernel side therefore moves to the catalog revisions upstream UniXNU
`484b8a6` pins, with recorded gta4l patches:

| Input | Revision | gta4l patch |
| --- | --- | --- |
| UniXNU/Adreno740 | `0bd6c5e4` | `patches/components/Adreno740/gta4l-a6xx-gen6.patch`: xVanTuring's generation-6 commit `3ef70689` rebased onto main (six ring conflicts resolved by hand). On generation 6 the ring refuses a secondary ring and preemption records; its CP table switch is the A6XX `a6xx_set_pagetable()` entry (table mode 2, `gta4l-gpu-ttbr-cp=1`). A board switch `native_adreno_smmu_coherent_walk` (default 1) selects non-cacheable table walks. |
| UniXNU/ArmSmmu4K | `caa70b01` | `patches/components/ArmSmmu4K/gta4l-s2cr-fault-claim.patch`: xVanTuring `ef9280d`. A slot whose S2CR reads back as fault type with extra bits is claimable, which matches the Qualcomm readback behaviour gpu7 logged. |
| UniXNU/AdrenoPM4 | `282606b5` | none |

The board choices for the A610 in `package/Gta4lGpuNative.cpp`:
- **Address-space switching:** table mode 1 by default. The CPU waits for the
  GPU to go idle and writes TTBR0 between clients. `gta4l-gpu-ttbr-cp=1` asks
  TrustZone for context bank 0's CP aperture and, when it is granted and
  NativeAdreno's proof switch passes, uses mode 2: the gen-6 ring emits the
  A6XX `CP_SMMU_TABLE_UPDATE` entry and the CPU no longer drains the GPU.
  Not yet run on hardware.
- **Coherence:** `native_adreno_smmu_coherent_walk = 0` and
  `native_adreno_io_coherent = 0`. SM6115's adreno_smmu has no
  `dma-coherent`, and kgsl gives the A610 no `ADRENO_IOCOHERENT`.
- **Client window:** each client gets its own 4 GiB window from
  `GpuClientVaStart` (4 GiB). The device is published with 33 input bits,
  because mainline `a6xx_catalog.c` gives the A610 `ADRENO_QUIRK_4GB_VA` and
  msm's private VM for such parts is 4 GiB at `ADRENO_VM_START`.
- **Kernel buffers:** Adreno740 main allocates 11. The first five keep
  gpu7's IOVAs. The two 4192 KiB preemption records stay unused on
  generation 6.

**xnu-11417 compatibility.** Adreno740 main uses the xnu-12377 GPU roles
(`task_get_gpu_role`, `PRIO_DARWIN_GPU_BACKGROUND`/`UTILITY`).
`package/Gta4lNativeAdrenoXnu11417.h`, force-included into the Adreno740 C++
sources, maps 22H390's RunningBoard bit (`task_is_gpu_denied`) to
`PRIO_DARWIN_GPU_DENY` or `_ALLOW`. Four optional hooks are guarded weak
imports: sheng's scheduler note, its DCVS levels, a pmap reverse lookup and
the gpupool pager-close patch. A static kernel link must resolve them, so
they get weak definitions in the glue that behave as absent. The recorded
`OriginalAcceleratorABI.h` now defines `NATIVE_ACCELERATOR_BASE`, which
main's `AGXAccelerator` derives from; `record-gta4l-gpu-bindings.py` emits
it.

**Host.** The merged Adreno740 tree passed `test_ring` (including the
gen-6 case), `test_cpinit` and `test_irq` on arm64 with ASan/UBSan. The
27-object archive built against the 22H390 compile records, and its 326
kernel imports all resolve in the 22H390 kernel. The GPU host suite passed.

**Hardware: `gpu10`** (BOOT `ac76e521…`, kernel build `09c33b9e…`, AMFI copy `588850e1…`, payload `3f38c973…`; post-write full p69 `384f5dac…`). `gta4l-gpu=6` on the Adreno740-main kernel side, preflight 17/17. BOOT was the only partition written; EFS, sec_efs and RECOVERY matched afterwards. The tablet left TWRP at 3 s and returned at 218 s `[H]`.

| Line | Result |
| --- | --- |
| `context` | status 0. ArmSmmu4K CB0 with OAS 36 and IAS 48 (the device publishes 33 input bits). Kernel buffers 0–4 at gpu7's IOVAs. |
| `me-init`, `mem-write`, `secure-exit` | fence 1 seen, scratch `a6100c0d`, secure exit complete |
| `irq` | attached, `count=1->2` |
| `selftest round=1` / `split-blit` / `round=2` | 4/4 dwords and 18/18 steps; `ok=1 ibs=2 fence=7 src=dst=12345678 guards=4/4` with the client BOs at `GpuClientVaStart + 0x4000`/`+0x5000`, above 4 GiB; 4/4 dwords and 19/19 steps |
| Final | `RBBM_STATUS` `00000001`, rptr = wptr = 99, no CP or SMMU fault; `g6 done ok=1 bad=0` |

The A610 executes from a per-client address space above 4 GiB through
table mode 1 (the CPU writes TTBR0), with non-cacheable table walks. This is
the configuration Adreno740 main gives NativeMetal.

### 11.7 NativeMetal on 22H390: the bundle builds; Metal discovery reaches the accelerator

**Bundle.** `scripts/build-gta4l-native-metal.py` builds `NativeAdrenoMetal.bundle` for `arm64-apple-ios18.0` on the build Mac (Xcode iPhoneOS 27.1 SDK, Rust 1.100.1 `aarch64-apple-ios`, pinned GNU bison 3.8.2). It follows upstream `build-native-metal-plugin.py` without the arm64e PAC steps, which the 22H390 userland and the SM6115 cores don't use. Inputs:
- NativeMetal `7b8620cb` with `patches/components/NativeMetal/gta4l-a610-gen6.patch`. The patch now also lets a `NativeAdrenoMetal.clients` file beside the bundle limit which processes get the device.
- Mesa `85fda3b` with the seven compiler patches in `patches/components/mesa`, built compiler-only.

The first complete build is 15.7 MB, ad-hoc signed with 4 KiB pages (CDHash `0513876e…` for the allowlist build). It links only libobjc, libz, libc++, libSystem, Foundation, Metal, IOSurface, IOKit, QuartzCore and CoreFoundation. All 569 strong imports exist in the 22H390 dyld cache, checked against every export trie (2,878,783 names in 3,793 images). The only missing names are two weak references to the iOS 27 `MTLFunctionReflection` class.

**Addon.** `scripts/build-gta4l-gpu-addon.py` packs the bundle, `NativeAdrenoMetal.publish` and `NativeAdrenoMetal.clients` under `addons/` (NGPUADD2, 3.4 MB). It appends the bundle CDHash to the pinned 22H390 trust bundle. Boot arguments: `gta4l-gpu=6 gta4l-gpu-metal=1 gpu-addon=1 no-lc=1`.

**Kernel.** With `gta4l-gpu-metal=1`, rung 6 registers the staged `AGXAccelerator` after the self test passes, as sheng's `publishMetal` does on iOS:
1. Load IOGPUFamily.
2. Check the parent class is the 136-byte `IOAcceleratorES`.
3. Run the class's initializer inside `preModLoad`/`postModLoad`.
4. Set `MetalPluginName`/`MetalPluginClassName`, grant opens through the sandbox, and attach under the NativeAdreno service.

A monitor thread logs the NativeAdreno Metal diagnostic tables every 15 s.

**Hardware `[H]`.**
- **`gpu11`** (BOOT `d370444c…`, AMFI kernel `25c2ffbd…`, payload `71824d29…`; clients: `iconservicesagent`). The self test's first user IB failed. The CP fetched the whole IB at `0x1_00004000`, then raised an opcode error (`CP_INT_STATUS` bit 0). There was an interrupt storm of about 103k, the fence-5 hang was logged five times by NativeAdreno's hangcheck, and there was no SMMU fault. Metal was not registered because the self test failed.
- **`gpu11` booted again unchanged (`gpu11r`).** Self test 18/18 and 19/19, split-blit ok. Then `metal stage=5 status=0x0`. backboardd read `MetalPluginName` twice and opened the accelerator. No plugin progress markers appeared: backboardd is not on the allowlist, and `iconservicesagent` had not started before the 150 s automatic return.

The gpu11 failure is intermittent: the same image passed on the next boot, and gpu10 passed. Open question: a race in which the GPU reads stale bytes for a CPU-written, write-combined client BO. It stays on the list for the extended self test.

**Hardware: `gpu12`** (BOOT `a5baaf8e…`, post-write full p69 `acf6e209…`; `gta4l-gpu-selftest-rounds=12`, 600 s window; clients: `iconservicesagent`). This build also cleans write-combined BOs at allocation (`native_adreno_wc_clean_on_alloc=1`). The tablet left TWRP at 2 s, enumerated at 190 s and returned at 670 s `[H]`:
- **Self test:** 12/12 rounds passed (`failed=0`), with 11 split-blits ok and final rptr = wptr = 479, no fault. The gpu11 stale-IB failure did not recur, which fits a zero-fill write-back as its cause.
- **Metal:** `metal stage=5`. Addon `files=11 same=11 failed=0`. The `/System/Library/Extensions` mount reached stage 5 with status 0: mounted, and the bundle's `Info.plist` visible.
- **Discovery:** backboardd, SpringBoard and RecentsAvocado read `MetalPluginName`. iconservicesagent did not query Metal within 670 s, so no process received the device.

### 11.8 A610 command coverage in NativeMetal (host-verified)

`patches/components/NativeMetal/gta4l-a610-gen6.patch` now covers the following on A610 (chip `0x06010000`/`0x06010001`). Each item has a PM4 test in `pm4_a740_test.cpp`; the suite passes under ASan/UBSan with live asserts.

| Command | A610 path |
| --- | --- |
| `BLIT_FILL_BUFFER`, `BLIT_COPY_BUFFER` | CP `MEM_WRITE`/`MEM_TO_MEM`, write drains at segment boundaries (gpu9: hardware) |
| `BIND_COMPUTE_PIPELINE`, `SET_COMPUTE_BINDLESS`, `DISPATCH_COMPUTE` | A6XX compute state with the gen-6 instruction-cache preload (host only) |
| `BLIT_CLEAR_TEXTURE` | `IbWriter::emit_a610_a2d_clear`: the G3b hardware sequence (CCU clean and invalidate, `RM6_BLIT2DSCALE`, A610 magic and sysmem `RB_CCU_CNTL`, A6XX A2D registers, `CP_BLIT`, colour CCU flush). The `*_TS` events write to a dummy word in the kernel scratch page every address space maps. Linear layouts. |
| `BLIT_COPY_BUFFER_TO_TEXTURE`, `_TEXTURE_TO_BUFFER` | `emit_a610_a2d_copy`: A6XX source texture registers (`0xb4c0`–`0xb4c4`) and source window. Unaligned bases go into the window or destination x, as Mesa `fd6_blitter` does. Linear, 64-byte pitches. |
| `BLIT_COPY_TEXTURE` | the same copy; linear to linear, same format, no rotation |
| `BEGIN_PASS`…`END_PASS` without draws | lowered to one 2D clear per CLEAR colour attachment, with clear colours packed by `pack_a2d_clear_color`. State commands are accepted only inside such a pass. Draws, resolves, MSAA and stored depth/stencil clears are refused. |

Remaining for rendering (R2): an A610 sysmem 3D emitter for `BIND_RENDER_PIPELINE`, vertex input, viewport/scissor, blend, depth and the draws. It follows Turnip's `CHIP == A6XX` program, VPC, MRT and VFD paths with the A6XX register variants from the same pinned Mesa headers; `NmRenderPipelinePayload` already carries the VS/FS binaries and their linkage. Tiled and UBWC 1.0 layouts and GMEM rendering come after that.

**Hardware: `gpu13`** (BOOT `b96e33d3…`; bundle `d960b4df…` with the A610 2D work; clients: `RecentsAvocado`). The tablet returned to TWRP at 665 s `[H]`.
- **Self test:** 4/4 rounds. The addon wrote 4 changed files (7 unchanged), and the mount reached stage 5 with status 0.
- **Discovery:** cameracaptured, backboardd, SpringBoard and RecentsAvocado read `MetalPluginName`.
- **First real open:** RecentsAvocado ran the NativeMetal frontend, passed the allowlist and opened the NativeAdreno device. The driver counted the open and the grant (`o5 g1`).
- **Refused by the sandbox:** the open was then refused: `Sandbox: RecentsAvocado(285) deny(1) iokit-open-user-client AGXDeviceUserClient … failed MACF`. This version of `zzw-native-adreno-sandbox-grant.patch` matches process names exactly, and `"*"` is no wildcard in it. The accelerator now names its grant processes explicitly.

**Hardware: `gpu14`** (BOOT `4a13f152…`; explicit `NativeSandboxGrantProcess` list). The tablet returned to TWRP at 664 s `[H]`.
- **Self test:** 4/4 rounds.
- **RecentsAvocado:** opened the device and kept the connection (`o1 c0`). Its NativeMetal frontend made 5 tunnel calls and 1 selector probe (`tun5 pr1`); the last was SetPriority (selector 17). No BO was allocated, because the extension rendered nothing during the boot.
- **Result:** NativeMetal's iPadOS 18 frontend initializes in a real 22H390 process and speaks NativeAdrenoABI v2 to the A610 kernel driver.

Next: the A610 draw path (R2), so that rendering clients (backboardd, PosterBoard, SpringBoard) can be granted the device.

### 11.9 A610 sysmem draw path in NativeMetal (host-verified, behind `NATIVE_METAL_A610_3D`)

The A740 sysmem 3D emitter (`sysmem_3d.cpp`) now also emits A6XX state. The A610 path is off unless the process has `NATIVE_METAL_A610_3D=1`. On iOS the frontend sets it when a sibling `NativeAdrenoMetal.a610-3d` file sits beside the bundle (`build-gta4l-gpu-addon.py --a610-3d`). With the gate off, a pass with draws is still refused on A610, as before. With it on, such a pass takes the general sysmem path instead of the 2D-clear lowering, and the batch stays in one segment.

| Area | A6XX change (reference: Mesa Turnip `CHIP == A6XX`, pinned `a6xx.xml`) |
| --- | --- |
| Register variants | Builders are chosen at run time: `NMV` picks the A6XX or A7XX variant of each register; `A7O` drops A7XX-only registers on A6XX (render/clear-target, CCU cache, buffer, VGS, stereo, LRZ CNTL2, PS CNTL_1, output constants). `emit_reg32` and `emit_context_reg_bunch` skip those. On A6XX, `emit_context_reg_bunch` emits one PKT4 per register, as Turnip does. A6XX arrays the A7XX builders name individually (viewport, scissors, z clamp, `RB_MRT[i].BUF_INFO`) are packed by hand. |
| Segment init | `ensure_a610_3d_static_init`: CCU flush and invalidate, `CACHE_INVALIDATE`, `SP_UPDATE_CNTL` (bindless `0x1f`), WFI, A610 magic, `tu6_init_static_regs<A6XX>` for a non-a702 part, the G3b sysmem `RB_CCU_CNTL` and all draw-state groups disabled. Border-colour bases are not programmed. |
| Cache events | A7XX `CP_EVENT_WRITE7` cache events map to their A6XX forms in one place (`IbWriter::emit_a6xx_event7`): CCU clean or flush becomes `PC_CCU_FLUSH_*_TS`, `CACHE_CLEAN`/`CACHE_FLUSH7` becomes `CACHE_FLUSH_TS`, and `CACHE_INVALIDATE7` becomes `CACHE_INVALIDATE`. Timestamps go to the dummy scratch word. LRZ, resolve-group and fence events are dropped. Multi-word forms are refused. Each pass ends with colour and depth CCU flushes. |
| Shaders | `CP_LOAD_STATE6_GEOM/FRAG` instruction-cache preload of `min(instrlen, 64)` units (`tu6_emit_xs_constants<A6XX>`). PS is always `THREAD64`, because a6xx_gen1_low has no double thread size. FS texture prefetch is refused, because `has_fs_tex_prefetch = False` and IR3 emits none for A610. The A6XX `SP_PS_INITIAL_TEX_LOAD` command layout is packed if one ever appears. |
| Bindless | Five sets, each written to both `SP_GFX_BINDLESS_BASE` (`0xab10`) and `HLSQ_BINDLESS_BASE` (`0xbb20`). The compute path now also writes both copies, `0xa9e8` and `0xb9c0`. |
| LRZ | Off on A610: `GRAS_LRZ_CNTL`/`RB_LRZ_CNTL` stay 0, and the LRZ begin and clear steps are skipped. |
| Barriers, present | In a batch with 3D work, a `BARRIER` outside a pass and `PRESENT_SCANOUT` emit `IbWriter::emit_a610_full_barrier`: colour/depth CCU flush, `CACHE_FLUSH_TS`, WFI, then CCU and UCHE invalidates. |
| Layouts | On an A6XX device the frontend calls `nm_a740_set_ubwc4_disabled(1)`, so every UBWC 4.0 layout query fails and textures fall back to TILE6_3 or linear. An A610 pass with a UBWC, MSAA or resolve attachment is refused. |

`test_a610_sysmem_draw` builds a linear BGRA8 pass with a CLEAR load action. It binds a pipeline, sets viewport/scissor, vertex buffers, VS/FS constants, bindless set 0, a VS UBO and the blend colour, then runs a non-indexed and a u16 indexed draw. It checks the following:
- the gate refuses the pass when it is off;
- the stream has no A7XX-only register, packet or event;
- both shader preloads are present (`ST6_SHADER`, `SS6_INDIRECT`);
- `RB_CCU_CNTL = 0x01000001`, `SP_PS_CNTL_0` is THREAD64, and there are two `CP_DRAW_INDX_OFFSET`;
- a `BARRIER` and a `PRESENT_SCANOUT` after the pass each add a `CACHE_INVALIDATE`.

A separate host check walked the same stream against every register offset, PM4 opcode and `vgt_event_type` value that Mesa's `a6xx.xml`/`adreno_pm4.xml` mark valid for A6XX. It found 393 register writes and 0 problems. The full `pm4_a740_test` suite (A740/A750 unchanged) passes under ASan/UBSan.

Diagnostics: the frontend forwards its error lines (`nm_v2_oslog_err`) to the kernel log through NativeAdreno's text stream (open types `0x41477fff` and `0x414770cc`). The first line goes at once, later ones at most every 16 s. The render server's line becomes `metal report2`, and other processes' lines become their `metal client` row.

Not yet on A610: MSAA, depth/stencil LRZ, tiled/UBWC attachments, GMEM, indirect draws, the A6XX texture-descriptor differences and the border-colour buffer.

**Hardware: `gpu15`** (BOOT `139694d1…`; bundle `4c3eb3d7…` with the 11.9 draw path; addon with `NativeAdrenoMetal.a610-3d`; clients: `backboardd`, `RecentsAvocado`). The tablet left TWRP at 3 s and returned at 667 s `[H]`.
- **Self test:** 4/4 rounds. The addon wrote 5 changed files (7 unchanged), and the mount reached stage 5 with status 0.
- **backboardd:** the render server opened the device and kept the connection (`o1 c0`). Its frontend made 73 tunnel calls by t=8 and 88 by t=15. RecentsAvocado then opened too, and the tunnel calls rose steadily to 211 by t=37.
- **Faults:** none. No VM or SMMU fault, no submission rejection, no panic.
- **Gap:** the monitor line did not show whether these calls submitted GPU work. gpu16 adds a `metal gpu` line (submissions, IBs, VM faults, rejections, ring fences, CP rptr/wptr, RBBM and SMMU state) and the frontend's error lines.

**Hardware: `gpu16`** (BOOT `ca0b4f6f…`; bundle `a1de0a9b…`). The tablet returned to TWRP at 87 s and never enumerated over USB `[H]`. The log stops right after the first metal monitor tick (51.5 s), where the new `metal gpu` line read CP and SMMU registers from the monitor thread. The cause was found in gpu26: the session kept a pointer to a stack-local I/O struct, so register access after bring-up used a reused stack slot. The line reported only NativeAdreno's counters from gpu17 on.

**Hardware: `gpu17`** (BOOT `bf1ef418…`; bundle `a1de0a9b…`, the gpu16 bundle; monitor reads counters only). The tablet left TWRP at 3 s, enumerated at 193 s and returned at 666 s `[H]`.
- **Self test:** 4/4 rounds. `metal gpu t=0 sub7 ibs10 max2 vmf0/0 rej0 r0=11/11`: the self test's submissions, all retired.
- **backboardd builds real frames:** its NativeMetal frontend recorded and emitted command buffers with draws, and the kernel log got its error lines through the text stream (`metal report2`).
  - `driver error -5: MTLBinaryArchive is unsupported` (harmless; CoreAnimation falls back to compiling).
  - `submit #1 rc=-4 draws=66`, then `#5 draws=14` and `#6`–`#9 draws=9` every few seconds.
  - Every batch stopped in the A610 PM4 emitter before any GPU submission (`sub` stayed at 7, no faults). `rc=-4` is the frontend's `NM_V2_ERR_EMIT`, its code for any emitter failure. The line was cut before the emitter's detail.
- **Next:** every error return in the emitter now records its file:line (`NM_EMIT_FAIL`). The detail starts with that site, and the kernel line carries `rcN` plus the bracketed detail (gpu18).

**Hardware: `gpu18`** (BOOT `b93b1fd3…`; bundle `88f0c322…` addon, `NM_EMIT_FAIL` sites). The tablet left TWRP at 2 s, enumerated at 194 s and returned at 669 s `[H]`.
- **Self test:** 4/4 rounds, no faults.
- **Report:** `metal report2 rc-4 at=ib_writer.cpp:506 ci=0 op=1 tag=begin_pass rp=1200x2000`, on backboardd's line, at 292 s, just as RecentsAvocado opened the device. Earlier, backboardd logged only the binary-archive line.
- **Reading:** `ib_writer.cpp:506` is the unmapped-event branch of `emit_a6xx_event7`. `rc-4` is the frontend's generic `NM_V2_ERR_EMIT`, not the emitter's `BOUNDS_OVERFLOW`, so this site was the real failure (gpu19 named the event). The 63-character kernel line stopped before the event and the attachment fields.
- **Host:** the TILE6_3 layout and its validation agree for every colour and depth format at 1200x2000, 2000x1200 and smaller sizes, at 1x/2x/4x. A 1200x2000 pass lowers on the A610 path for eight linear colour formats, with every load action, with and without a TILE6_3 D32F depth attachment (new cases in `test_a610_sysmem_draw`).
- **Next (gpu19):** the record now keeps the last failure, so a handled probe failure cannot hide the real one. `ubwc_a740.cpp` and `gmem_a740.cpp` returns also record their site, and the event number an A6XX translation lacks is kept apart (`eN`). The detail starts `at=file:line [eN] cN=format/layout/load/store/stride dsN=format/layout/load`, so the kernel line names the site and the attachment.

**Hardware: `gpu19`** (BOOT `d6f93749…`; bundle `c16acc8f…`, last-failure sites). The tablet left TWRP at 2 s, enumerated at 190 s and returned at 665 s `[H]`.
- **Self test:** 4/4 rounds, no faults.
- **Report:** `metal report2 rc-4 at=ib_writer.cpp:507 e26 c1=80/0/2/1/4864 ds0=0/0/0`, then the same with load action 1. The pass has one BGRA8 linear colour target (stride 4864 = 1216 × 4), clear or load, store, no depth. Event 26 is A7XX `CCU_RESOLVE_CLEAN`, the blit-cache clean that the shared barrier code emits after a 2D blit. It had no A6XX form.
- **Fix:** `CCU_RESOLVE_CLEAN` becomes `PC_CCU_RESOLVE_TS` with a timestamp write (Mesa `FD_CCU_CLEAN_BLIT_CACHE` on A6XX). `DEBUG_LABEL` emits nothing. Every event the shared code sends now has an A6XX form, emits nothing, or is GMEM- or query-only (`CCU_RESOLVE`, `ZPASS_DONE`, `VSC_BINNING_*`; still refused). `test_a610_event_translation` checks the mapping (gpu20).

**Hardware: `gpu20`** (BOOT `6f548f96…`; bundle `b651a279…`). The tablet left TWRP at 2 s, enumerated at 193 s and returned at 664 s `[H]`.
- **Self test:** 4/4 rounds, no faults.
- **Report:** `rc-4 at=ib_writer.cpp:510 e30 c1=80/0/2/1/4864` (then load action 1). Event 30 is A7XX `CCU_RESOLVE`, the GMEM resolve. The frontend planned the pass for GMEM, and the A740 GMEM path ran on A610.
- **Fix:** a pass planned for GMEM renders as sysmem on A610 until the A6XX binning and resolve path exists. The 1200x2000 cases in `test_a610_sysmem_draw` now also run with `NM_RENDER_MODE_GMEM`. Without the fix they fail at the same site as the hardware (gpu21).

**Hardware: `gpu21`** (BOOT `15fe836e…`; bundle `c11c0cb4…`, GMEM passes rendered as sysmem). The tablet left TWRP at 2 s, enumerated at 194 s, and was back in TWRP at 312 s instead of about 665 s `[H]`.
- The persistent log stops at 283.7 s with no panic or GPU line after the 231 s monitor tick. That is when earlier runs emitted the first render pass, so the batch now passed the emitter and the tablet reset soon after. The last buffered seconds were lost.

**Hardware: `gpu22`** (BOOT `61bdd326…`; same bundle). NativeAdreno now calls a board hook before a client submission's ring words reach the CP, while `native_adreno_submit_note_budget` lasts. gta4l sets 16 after the self test and writes one flushed line per call (Adreno740 patch). Back in TWRP at 324 s `[H]`.
- `metal submit n=12 r0 ibs1 ib0=100c00000/47528` at 289.31 s: the first client submission, one 47,528-byte IB. Its head words read back as zero, since the CPU view of that BO was not readable. The log ends at 290.4 s, about 1 s later, and the tablet reset.
- **Reading:** the first A610 3D batch, or what the GPU does with it, resets the tablet within a second. Presentation is not involved: gta4l links only the refusing `native_gop_handoff_call` stub. NativeAdreno's `recover()` does not run, because gta4l sets no restart hook. SMMU context faults continue rather than stall.
- **Next (gpu23):** a watcher polls memory-only state every 10 ms for 3 s after each noted submission: the fence, the GPU interrupt count and status bits, stall stages, the recover trace and VM faults. Each change is a flushed line.

**Hardware: `gpu23`** (BOOT `7f5c7ab3…`; watcher). Back in TWRP at 322 s `[H]`. `submit n=12` at 286.30 s, then `watch +9ms n=12 done=11 irq=9/100000 kick=0 drain=0 vmf=0/0` and no further change before the reset. No new GPU interrupt, no stall stage, no VM fault.

**Hardware: `gpu24`** (BOOT `2edf35ab…`; `gta4l-gpu-xo=1`, a new diagnostic that runs gfx3d from the 19.2 MHz XO: `g2 gfx3d xo spins=1`, `gfx3d-cfg=00000000`). Same reset, with the log ending 33 ms after `submit n=12`. A 17× lower clock changes nothing, so GPU load on the unvoted CX rail is not the cause.

**Hardware: `gpu25`** (BOOT `4257a7cb…`). gta4l now installs NativeAdreno's DRAM reader (`ml_phys_read_word`; a client BO's pages, physical alias included, are write-combined). Before, `headWords` had no way to read a client BO and returned zeros. The tablet did not reset and returned through R1 at 636 s `[H]`.
- `submit n=12 … 70460004 0000001d 00302e00 00000000`: the IB in DRAM is the emitter's, starting with `CP_EVENT_WRITE PC_CCU_FLUSH_COLOR_TS` to the scratch page.
- `[gpu submit rejected] stage=6 status=0xe00002ca` for that same submission: `NativeAdrenoRing::readRptr` read `CP_RB_RPTR` out of range and poisoned the ring before any ring word was written. Every later submission got `kIOReturnNotReady` (`rej16`, frontend `rc=-2`).
- **Reading:** about 240 s after the self test, the GPU's registers no longer answer. gpu16's monitor read at 51 s hung the bus for the same reason. In gpu22–gpu24 the RPTR read passed by chance, then the WPTR write and the CP's fetch went to an ungated GPU and the tablet reset. In gpu25 the garbage RPTR stopped the submission first. Neither GDSC is under HW control, so something outside the GPU removes its power or clocks while it idles. Candidates are the RPM sleep set (nothing votes XO or CX for the APPS master once every CPU power-collapses, which the Wi-Fi stack does vote) and the gcc branches.
- **Next (gpu26):** the monitor and each submit note log the gpucc/gcc state: CX and GX GDSC, PLL1, the gfx3d/AHB/CXO branches, and gcc's GPU AHB, MEMNOC and BIMC branches. These are read from the clock controllers, never from the GPU.

**Hardware: `gpu26`** (BOOT `3e303a1e…`). Never enumerated, back in TWRP at 131 s `[H]`. The first `metal power` line read `cx=0000dead … gcc=fffffff5/fffffff4/00000000`: the gpucc pointer was null and the gcc one pointed at garbage. The log ends at 99 s.
- **Root cause (gpu16 to gpu26):** `gta4l_gpu_native_start` kept the caller's `gta4l_gpu_native_io *`, a local of `gb_native` in `Gta4lGpuBringup.c`. Once bring-up returned, its frame was reused. From then on every GPU register access (NativeAdreno's `naRead`/`naWrite` hooks, the GPU interrupt handler, the monitor) took its window address from a reused stack slot. The self test passed only because it ran inside that frame. This one bug explains gpu16's bus hang at 51 s, the resets at the first client submission in gpu21–gpu24 (the WPTR write went to a random address), gpu25's out-of-range `CP_RB_RPTR`, and gpu26's garbage clock reads. The GPU was never losing power: the RPM sleep-set and gated-clock readings above (gpu16, gpu25) were wrong. The session now keeps its own copy of the struct (gpu27).

**Hardware: `gpu27`** (BOOT `a54a0499…`; the I/O copy; bundle `f54e1d3e…`, full path). No reset: the tablet ran to the R1 return at 663 s `[H]`. `metal power` reads `cx=80001fe0 gx=f8282000 pll1=c0000007` and running branches, both at the 51 s tick and at the submission.
- backboardd's first command buffer (`n=12`, 47,528 bytes) ran on the GPU and hung. `watch +40ms irq=10/900000 last=800000`: RBBM `HANG_DETECT`. NativeAdreno's hang check repeated every 0.5 s, and with no restart hook it cannot recover. The frontend then reported `nm_v2_wait_fence failed` (-10).
- Hang state: `RBBM_STATUS=f70525` (HLSQ, VSC, SP, UCHE, VPC, LRZ, CCU and TSE busy), `CP_IB1_BASE=0x100c00000`, `CP_IB1_REM_SIZE=0x2b6a` of 0x2e6a (about 768 dwords fetched), RPTR/WPTR `0xb9/0xc0`, `CP_PROTECT_STATUS=0`, `CP_HW_FAULT=0`, no VM fault.

**Hardware: `gpu28`** (BOOT `de690c47…`; bisection `--a610-3d 2`: everything but the draw packets). Every submission retired within milliseconds (`n=12` to `n=23`; `done=N` 1–48 ms after each), no hang `[H]`. The static init, the pass setup, the clears and the barriers are right on hardware. The draws hang.
- **Fix:** the sysmem pass programmed `GRAS_SC_BIN_CNTL`/`RB_CNTL` with `LRZ_FEEDBACK_EARLY_Z_OR_EARLY_Z_LATE_Z` (`0x03c00000`). LRZ feedback exists only where Mesa sets `has_lrz_feedback` (A6XX gen3+, A7XX), and no LRZ buffer is programmed. This matches the busy LRZ/VSC in gpu27. Adreno 610 now takes Turnip's `tu6_sysmem_render_begin` form: `FORCE_LRZ_WRITE_DIS`, `LRZ_FEEDBACK_NONE` (`0x00e00000`), checked in `test_a610_sysmem_draw` (gpu29).

**Hardware: `gpu29`** (BOOT `910ee3c9…`; bundle `05770e49…`, no LRZ feedback). The same hang, at the same CP position (`CP_IB1_REM_SIZE=0x2b6a`), with the same busy units `[H]`. The LRZ change stays: it is Turnip's value for gen1.

**Hardware: `gpu30`** (BOOT `bcd9e301…`). NativeAdreno now passes the first noted submission's first 2048 IB words, read from DRAM, to a board hook. gta4l logs them, eight a line (256 lines), and they decode on the host.
- Up to the first draw, the device stream is the A610 sysmem path: the same events, the 2D clear, `CP_SET_MARKER RM6_BYPASS`, `CP_SET_VISIBILITY_OVERRIDE 1`, the bin control, the MRT/depth/viewport state, VFD fetch, then `CP_DRAW_INDX_OFFSET` (16-bit indexed list).
- What differs from the host test: the shader and VPC state is not inline. It arrives in `CP_SET_DRAW_STATE 007100cf 1fff70000`, the PSO's immutable draw-state group. The frontend bakes it at pipeline creation with `nm_pm4_a740_compile_pso_draw_state`, which takes no chip and emits A7XX register forms. So every A610 draw executed A7XX shader state.
- **Fix:** the frontend no longer bakes that group on an Adreno 6xx, and the emitter ignores one passed to an A610 pipeline bind. The pipeline state is emitted inline, the path `test_a610_sysmem_draw` covers. A new case binds a pipeline that names a group and checks that both preloads are inline and no `CP_SET_DRAW_STATE` points at the group; without the emitter guard it fails (gpu31).

**Hardware: `gpu31`** (BOOT `7c4bfca6…`; bundle `8ffd741e…`, pipeline state inline on A610). **backboardd's 3D command buffers execute and complete on the A610** `[H]`. Ten submissions (`n=12` to `n=21`, IBs of 13–88 KB) retired 26–86 ms after submission, with no hang, VM fault or frontend error, and the tablet ran to the R1 return at 667 s. After the boot burst, backboardd submits about once a minute (likely the status-bar clock on a static screen).

**Hardware: `gpu32`** (BOOT `4325802…`; screen thumbnails). The monitor now logs a 24×40 sample of the GOP framebuffer the panel scans out (one pixel per 50×50 block, Device-nGnRE reads). The host rebuilds it as a PNG.
- t=12 (232 s, before backboardd's first GPU frame): black with the white boot logo in the centre.
- t=20, 30, 38 (352–622 s): every sample `ff000000`, opaque black. backboardd took the display over, and what reaches the panel is black.
- **Reading:** the legacy framebuffer's CPU copy cleans and invalidates the source mapping before reading, so stale CPU lines are not the cause. `ff000000` is Core Animation's clear colour, the value the pass's 2D-engine clear writes. The clears land, the draws add nothing visible. backboardd composites every layer as a textured quad, so texture sampling (A6XX descriptors, bindless sets, border colour) is the first suspect.
- **Next (gpu33):** NativeAdreno's dump hook also passes a reader of the submission's address space. gta4l follows the first two draws' references (VS/PS programs, bindless sets and the textures their descriptors name, vertex data, MRT0) and logs them for decoding on the host with Mesa's `ir3-disasm` and `fd6_layout`, now built in `.cache/gpu-native/mesa-host`.

**Hardware: `gpu33`** (BOOT `3654f34b…`; reference dump). backboardd's first submission (`n=12`) logged its first two draws' references, decoded on the host `[H]`:
- **Programs:** both VS and PS disassemble cleanly with `ir3-disasm` (A6XX encoding): a preamble with `shps`/`ldc.k` and, in the PS, a bindless `saml.base1` texture fetch. The PS output register (`SP_PS_OUTPUT_REG` `0xa98e` = `0x104`) matches the shader. (Earlier, `0xa996` was misread as the output; it is `SP_PS_MRT`.)
- **Texture descriptor:** a valid A6XX 2D descriptor, 1200×2000 linear 8888, base `0x100000000`. That base is the first draw's own MRT0, so the second draw samples what the first one rendered.
- **Draw 1:** zero vertex colours, so a black first pass is expected.

**Hardware: `gpu34`** (BOOT `b6824ee3…`; render-target readback). After `n=12` retired, MRT0 read back from DRAM is `ff000000` at every sample. That is consistent with draw 1 above, so it does not yet separate missing content from dropped draws.
- **Next (gpu35):** for backboardd's first four submissions, every draw's MRT0 and every 2D texture its bindless sets name are queued (up to 16 per submission). Each is read back as a 24×40 thumbnail once its fence retires. Textures with content but black targets point at the draws or sampling; black textures point at the surface import.

**Hardware: `gpu35`** (BOOT `c5517842…`; surface readback). The tablet ran to the R1 return at 666 s with no GPU hang. The first log pull was short (9.2 of 16 MiB) and a second pull succeeded. Findings `[H]`:
- **Textures carry real content.** A texture `n=12` samples reads back as an app icon (orange gradient on white). A 256×1 texture is a colour ramp. The CPU-drawn layer contents reach the GPU's address space intact, so the surface import is not the fault.
- **Render targets.** `n=15` (14 draws): MRT0 (1200×2000 at `0x101000000`) is `ff000000` everywhere. Two offscreen targets (208×64, 281×135) are all `00000000`.
- **`n=12`'s first two draws are correct.** Draw 1's vertex colour is half-float (0, 0, 0, 1), so its full-screen pass writes opaque black, which matches the readback. Draw 2 is a multi-tap blur (`bary.f` then `saml.base1`, offsets from UBO constants) that samples draw 1's target.
- **State checked against `a6xx.xml`:**
  - `RB_MRT[0].CONTROL` = `0x7e0` (all components, ROP copy).
  - `SP_PS_OUTPUT_REG` = `0x104` (half `r1`).
  - `SP_GFX_BINDLESS_BASE[1]`/`HLSQ_BINDLESS_BASE[1]` set, with `SP_UPDATE_CNTL` (`0xbb08`) refreshing set 1.
  - Texture and sampler descriptors use the A6XX layout.
  - UBOs are loaded directly per stage.
- **Log loss:** the readback burst (14 surfaces × 41 lines, unpaced) overran the log ring between 286.083 and 286.108 s, which dropped most of the `n=12`–`n=14` surfaces.
- **Next (gpu36):** dump all of `n=15`'s IB, plus every program and descriptor set it names. Flush the log every 64 lines and after each surface, so each draw's target and textures can be matched on the host.

**Hardware: `gpu36`** (BOOT `f864e52b…`; paced dumps, full `n=15` IB, brightest-pixel screen view). The tablet ran to the R1 return at 667 s with no GPU hang. Every surface of `n=12`–`n=15` came through. **GPU-composited UI reaches the panel** `[H]`:
- **Screen:**
  - The brightest pixel of each 50×50 block shows a white bar centred at the bottom at t=20 and t=30 (352 s and 502 s). It is probably the home indicator.
  - At t=38 (622 s) the screen shows a light-grey panel over the bottom fifth (likely the keyboard) and grey cards with a drop shadow at the top left.
  - The background is black. One-pixel samples miss all of this, which is why gpu32–35 read the screen as uniformly black.
- **Offscreen targets:** dark-grey rectangles (dark-mode material: the black backdrop, blurred and tinted). The textures they sample are intact: the Files icon, glyph atlases and a dither-noise tile.
- **`n=15`'s 21 draws, decoded per draw:**
  - three full-screen black quads;
  - a gradient from a 256×1 `FMT6_16_16_16_16_FLOAT` ramp with a 32×32 noise tile;
  - text from `FMT6_A8_UNORM` atlases into 208×64 and 279×135 targets;
  - those targets composited onto MRT0 with premultiplied blending (`ONE`, `ONE_MINUS_SRC_ALPHA`).
- **Next (gpu37):** a 240×400 RGB screenshot (every fifth pixel and row) at t=20 and t=38.

**Hardware: `gpu37`** (BOOT `692ebdf4…`; 240×400 screenshots). The tablet ran to the R1 return at 665 s with no GPU hang. The panel at t=20 and t=38 (352 s, 622 s) shows black with the white home indicator centred at the bottom and a small grey mark at the top right. It shows no clock, status-bar text, icons or wallpaper `[H]`.
- **Reading:** only untextured layers reach the screen: solid fills, plus materials that tint a blurred black backdrop. Every textured layer is missing.
- **The textured shaders load their constants in the preamble** through `isam` from an `FMT6_16_UINT` buffer descriptor (slot `t#2`/`t#3`). That includes the vertex shader's transform. Zeros there collapse the quad. The flat shaders load theirs with `ldc.k` from UBOs.
- **Checked against Mesa:**
  - Turnip allows cat5 in preambles on gen 6 (`has_preamble`; early preamble is off: `SP_xS_CNTL_0.EARLYPREAMBLE` = 0).
  - The buffer and A8 descriptors match `fdl6_buffer_view_init` and `fd6_format_table` (`FMT6_A8_UNORM`, identity swizzle).
- **Suspect: CPU-cache coherency.** The A610 is not IO-coherent. NativeAdreno's scoped maintenance cleans an imported BO before a submission only when the submission's manifest names it, and only when its CPU tag moved since the last clean. Content the GPU reads through a stale line is zero in DRAM, while the earlier readbacks read through the BO's kernel mapping and saw the CPU's copy.
- **Next (gpu38):** each readback sample through both views (`native_adreno_peek_dram`: DRAM via `sampleWord`), with the count of samples that differ.

**Hardware: `gpu38`** (BOOT `457cabc1…`; DRAM view of every readback). The tablet ran to the R1 return at 665 s with no GPU hang. Every sample of every surface in `n=12`–`n=15` reads the same through the BO's kernel mapping and from DRAM (`differ=0/960` throughout), and the DRAM thumbnails still show the Files icon `[H]`. The app content is in DRAM where the GPU reads it, so **cache coherency is not the fault**.

**Cause: storage-buffer descriptors in the A740 format.** NativeMetal's chip-aware packer, `nm_a740_pack_buffer_descriptor_for_chip`, gives an Adreno 6xx a `FMT6_32_UINT` buffer (4-byte elements, `storage_16bit=false`), which is what the A610-compiled shaders index. The compute path uses it. Two paths call the A740 packer instead (`FMT6_16_UINT`, 2-byte elements): the graphics bindless buffer slots and the argument-buffer storage buffers. Each preamble `isam` that loads element *i* therefore returns 16 bits from byte 2*i* rather than the 32-bit word at 4*i*. The vertex transforms the textured shaders load this way are garbage, and those layers never reach the screen. The flat shaders take their constants from UBOs and draw correctly. **Fix:** both paths use the chip-aware packer. On an Adreno 6xx, an argument-buffer storage buffer needs a 4-byte-aligned VA (as before, an unaligned one gets a null descriptor and a warning).

**Hardware: `gpu39`** (BOOT `86282dc9…`; bundle `f4c42b0f…`, chip-aware storage-buffer descriptors; addon `32ca033e…`, clients backboardd and RecentsAvocado, mode 1). The tablet ran to the R1 return at 668 s with no GPU hang and no VM fault. **The GPU-composited lock screen reaches the panel** `[H]`: the 240×400 screenshot at t=20 (352 s) shows the date line, the large clock (1:44, then 1:48 at t=38), the status-bar icons and the home indicator, all over black.
- **The black background is correct:** no wallpaper is set on this tablet. This is the complete lock screen.
- **Refused clients:** the accelerator's client log shows SpringBoard and cameracaptured asking for the Metal device. Both were refused by the staged allowlist and kept the software renderer.
- **Next (gpu40):** SpringBoard and PosterBoard on the allowlist, as the next step toward allowing every client.

**Hardware: `gpu40`** (BOOT `5bfdb355…`; addon `6e7a1458…`, clients backboardd, RecentsAvocado, SpringBoard and PosterBoard). The tablet ran to the R1 return at 665 s with no GPU hang. SpringBoard opened the Metal device (`open=SpringBoard`), and the lock screen renders as in gpu39 `[H]`.
- **Next (gpu41):** every process allowed (`*`).

**Hardware: `gpu41`** (BOOT `f04cf31e…`; addon `ca9e2b07…`, every process allowed). The tablet ran to the R1 return with no GPU hang and no VM fault, and the lock screen renders as in gpu39 `[H]`. Processes that opened the device: backboardd, SpringBoard, RecentsAvocado and cameracaptured.
- **Regression:** cameracaptured's memory limit is 27 MB. With the device it crossed its high watermark and was killed (`EXC_RESOURCE`) 78 times, with 79 PIDs. With the software renderer (gpu39, gpu40) it ran once.
- **Next (gpu42):** the frontend reports the process footprint (`phys_footprint`) to the kernel log at device open, after device setup, and after the 1st–3rd and 10th AIR compiles, to show which stage crosses the limit.

**Hardware: `gpu42`** (BOOT `143e7df6…`; bundle `14ed26c5…` with footprint lines). The tablet ran to the R1 return at 666 s with no GPU hang. cameracaptured was still killed at its high watermark (66 times).
- **Footprint:** every sampled cameracaptured line is `mem dev fp=13905K`: 13.6 MB after device setup, with no compile reached. backboardd shows `dev fp=6359K`.
- **Reading:** the other ~13 MB comes from what cameracaptured does with the device after setup and before compiling a shader.
- **Next (gpu43):** the backend's resource allocations are counted (owned, imported, last kind:size). A watcher logs the footprint at every 2 MB step for a minute after setup.

**Hardware: `gpu43`** (BOOT `72996b23…`; allocation counters and footprint watcher). The tablet ran to the R1 return at 667 s with no GPU hang. cameracaptured's footprint climbs past its limit to 42 MB (`mem fp=42815K`) with **no** backend resource allocation (`o=0K i=0K`), so the growth is CPU memory `[H]`.
- **Reading:** the frontend's library loads are the likely growth.
  - `newLibraryWithURL:`/`newLibraryWithFile:` take `NSDataReadingMappedIfSafe`, which reads a file into memory on volumes Foundation does not consider safe.
  - `nm_v2_mmap_read_file` maps only on a read-only mount.
  - `nm_v2_extract_air_mtlb_data` copies the AIR slice of a fat or wrapped metallib.
  - Each of those copies is private dirty memory charged to the process.
- **Fix:**
  - Metallibs under `/System`, `/usr`, `/Applications` and `/private/preboot` are always mapped.
  - The AIR slice of an immutable backing is a no-copy view that keeps the mapping alive.
  - The first three library loads log the footprint.

**Hardware: `gpu44`** (BOOT `4f16a44d…`; system metallibs mapped, AIR slices without copies). The tablet ran to the R1 return with no GPU hang. The lock screen renders, and backboardd and other clients log library loads of 516 KB and 33 KB at 3.0–3.4 MB footprint `[H]`.
- **cameracaptured:** it loads no Metal library and makes no backend allocation, yet it still grows from 14.3 MB after device setup to 44 MB, and it was still killed 78 times.
- **Reading:** the growth is in cameracaptured's own work once a Metal device exists, not in the frontend's library or resource paths.
- **Next (gpu45):** the watcher splits the footprint into anonymous memory, the malloc zones' bytes in use, compressed memory and the remainder (IOKit mappings and other ledgers).

**Hardware: `gpu45`** (BOOT `2d229e25…`; footprint split). The tablet ran to the R1 return at 668 s with no GPU hang. cameracaptured reaches `fp=43967K in=43532K ma=30263K cm=0K rest=435K` `[H]`. The growth is private anonymous memory, 30 MB of it malloc in use, and less than 1 MB is IOKit or other ledgers.
- **gpu44 retraction:** the claim that cameracaptured loads no library does not hold. The kernel keeps a process's latest text line, and the watcher's lines overwrite the library lines before the 15 s sampler reads them.
- **Fix:** `newLibraryWithData:` maps the dispatch data and then passed no backing to the AIR extractor, which then copied the whole metallib to the heap. It now passes a no-copy view that retains the dispatch data.
- **Next (gpu46):** the watcher line carries cumulative counters: libraries (count and AIR KiB), compiles and owned backend bytes.

**Hardware: `gpu46`** (BOOT `2e4462c0…`; no-copy `newLibraryWithData:`, cumulative counters). The tablet ran to the R1 return with no GPU hang. cameracaptured reaches `fp=44058K in=43676K ma=30623K L=0/0K C=0 o=0K` `[H]`. It loads no library, compiles nothing and allocates nothing through the frontend, yet its malloc heap grows to 30 MB. Clients that render (libraries, 14 compiles, up to 25 MB of backend buffers) keep 1–7 MB of malloc.
- **Reading:** the growth is cameracaptured's own work once a Metal device exists. It sets up GPU-backed capture paths that the 27 MB limit on this tablet does not accommodate, and this port has no camera.
- **Fix (policy):** the client list accepts `!name` exclusions. The addon lists `*` and `!cameracaptured`, so every other process has the device and cameracaptured keeps the software renderer.

**Hardware: `gpu47`** (BOOT `8dd8a81c…`; addon with `*` and `!cameracaptured`). The tablet ran to the R1 return with no GPU hang and no VM fault, and the lock screen renders as in gpu39 `[H]`.
- **Clients:** backboardd, SpringBoard and RecentsAvocado opened the device.
- **cameracaptured:** it kept the software renderer and ran once (one PID, no high-watermark kills).
- **Other memory kills:** the only one in the log is `biomed` crossing 12 MB, once. It does that on every boot since before the GPU work (gpu39–gpu46, same PID 43) and never opens the device.
- **This is the stable baseline:** the A610 3D path is on, every process except cameracaptured has the device, and the system stays up through the 600 s test window.

**Idle clock scaling (host-verified, gpu48 pending).** gpu47's power lines show the A610 held at 320 MHz with GX powered throughout. Hardware clock gating (the Linux `a612_hwcg` table) has been on since G2. Raising the clock above 320 MHz would need RPM VDDCX corner votes, which this port does not make. Lowering the frequency at a fixed voltage is always safe, so mode 6 now scales the clock while idle:
- **Hook:** NativeAdreno calls the weak `native_adreno_submit_will_kick` before every submission reaches the CP, including the recovery replay.
- **Raise:** gta4l's hook restores the gfx3d RCG to 320 MHz under a spin lock.
- **Drop:** an idle thread moves the RCG to XO (19.2 MHz) 100 ms after the last kick, once both rings have retired. PLL1, the GDSCs and the voltage are unchanged.
- **Logging:** a `metal clock` monitor line counts drops, raises and failures.
- **Off switch:** `gta4l-gpu-idle-clock=0` keeps 320 MHz.
- **Also fixed:** the monitor printed a client's text line from the text-table slot with the same index instead of the slot with the same name, which put other processes' lines under `kernel_task`.
- **Host:** `test-gta4l-gpu.py --require` and `test-gta4l-boot-args.py --require` pass.

**Hardware: `gpu48`** (BOOT `02aab03b…`; idle clock scaling, client text paired by name). The tablet ran to the R1 return at 663 s with no GPU hang and no VM fault, and the lock screen renders as in gpu39 `[H]`.
- **Idle clock:** the monitor shows `metal clock low=1 drops=19 raises=18 fails=0`. The GPU drops to XO between frames and returns to 320 MHz for every submission. The rings retired all 150 submissions.
- **Correction to gpu42–gpu46:** with text lines paired by process name, the lines with `fp`≈44 MB, `ma`≈30 MB and no frontend work (`L=0 C=0 o=0`) are SpringBoard's (a large process with a high limit, which does not render). They are not cameracaptured's. The old slot pairing had put them under whichever client sat in the same slot. So the cause of cameracaptured's growth is not measured.
- **What still holds:** cameracaptured crash-loops with the device (gpu41–gpu46) and runs once without it (gpu47, gpu48).
- **Next (gpu49):** every process allowed again, with the corrected pairing, to read cameracaptured's own lines.

**Hardware: `gpu49`** (BOOT `8ae45196…`; every process allowed, text paired by name). The tablet ran to the R1 return at 663 s with no GPU hang `[H]`.
- **cameracaptured:** it was killed 81 times. Its own lines show where it dies: `fp≈28.9 MB` = `in≈3.4 MB` (malloc 1.9 MB) + 5 libraries (2.4 MB of AIR, mapped) + **25 MB of backend buffers it allocated** (`o=25088K`: two 12 MiB buffers, kind 1).
- **Cause:** backend buffer memory is charged to the owning process's footprint, as GPU memory is on iOS. With a Metal device, cameracaptured asks for 24 MiB of buffers its 27 MB limit cannot hold. This port has no camera, so the `!cameracaptured` exclusion (gpu47) stays.
- **Retraction:** gpu45's malloc reading (30 MB, SpringBoard's lines) does not apply to cameracaptured. The library-mapping fixes stand on their own, as private memory saved per client.
- **Idle clock under the heavier load:** `drops=88 raises=87 fails=0`.

**Shipping configuration (gpu50 pending).**
- **Kernel:** the bring-up diagnostics are behind `gta4l-gpu-trace` (default 0). Bit 1 covers submission notes, dumps and surface readbacks; bit 2 covers screen thumbnails and screenshots. Idle clock scaling and the 15 s monitor counters stay on.
- **Frontend:** the footprint instrumentation (forced kernel text, the allocation counters and the watcher) is removed. These stay: chip-aware storage-buffer descriptors, mapped system metallibs, no-copy AIR slices, and `!name` client exclusions.
- **Addon:** `--clients '*,!cameracaptured' --a610-3d 1`.

**Hardware: `gpu50`** (BOOT `e5ceb643…`; shipping configuration, `gta4l-gpu-trace=2` for the screenshots only). The tablet ran to the R1 return at 670 s `[H]`:
- no GPU hang, no VM fault and no IB dump lines;
- no high-watermark kill except `biomed`'s usual one;
- backboardd, SpringBoard and RecentsAvocado on the device, and the lock screen renders as in gpu39;
- idle clock `drops=8 raises=7 fails=0`, so the A610 sits at XO between the clock's once-a-minute redraws, and the rings retired all 19 submissions.

**GPU hang recovery (host-verified, hardware pending).** Before this change gta4l registered no restart hook, so NativeAdreno's hang check could only log a hang (`hook=0`) and the GPU stayed stopped until reboot. gta4l now registers `gpuRestart` through `native_adreno_set_restart`. It follows the GMU-less `a6xx_recover` order:
1. Halt the SQE (`CP_SQE_CNTL=3`).
2. `NativeAdrenoRing::busHalt(gx_off)`.
3. Pulse `RBBM_SW_RESET_CMD`, asserted for 100 µs.
4. Run the verified `hw_init` program, then the UCHE GMEM window and `CP_SQE_INSTR_BASE`.
5. `NativeAdrenoRing::restart(completed)`, then `CP_SQE_CNTL=1`.
6. Send the a6xx `CP_ME_INIT` unfenced and wait for idle.
7. Resume the ZAP through TZ: `SET_REMOTE_STATE(0, 0)`, the call `adreno_zap_shader_load` makes after the first load.
8. Send `CP_SET_SECURE_MODE(0)`.

NativeAdrenoSubmit then drops the guilty job and replays the rest. `gta4l-gpu-hangtest=1` exercises this path at boot.

**Hardware: `gpu51`** (BOOT `75b57241…`; 30-minute soak, `gta4l-usb-return=1800`, shipping configuration with screenshots; the monitor continues at 60 s after its first ten minutes). The tablet ran to the R1 return at 1867 s `[H]`:
- no GPU hang, VM fault or GPU-related memory kill;
- all 258 submissions retired, about one a minute from backboardd's clock redraw;
- idle clock `drops=43 raises=42 fails=0`;
- the screenshot at about 27 minutes shows the clock at 2:04, against 1:44 at t=20, so the GPU still composites fresh frames.

**Hardware: `gpu52`** (BOOT `3b6da109…`, kernel `f73f4b14…`; shipping configuration with `gta4l-gpu-hangtest=1` and screenshots). The tablet ran to the R1 return `[H]`:
- **Hang recovery:** the hang-test IB stalled the CP on its `CP_WAIT_REG_MEM`. NativeAdreno detected the hang at 38.46 s (`hang #1 fence=12 hook=1`, SMMU `fsr=0`). gta4l's `gpuRestart` recovered in about 15 ms (`restart #1 completed=12 halt=0x0 zap=0`). NativeAdrenoSubmit dropped the guilty job (`guilty=1 replay=0`).
- **After the restart:** the round's normal IB completed (`hangtest round matched=4/4 steps=20/20 ok=1`), and the ZAP resume through TZ returned 0.
- **Rest of the run:** exactly one hang, the induced one, and no VM fault (`vmf0/0`); the rings retired every submission (`r0=24/24`); idle clock `drops=10 raises=9 fails=0`; no memory kill except `biomed`'s usual one. The screenshots at t=20 and t=38 show the lock screen rendered after the recovery.
- **Unchanged from gpu51:** `cb0-fsr=00000400` in the self-test CP line, so it is not new.
- **Interrupted first attempt:** it stopped during the image push, before any write; the pre-write checks show BOOT still held gpu51 (`8e75fca9…`).

**Owner interactive image: `gpu53`** (BOOT `15e1dfe6…`, kernel `f73f4b14…`, payload `210dbafa…`; addon `metal-addon-a3d18` with `--clients '*,!cameracaptured' --a610-3d 1`). Built for an owner-present session with no automatic return: `gta4l-usb-return=0`, no `gta4l-gpu-hangtest`, `gta4l-gpu-trace` off. The 17 preflight gates pass. Written to BOOT and read back (post full p69 `608ab307…`; all 21 protected-region, manifest, vroot, EFS and RECOVERY checks match). Not booted; the tablet stays in TWRP for the owner.

**Owner session on `gpu53`** (about 14.5 minutes of interactive use, log pulled from TWRP after the owner's own return). Owner report `[H]`: app and popup backgrounds are sometimes black, animations jitter, the UI is slower than on the software renderer, frequent tearing, some Photos thumbnails render red (a photo shows a legible thumbnail tinted red), and Safari's "can't open the page" message now renders. Log:
- no GPU hang, no VM fault, no memory kill except `biomed`'s usual one; the rings retired all 3,880 submissions;
- submissions peaked at about 22 a second (averaged over a minute) while in use, so frames stay well below the panel's 60;
- one frontend refusal, in SpringBoard: `rc-4 at=emitter.cpp:1339 ... no_rp`, a state command outside a render pass in the A610 pre-scan; backboardd reported none.

**Causes and changes for `gpu54`.**
- **Tearing and black regions:** the 22H390 display (`scripts/build-gta4l-legacy-display-22H390.py`, `kickOnce`) copied a swapped surface into the GOP scanout as soon as the swap arrived. Its contract assumes a finished surface, which held for the software renderer, but the compositor swaps before its GPU work retires. The reference Adreno 740 port saw the ring busy in 98% of its flips, with flicker and black flashes, until its display waited for completion. The copy now first calls `gta4l_gpu_swap_wait` (`package/Gta4lGpuNative.cpp`). That waits, on the GPU interrupt and for at most 100 ms, until both rings have retired every fence submitted before the swap. `gta4l-gpu-swap-wait=0` restores the immediate copy. A `metal swap` monitor line counts swaps, swaps that found GPU work running, total and maximum wait, and timeouts.
- **GPU load:** the `metal clock` line adds `load=busy/samples`: of the idle thread's 20 ms samples, those with unretired ring work.
- **Red thumbnails, data:** backboardd sends a `tx` text line listing each distinct texture format it samples (`MTLPixelFormat:IOSurface fourcc[:swizzle][:2p]`), leaving out plain BGRA8.
- **Frontend refusals:** the A610 pre-scan now records the refused command's index and opcode (`ci`/`op`, tag `a610_pre`/`a610_pre_in`).
- **Host:** `test-gta4l-gpu.py --require` and `test-gta4l-boot-args.py --require` pass. The NativeMetal pm4 test binary passes under clang++ ASan/UBSan; the g++ runner lacks `libasan` on this host.

**`gpu54`** (BOOT `d64b1791…`, kernel `c73e4291…` with one call site of `gta4l_gpu_swap_wait` in the display, payload `e0497146…`, bundle CDHash `2fbff7d5…`, addon `ea5bee45…` with `--clients '*,!cameracaptured' --a610-3d 1`; `gta4l-usb-return=0`). The 17 preflight gates pass. Written to BOOT and read back (post full p69 `6780749d…`, all 21 protected checks match). Not booted; the tablet waits in TWRP for an owner session.

**`gpu55`: `gpu54` with Wi-Fi, at the owner's request** (BOOT `4591c66b…`, the `gpu54` kernel `c73e4291…`, payload `184f4ff9…`, the same addon; adds `gta4l-wifi=5`, the kernel-broker WPA2/WPA3 path verified in `w5rsn`). The payload checker allowed one diagnostic argument per image, so it now has a named pair, `--expect-diagnostic gpu-g6-wifi-w5`. That pair passes only with exactly `gta4l-gpu=6` and `gta4l-wifi=5` and none of the block-mode tokens. A single `gpu-g6` or `wifi-w5` expectation still refuses a payload that carries both. `test-gta4l-diagnostic-payload.py --require` passes, and the 17 preflight gates pass with the pair. Written to BOOT and read back (post full p69 `cf50aa37…`, all 21 protected checks match). Not booted. GPU and Wi-Fi have not run together in one boot before.

**Owner boot of `gpu55`: reset into TWRP before the lock screen** (log generation 288, 518 blocks, none missing or torn, ending at 165.55 s; TWRP records `Power-off reason: PS_HOLD` and `Power-on reason: Hard Reset`) `[H]`.
- **Cause:** `gta4l-wifi-supplicant-mount.patch` runs for any `gta4l-wifi >= 5` with a GpuAddon present. It mounted `/private/var/ngpu/xpc` over `/System/Library/xpc` and `/private/var/ngpu/wifi-bin` over `/usr/libexec` (`GTA4L-WIFI-SUPP ... xpc=5/0 bin=5/0` at 39.7 s). The GPU addon has no supplicant files, but the persistent Data volume still held the `w5sup2` supplicant addon's merged `launchd.plist`. That signature is outside the `gpu55` trust cache, so at 162.75 s `launchd_cache_loader` was refused (`isCdhashInTrustCache` `0xe00002f0`, cdhash `edd27bc4…`). On `gpu53` the same check returned `0x0`. launchd cannot finish early boot without it, and the tablet reset.
- **GPU and Wi-Fi themselves:** the GPU self-test passed 4/4 rounds, and Wi-Fi came up and scanned 49 networks at 71 s. The compositor had not started.
- **Fix:** both versions of the patch (`xnu-11417` and `xnu-10063`) now mount only when the GpuAddon being booted contains `xpc/launchd.plist`. The GPU addon does not, so it logs `addon has no xpc/launchd.plist; no mounts` and leaves `/System/Library/xpc` and `/usr/libexec` alone. `test-gta4l-wifi.py --require` passes.

**`gpu56`: `gpu55` with the supplicant-mount fix** (BOOT `6e2cc0b9…`, kernel `64cd5a01…` (carries both the swap wait and the `addon has no xpc/launchd.plist; no mounts` path), payload `b1a7896f…`, addon `metal-addon-a3d19`; `gta4l-wifi=5`, `gta4l-usb-return=0`). The 17 preflight gates pass with `gpu-g6-wifi-w5`. Written to BOOT and read back (post full p69 `513e5f59…`, all 21 protected checks match). Before the write, the host's adb server had lost the tablet's ADB interface while it was in TWRP; it was restarted (`adb kill-server`), which does not touch the tablet. Not booted.

**Owner session on `gpu56`** (974 s, log generation 289 or later, GPU and Wi-Fi together; photos and two videos from the owner) `[H]`.
- **Owner report:** animations still jitter, and frames jump; parts of the screen show an earlier frame's content after a newer frame has drawn. Smoother than `gpu53`, but not 60 fps. Safari's top bar is black for some frames. Video ads have a teal/pink cast (green before). Photos thumbnails are still red. The home-screen widget shows hard horizontal bands instead of a smooth blur. Keyboard key shadows are drawn as hard black stair-steps. Plain JPEG images in Safari render correctly.
- **Wi-Fi with the GPU:** the supplicant mount stays off (`addon has no xpc/launchd.plist; no mounts`); the owner browsed in Safari.
- **GPU:** no hang, no VM fault; the rings retired 5,016 of 5,016 submissions. The idle-thread load was `1452/42991` samples, about 3.4%.
- **Display swaps:** `swaps=5095 busy=3 wait=31ms max=22069us timeouts=0`. Almost no swap found GPU work in flight, though the frames are GPU-rendered. The kernel wait cannot cover work that is not yet submitted. For the compositor, NativeMetal waits until scheduled only for a command buffer that writes an external IOSurface outside the async path, and it offloads the rest to the real-time submit executor. On macOS, `finishExternalUpdate` drains that executor before scanout; iOS has no such drain. So backboardd's swap reaches the display before part of the frame's GPU work has reached the kernel, and the display copies a surface still holding an older frame. That matches the jumping frames and stale regions.
- **Refusals:** SpringBoard `rc-4 at=emitter.cpp:1343 ci=2 op=47 tag=a610_pre`. Opcode 47 is `SET_GRAPHICS_CONSTANTS`, here with stage 5 (compute). The emitter accepts stage-5 constants outside a pass; the A610 pre-scan refused the whole compute batch.
- **Census:** backboardd sent no `tx` line; the census skipped plain BGRA8, and it covered backboardd only. The other GPU clients included `mediaplaybackd`.

**Changes for `gpu57`** (NativeMetal patch; kernel unchanged from `gpu56`):
- **Swap order:** on iOS the compositor waits until scheduled after `-commit` for every command buffer with GPU work, except shadow-backed ones, whose surface updates only after completion. Every command buffer is then in the kernel, in commit order, before backboardd swaps, and the kernel swap wait covers the frame.
- **Compute in the A610 pre-scan:** stage-5 `SET_GRAPHICS_CONSTANTS`/`SET_SHADER_UBO` outside a pass mark the batch as compute instead of refusing it.
- **Census:** every GPU process reports. The line starts `tx<packed descriptors>` and names plain BGRA8 once. Once a process has sent error text, the census no longer replaces it.
- **Host:** the pm4 test binary passes under clang++ ASan/UBSan.

**`gpu57`** (BOOT `801cbdc9…`, kernel `64cd5a01…`, payload `379de708…`, bundle CDHash `a5204443…`, addon `metal-addon-a3d20`; `gta4l-wifi=5`, `gta4l-usb-return=0`). The 17 preflight gates pass with `gpu-g6-wifi-w5`. Written to BOOT and read back (post full p69 `8c9936b8…`, all 21 protected checks match). Not booted.

**Owner session on `gpu57`** (1,134 s) `[H]`. Owner report: frames still flicker the same way, less often; some home-screen text looks blurry (not known whether this is new). Log:
- no hang or VM fault; the rings retired 2,738 of 2,738 submissions; load `784/51613`;
- `swaps=2652 busy=2 wait=3ms`, so the frames' GPU work had retired at almost every swap, even with the compositor now waiting until scheduled;
- SpringBoard's compute batch now passes the pre-scan and stops at the A610 compute resource rule (`tag=a610_compute`, emitter.cpp:1394; compute that samples textures is not implemented on A610). SpringBoard's census: `tx6 80:BGRA 123:BGRA`;
- backboardd has never sent a text line in any run, so its census is missing too: its kernel text channel does not deliver.
- **Next hypothesis:** stale content with retired GPU work points at the CPU-to-GPU side. Apps draw their layer IOSurfaces with the CPU through cacheable mappings, and the A610 is not IO-coherent. NativeAdreno cleans an imported range before the GPU reads it, but `gpu-impw-seed-skip` (default 2) skips the clean when the range's IOSurface seed tag matches the last clean. A write that leaves the seed alone would then reach the GPU stale.

**`gpu58`: `gpu57` with `gpu-impw-seed-skip=0`** (BOOT `519ac502…`, kernel `64cd5a01…`, payload `da26c1d3…`, addon `metal-addon-a3d20`), so every imported range is cleaned on every submission. The 17 preflight gates pass with `gpu-g6-wifi-w5`. Written to BOOT and read back (post full p69 `a77b333e…`, all 21 protected checks match). Not booted.

**`gpu58` session** (627 s, log generation 291): no hang or VM fault; `swaps=2398 busy=2`. The owner gave no observation, so the effect of `gpu-impw-seed-skip=0` is not known from this run.

**Change of method: automatic flicker runs.** The flicker had been judged by eye, a summary counter at a time. Two instruments replace that, so a run needs nobody at the tablet:
- **`gta4l-frame-audit=1`:** the display hashes each copied frame as an 8x10 tile grid and logs `GTA4L-FA flip` for tiles that return to the frame-before-last's content, naming the frames' surfaces.
- **`gta4l-touch-script=1`:** a kernel thread swipes through the touch driver's contact ring: unlock, the widget page and back, search, the home gesture; ten loops from 260 s, no taps.

`gpu59` (default seed skip) and `gpu60` (`gpu-impw-seed-skip=0`) run the same script with the R1 return at 600 s and screenshots (`gta4l-gpu-trace=2`). The flip counts then compare the cache-maintenance hypothesis directly. Kernel `3921af4e…`; `test-gta4l-gpu.py --require` and `test-gta4l-boot-args.py --require` pass.

**Hardware: `gpu59`** (automatic run, default seed skip; touch script ran 10 loops and finished at 398 s; R1 return at 667 s) `[H]`:
- **Frame audit:** `frames=512 flip_frames=91 flip_tiles=301 same_surface=91`, with 138 `GTA4L-FA flip` lines in the log.
- **Every flip comes from a reused buffer.** In all 91 frames with a flip, frame N used the same surface as frame N-2. The compositor alternates two surfaces, and the flipped tiles still hold that surface's frame N-2 content. So the region that changed in frame N-1 was neither redrawn nor copied back into the reused surface. The GPU is not reading stale data from a fresh surface: the cache-maintenance hypothesis that `gpu58`/`gpu60` test is unlikely to be the cause.
- **Display swaps:** `swaps=716 busy=0`.
- **Next suspect:** backboardd command buffers refused by the A610 pre-scan. That would explain the missing copy-back and blur passes, and why no GPU work is in flight at the swap. Nobody has seen such refusals because backboardd's kernel text channel delivers nothing (a delegated host task is on it).

**Host work delegated, 2026-12-24,** each to an agent in its own scratch copy, host only, results as `REPORT.md` and patches:
- YCbCr and video colours;
- blur and sampling;
- A610 compute with textures;
- backboardd's kernel text channel.

**Hardware: `gpu60`** (automatic run, `gpu-impw-seed-skip=0`; R1 return at 667 s) `[H]`:
- **Frame audit:** `frames=768 flip_frames=178 flip_tiles=339 same_surface=178`, 116 flip frames by frame 512 against `gpu59`'s 91. All flips again come from a reused surface.
- **Cache skip ruled out:** always cleaning imported ranges does not reduce the flicker. The cache-maintenance hypothesis is ruled out by measurement.
- **Display swaps:** `swaps=879 busy=0`.
- **The touch script works without anyone at the tablet:** the screenshot at about 345 s shows the App Library list (blurred backdrop), and at about 615 s the home screen with the banded widget the owner reported.

**backboardd's text channel (delegated host task, integrated).**
- **Correction to `gpu56`–`gpu59`:** backboardd's lines did reach the kernel. NativeAdreno filed the render server's text in `report2`, not in a client row (`NativeAdrenoPublish.cpp`, `kRenderServer`), so its `metal client` row was always empty, and the entries saying it "never sent a line" were wrong.
- **What `report2` shows:**
  - `gpu56`: backboardd's census `tx 70:- 115:- 1:- 30:- 30:LA08 500:420v:b456:2p`;
  - **`gpu56` and `gpu57`: repeated refusals `rc-4 at=emitter.cpp:1370/1378 ci=9..1237 op=26 tag=a610_pre`.** Op 26 is `NM_CMD_BLIT_GENERATE_MIPMAPS`, refused by the A610 pre-scan's `default:` case, so whole compositor batches of up to about 1,200 commands were dropped. That fits the audit's reused-surface flicker, which is a frame never drawn, and the missing or black blur materials.
- **Also:** from `gpu57`, the census flag that never cleared kept backboardd's census out, because its first line is the harmless `MTLBinaryArchive is unsupported`.
- **Changes:**
  - `gta4l-a6xx-gen6.patch`: every process, the render server included, gets its own text row, written per sender under `gTextLock`, so two senders no longer mix characters. Both tables grow to 16 rows, with `native_adreno_client_rows` and overflow counters `native_adreno_client_full`.
  - The monitor reads 16 rows, prints 63 characters and logs `metal clients ... full`.
  - The census now waits 90 s after an error line instead of stopping for good.
- **Host:** `test-gta4l-gpu.py --require` and `test-gta4l-boot-args.py --require` pass.
- **Build:** kernel `90c603f1…`, bundle CDHash `92861040…`, addon `metal-addon-a3d21`. `gpu61` runs it automatically.
- **Follow-ups:** the blur agent now has A610 mip generation as its first deliverable, and the YCbCr agent has the census leads (`420v` sampled as format 500 with an invalid swizzle nibble `0xb`, and `LA08` as RG8).

**A610 compute with textures (delegated host task, integrated; not yet on hardware).**
- **Pre-scan:** compute batches accept linear, TILE6_3 and scanout-linear textures, views, heaps and IOSurfaces; UBWC and GMEM layouts are still refused (`tag=a610_cs_res`). Compute may share a batch with CP blits, 2D blits and render passes.
- **Emission:**
  - Turnip's A6XX static init runs once per compute batch;
  - `emit_a610_engine_barrier` puts a full CCU/UCHE flush-invalidate plus a bindless-descriptor invalidate at every switch between CP, 2D, 3D and compute work;
  - a dispatch after a draw pass must rebind its pipeline (`tag=a610_cs_rebind`);
  - Turnip's instruction-cache workaround for compute shaders over 64 instruction units is emitted;
  - a leading `BARRIER` with the 3D gate set no longer fails without a site.
- **Tests:** `test_a610_compute_texture` and `test_a610_compute_after_blit` (chip 0x06010000, plus 0x06010001). The full pm4 suite passes under clang++ ASan/UBSan, and the A740 output and the hardware-run A610 draw stream are byte-identical to before.
- **Open risks:**
  - compute writes to swapped formats (BGRA8) through the sampling descriptor;
  - `dispatchThreads` with a partial last threadgroup;
  - indirect dispatch.

**A610 YCbCr colours and 2D copies (delegated host task, integrated; not yet on hardware).**
- **Colours:** for a bi-planar YCbCr texture (backboardd samples `420v` as MTLPixelFormat 500), the A610 hands the shader (Y, Cb, Cr) where Metal expects (Cr, Y, Cb, 1), the order NativeMetal already used for GBGR422/BGRG422. Luma read as Cr gives teal shadows, pink highlights and legible red detail, the owner's video ads and Photos thumbnails. The fix is `nm_a740_pack_texture_descriptor_for_chip` and the frontend's two descriptor call sites; A740 descriptors are unchanged.
- **Census `0xb`:** the census stored `:2p` in bit 47, the top bit of the red swizzle nibble. `b456:2p` is the identity swizzle, and the flag moves to bit 63.
- **A610 2D copies:** `GRAS_A2D_SRC_*` is 24.8 fixed point, and the source window was written in whole texels. Every A610 buffer-to-texture and texture-to-texture copy read a window 1/256 the size and stretched it; G3b had verified only clears on hardware. The 2D source info also gets `UNK20|UNK22`, as Mesa sets them.
- **Host:** two new tests check golden words from Mesa's own `fdl6_view_init<A6XX>` and Turnip 2D-copy registers, built from the pinned Mesa. Both fail on the old code. With the compute and text-channel changes merged, the full pm4 suite passes under clang++ ASan/UBSan.
- **Open:**
  - whether CoreAnimation converts YCbCr in its own shader (then the fix is complete) or expects sampler conversion; the descriptor's `colorSpaceConversionMatrix` for format-500 textures would show which;
  - `gpu53`'s green tint is not explained.

**Hardware: `gpu61`** (automatic run; text-channel fix: kernel `90c603f1…`, addon `metal-addon-a3d21`; R1 return at 668 s) `[H]`:
- **backboardd's own row now carries its lines:**
  - `driver error -5: MTLBinaryArchive is unsupported` at 172 s;
  - its census, `tx285 30:LA08 1:- 70:- 80:BGRA 80:- 115:- 30:-`;
  - during the swipes, `rc-4 at=emitter.cpp:1378 ci=680|685 op=26 tag=a610_pre` at 352 s and 382 s. Whole compositor batches are refused at `NM_CMD_BLIT_GENERATE_MIPMAPS`.
- **Frame audit:** `frames=768 flip_frames=336 flip_tiles=1526 same_surface=336`. The swipes now reach blur-heavy views (App Library, search), and 44% of frames have a reused-surface flip.
- **Display swaps:** `swaps=855 busy=0`.
- **Conclusion:** the dropped compositor frames come from the A610 refusing mip generation. The next build adds A610 mip generation (blur task), compute with textures, and the YCbCr and 2D-copy fixes.

**A610 mip generation and frame-safe pre-scan (delegated host task, integrated; not yet on hardware).**
- **Mipmaps:** `NM_CMD_BLIT_GENERATE_MIPMAPS` on A610 is one filtered, scaled 2D-engine blit per level, with a CCU/UCHE flush and invalidate around each level, for RGBA8, RGBA16F, A8, RG8, BGRA8 and BGRA8 sRGB.
- **Sync commands:** fences, events and timestamps now emit on A610.
- **Skipped, not fatal:** indirect draws and dispatches and visibility results are left out instead of refusing the frame; `NATIVE_METAL_A610_STRICT=1` refuses them again, with their site.
- **2D copies:** the source window is fixed independently, with the same 24.8 finding as the YCbCr task.
- **Ruled out:** sampler packing, inline samplers, bindless state, texture descriptors, A6XX static init and the viewport registers all match Turnip.
- **Merge:** the change was merged three-way against the shared baseline together with the compute, YCbCr and text-channel changes. There were three conflicts: the copy window (the general `src_w`/`src_h` form kept), the pre-scan declarations (both kept) and one test assertion (both kept).
- **Host:**
  - the merged pm4 suite passes under clang++ ASan/UBSan, including `test_a610_generate_mipmaps`, `test_a610_compute_texture`, `test_a610_compute_after_blit`, `test_a610_ycbcr_descriptors_match_mesa` and `test_a610_a2d_copy_formats_match_mesa`;
  - the bundle builds on the build Mac (CDHash `306e9d85…`), which compiles the frontend edits the tasks could not.
- **`gpu62`** (kernel `90c603f1…` unchanged, addon `metal-addon-a3d22`) runs the swipe script and frame audit automatically.

**Hardware: `gpu62`** (automatic run; all four delegated fixes merged; kernel `90c603f1…`, addon `metal-addon-a3d22`; R1 return at 664 s) `[H]`:
- **Stability:** no hang, no VM fault; the rings retired 877 of 877 submissions.
- **Refusals:** backboardd sent no refusal, only `MTLBinaryArchive is unsupported` and its census `tx167 80:BGRA 70:- 115:- 80:- 1:- 30:- 30:LA08`. The `op=26` refusals are gone.
- **Frame audit:** `frames=768 flip_frames=163 flip_tiles=333 same_surface=163`, so 21% of frames still flip, against `gpu61`'s 44%. Every flip is again on a reused surface.
- **The remaining pattern:** during the unlock animation, tile 76 (bottom centre, home indicator) flips back on every frame while about 22 tiles change normally. Each of the two surfaces keeps its own stale version of a region, and the compositor redraws only what changed since the previous frame.
- **Conclusion:** backboardd behaves as if the surface it reuses already holds the frame it last showed. On Apple hardware something else keeps that true (presumably a copy outside the Metal path this port does not have).

**Display copy-back (`gta4l-fb-copyback`, default 1).** After the copy to the scanout, `kickOnce` also writes the shown frame into the previous swap's surface through a writable Copyback mapping (two cached), cleans it to PoC, and only then retires the swap. That is before the compositor gets the surface back. If the compositor redraws the surface fully, the copy is overwritten. The audit summary adds `copybacks=`. `gpu63` runs it automatically with `gpu62`'s addon.

**Hardware: `gpu63`** (automatic run; display copy-back, kernel `762402d9…`; addon `metal-addon-a3d22`; R1 return at 666 s) `[H]`:
- **Stability:** no hang, no VM fault; the rings retired 768 of 768 submissions.
- **Copy-back:** `copy-back on, 1200x2000 stride 4864`, and 510 copy-backs in 512 frames.
- **Frame audit:** `flip_frames=56` by frame 512, against `gpu62`'s 98 and `gpu61`'s 246.
- **The remaining flips are isolated:** 1–5 tiles during animations (16–48 tiles changing), or frames up to a second apart where the script returns to a screen. A moving element crossing a tile and a return to an earlier screen both read as a flip.
- **Sustained flips are gone.** Counting the same tile flipping on three or more consecutive frames (the owner's flicker; `gpu62`'s unlock had tile 76 flipping for 25 frames):

  | Run | Sustained runs | Longest |
  |---|---|---|
  | `gpu59` | 6 | 22 |
  | `gpu60` | 5 | 52 |
  | `gpu61` | 75 | 76 |
  | `gpu62` | 6 | 55 |
  | `gpu63` | **0** | — |

**`gpu64`: owner interactive image** (`gpu63`'s kernel and addon, `gta4l-wifi=5`, `gta4l-frame-audit=1`, `gta4l-usb-return=0`, no touch script). The 17 gates pass with `gpu-g6-wifi-w5`. Written to BOOT and read back (post full p69 `ac8c2a3a…`, all 21 protected checks match). Not booted.

**Owner session on `gpu64`** (photos from the owner) `[H]`:
- **Fixed:** the flicker is gone, black backgrounds are gone, and the UI feels a little smoother. The keyboard was not tested.
- **Colours changed but are still wrong:** Photos thumbnails are now bright green with legible detail (red before), and a Safari video ad is now purple (teal/pink before).
- **Reading:** under the new (Cr, Y, Cb) order, green means correct luma with **Cb≈Cr≈0**. Zero chroma under the old order gives exactly the old red. The video's purple means chroma reads high or garbage. So the swizzle fix was right, and the bi-planar texture's second plane (CbCr) does not reach the GPU: zero for a fresh surface, stale for a recycled one.
- **Candidates:** the plane-1 shadow path in `newTextureWithDescriptor:iosurface:plane:`, used when plane 1's row or offset is not 64-byte aligned and refilled from the IOSurface on CPU writes; cache cleaning of plane 1's range; or the plane-1 address and stride in the descriptor. Delegated to a host task (agent-chroma).

**Owner session on `gpu64`, log** (856 s; no hang or VM fault; the rings retired 6,210 of 6,210 submissions):
- **Frame audit:** `frames=6656 flip_frames=209` (3%), isolated flips only.
- **Display swaps:** `swaps=6686 busy=1`; GPU load `2377/37275` (6.4%).
- **Refusals:** backboardd refused three batches with `rc-4 at=emitter.cpp:9960 ... op=22`. `rc-4` is `NM_EMIT_ERR_BOUNDS_OVERFLOW`, from the A610 buffer↔texture copy's `covered()` check.
- **Census:** `500:420v:2p`, now with the identity swizzle.

**Second audit (another agent, audit only, 2026-12-24; the findings below were rechecked before acting):**
- **B2T/T2B refusal, confirmed:** metal-plan emits `BlitCopyBufferToTexture`/`TextureToBuffer` with `resource_start: 0, resource_count: 0` and names both resources only through relocations (`batch_builder.rs`). The A610 `covered()` searched `cmd.resource_count` alone, so every staged upload refused its whole batch. `test_a610_buffer_texture_copy` had set `resource_count = 2` by hand.
  - **Fix:** `covered()` also searches `cmd_relocs`, as the A610 buffer path's `a610_buffer_covers` already did, and accepts `NM_LAYOUT_SCANOUT_LINEAR`.
  - **Test:** a planner-shaped case (empty range, two relocations) passes, and fails against the old check; a relocation set that does not cover the copy is still refused.
- **YCbCr, corrected reading:** format 500 on AGX converts YCbCr to RGB in the sampler (`colorSpaceConversionMatrix`), and the A610 does not. The shader therefore reads raw (Y, Cb, Cr) as RGB: (0.9,0.5,0.5) red, then (0.5,0.9,0.5) green under the (Cr,Y,Cb) swizzle for bright content, and teal, then purple for dark. The chroma data is valid; the conversion is missing. This replaces the "empty chroma plane" reading, and the agent-chroma task was stopped. Delegated as agent-ycbcr2.
- **CPU scheduling:** a single homogeneous 8-CPU Clutch cluster (`NO_ECORE`, `MAX_CPU_CLUSTERS 1`, no `config_sched_edge`). `gta4l-pcore-preference.patch` is an Edge-only hint and has no effect. The cpufreq readout masks a vote with `0x3ff`, and the A73 clock is never measured after the write. Delegated as agent-sched.
- **Presentation cost:** about 3 × 9.6 MB of CPU traffic and two PoC passes per frame was an estimate. `gpu65` measures it: `GTA4L-FA cost` gives per-frame microseconds for the GPU wait, source invalidate, scanout copy, audit hash and copy-back, plus the frame rate.
- **Not changed yet:** narrowing the compositor's commit wait. On iOS nothing orders the real-time executor's offscreen command buffers before an inline final one, so narrowing waits on measurements.

**Hardware: `gpu65`** (automatic run; the B2T/T2B relocation fix, addon `metal-addon-a3d23`, bundle CDHash `36a31658…`; presentation timers, kernel `15ed6549…`; R1 return at 670 s) `[H]`:
- **Stability:** no hang or VM fault; the rings retired 630 of 630 submissions.
- **Refusals:** backboardd sent no refusal, only its startup line and census.
- **Frame audit:** 24 flip frames by frame 256, isolated.
- **First measured presentation cost per frame,** from `GTA4L-FA cost`:

  | Step | µs per frame |
  |---|---|
  | GPU wait | 3 |
  | Source invalidate | 2,494–2,654 |
  | Scanout copy | 5,514–5,638 |
  | Audit hash (diagnostic) | 1,560–1,625 |
  | Copy-back | 7,306–7,990 |
  | Worst frame | 25,586–39,039 |

  Without the audit, presentation is about 15.5 ms of CPU per frame, and the compositor waits for it before its next frame.

**Changes after `gpu65`:**
- **Fused scanout copy and copy-back** (`gta4lCopyPixelsNcBack`): each source row is copied to the scanout and then to the copy-back surface while it is still in L1, so the frame is read from memory once. `copyBackTarget` and `copyBackFinish` replace `copyBack`, with one clean of the copy-back surface after the copy. `gpu66` measures it.
- **GPU-side presentation** (A2D scanout copy and copy-back from the kernel, CPU fallback, behind a boot argument) is delegated as agent-gpupresent.

**Hardware: `gpu66`** (automatic run; fused scanout copy and copy-back, kernel built after `gpu65`; addon `metal-addon-a3d23`) `[H]`:
- **Stability:** no hang or VM fault; the rings retired 633 of 633 submissions.
- **Frame audit:** 55 flip frames by frame 512, as in `gpu63`.
- **Cost per frame:** `inval=2388–2505 copy=7936–8097` (scanout and copy-back writes in one pass) `back=2374–2407` (the copy-back clean only). That is about 12.8 ms without the audit hash, against `gpu65`'s 15.5 ms.

**YCbCr format 500 on A610 (delegated host task agent-ycbcr2, integrated).** From the 22H390 dyld cache:
- **When CoreAnimation uses format 500:** whenever the device answers yes to `supportsFamily:Apple1`, for `420v`/`420f`; it never asks `supportsYCBCRFormats`.
- **What it expects back:** RGB from the sampler; CA's shader does no conversion.
- **Apple's rule:** the driver uses the descriptor's `colorSpaceConversionMatrix` when one is set (CA never sets one). Otherwise it takes BT.709 or BT.601 from the IOSurface's matrix tag, and video or full range from the fourcc.
- **The A610 fix:** a read-only format-500 import samples an RGBA8 shadow through the existing IOSurface shadow machinery. At submit, when the surface's seed changed, the CPU converts both planes into it with Apple's rules (new `ycbcr_convert.h`, with an 8-pixel vector path). The shadow is never written back. A740 is unchanged.
- **Rollback:** a `NativeAdrenoMetal.ycbcr-raw` file beside the bundle restores the old behaviour.
- **Census marks:** `:cv1` (BT.601), `:cv2` (BT.709) and `:cv3` (full range).
- **Host and build:** the pm4 suite passes with the new conversion test, and the bundle builds on the build Mac (CDHash `f53c94b2…`, addon `metal-addon-a3d24`).
- **Expected cost:** about 7–10 ms per new 1080p frame on the committing thread (estimated, not measured).

**`gta4l-touch-script=2`** unlocks and taps Photos in the dock once (kernel `793f6303…`). `gpu67` runs it with the YCbCr addon, so the screenshots show the library thumbnails.

**`gpu67`** (YCbCr shadow addon `metal-addon-a3d24`; touch mode 2) `[H]`: no hang or VM fault, 82 submissions. The single unlock swipe did not take, and both screenshots show the lock screen, so Photos never opened and the YCbCr path was not exercised. Mode 2 now repeats the home gesture twice before the tap.

**AMP + Edge scheduling (delegated host task agent-sched, integrated; not yet booted with it active):**
- **`gta4l-amp-topology.patch`:** `__ARM_AMP__`, `MAX_CPU_CLUSTERS 2`, no `NO_ECORE`. xnu-11417 has no `config_sched_edge`; Edge follows `__AMP__`. CPU cluster types come from the ADT, as `AppleARMSMP` does, overriding ArmCpu's boot-cluster type. `ml_cpu_init_completed()` is called from a thread after every CPU is up (it waits at most 10 s; a second call is ignored).
- **`gta4l-edge-policy.patch`:** P is preferred for FIXPRI/FG/IN/DF and E for UT/BG. Fixed-priority, FG and IN never move P→E; E→P is steal-only. Realtime threads avoid cpu0.
- **`dts/gta4l-amp.dts`:** cluster tags, used only for 22H390 through a `device_tree` override in `board.toml`; the 17.7.11 kernel shares `gta4l.dts` and stays one cluster.
- **Rollback and tuning:** `gta4l-amp=0` gives one cluster with no rebuild; tuning arguments `gta4l-edge-*`.
- **cpufreq:** the `2995` MHz readout is the LMh thermal cap in register 0x704 (156 × 19.2 MHz), not the clock. The line now reports the written row, the readback, the raw vote and per-CPU measured clocks. A73 row 8 (2016 MHz) is the top non-turbo step.
- **Side effect on the panic cave:** the patches grew the kernel text before the 22H390 panic-screen cave, so `entry_probe_panic_cave` moved from `0xfffffff0074ce04c` to `0xfffffff0074d504c` (the same 0xfb5-byte zero run, measured in both kernels). Until then the payload step refused the image.

**GPU presentation (delegated host task agent-gpupresent, integrated; not yet on hardware).**
- **Path:** `gta4l-fb-gpu=1|2`, default 0. After the swap wait, `kickOnce` calls `gta4l_gpu_present()`. It submits one A610 2D job (141 words, `package/Gta4lGpuPresent.h`, matching NativeMetal's `emit_a610_a2d_copy` plus a leading `CACHE_INVALIDATE` 0x31 and a trailing wait) that copies the frame to the GOP scanout and into the copy-back surface, then sleeps on its fence.
- **NativeAdreno change** (folded into `gta4l-a6xx-gen6.patch`): the kernel connection may import a kernel `IOMemoryDescriptor` directly, because the existing import pins pages of the calling task, and `kickOnce` can run on a backboardd thread. The scanout is imported once as a physical range; surfaces are cached in 4 slots.
- **Fallback rules:**
  - any mapping or submit failure presents that frame with the CPU;
  - a job past its 50 ms deadline is waited for up to 2 s more before the swap retires;
  - a job still unfinished after that, or a GPU recovery during a job, disables the path for the boot.
- **Counters:** the monitor's `metal present` line; `GTA4L-FA cost` adds `gpu=` and `fallback=`.
- **Host:** `test-gta4l-gpu.py` (with the new `test-gta4l-gpu-present.c` emitter test) and `test-gta4l-boot-args.py` pass.

**Hardware: `gpu68`** (YCbCr shadow addon `metal-addon-a3d24`; kernel `bcbad371…` + touch-mode-2 retry, with the AMP/Edge patches compiled in and turned off with `gta4l-amp=0`; touch mode 2; R1 return at 666 s) `[H]`:
- **Stability:** no hang or VM fault; the rings retired 162 of 162 submissions.
- **Scheduler, off:** `Scheduler: Default of edge`, `gta4l amp: cluster 0 type E cpus 0xff`, `8 cpus in 1 clusters`, as intended for `gta4l-amp=0`.
- **cpufreq readout:** `7/1804 8/2016 ... mhz=1804/1804/1804/1804/2015/2015/2015/2015 cap=2995/2995`. The A53s run at 1804 MHz and the A73s at 2015 MHz; 2995 is the LMh cap.
- **Photos opened** (a `Photos` client row), and backboardd's census shows `500:420f:cv…`: the format-500 conversion path runs.
- **Colours fixed:** in both screenshots (about 345 s and 615 s), the Photos library thumbnail, the "Recent Days" card and the pinned collection previews render neutral grey and white, matching their source screenshot, where `gpu64` showed them bright green and `gpu56` red. The video ads are not checked yet (an owner check: Safari with a video).

**Hardware: `gpu69`** (GPU presentation `gta4l-fb-gpu=1`, kernel `f4988718…`; YCbCr addon; `gta4l-amp=0`; swipe script; R1 return at 663 s) `[H]`:
- **Stability:** no hang or VM fault; the rings retired 2,028 of 2,028 submissions.
- **Presentation:** `metal present frames=1008 backs=1007 cpu=0 timeouts=0 recovered=0 dead=0 imports=3/0 call=10986us max=21747us`. Every frame went to the scanout through the A610 2D engine, with no CPU fallback.
- **Cost per frame:** `inval=0 back=2`, and `copy=10703–11960` µs is now the GPU job's wall time with the display thread asleep (two 9.6 MB copies at about 1.7 GB/s). The CPU no longer spends about 12.8 ms a frame; the swap still waits about 11 ms for the job.
- **Frame rate:** `fps_x10=67–76` over the script's spans, against `gpu66`'s 43–64 for the same script (spans include idle time, so this is indicative only).
- **Frame audit:** 22 isolated flip frames by frame 768.
- **Screenshots:** at about 615 s the widget page (battery and data widgets) is drawn correctly into the GPU-written scanout.
- **Next for speed:** the swap need not wait for the copy-back half before retiring (only the scanout copy must precede a possible reuse), and the two copies could overlap the compositor's next frame.

**Hardware: `gpu70`** (AMP/Edge on by default; GPU presentation; YCbCr addon; swipe script; R1 return at 667 s) `[H]`:
- **Scheduler:** `Scheduler: Default of edge`; `gta4l edge: policy=1 preferred FIXPRI-DF=1 UT-BG=0 (E=0 P=1)`; cpu4–7 corrected from the driver's cluster 1 type 1 to topology type 2 (P); `cluster 0 type E cpus 0xf`, `cluster 1 type P cpus 0xf0`; `cpu init completed, 8 cpus in 2 clusters`.
- **cpufreq:** `mhz=1804/1804/1804/1805/2015/2016/2016/2016`.
- **Stability:** no hang or VM fault; the rings retired 2,150 of 2,150 submissions.
- **Presentation:** `metal present frames=1069 cpu=0 timeouts=0 dead=0`.
- **Frame audit:** 19 isolated flip frames by frame 1024.
- **Throughput, same script as `gpu69`:** 1,069 frames presented against 1,008, and `fps_x10=88/67/91` against 76/67/74.

**`gpu71`: owner morning image.**
- **Contents:** kernel `f4988718…` (AMP/Edge on), addon `metal-addon-a3d24` (YCbCr shadow), `gta4l-fb-gpu=1`, `gta4l-wifi=5`, `gta4l-usb-return=0`, frame audit off (its hash costs about 2.3 ms a frame).
- **Checks:** the 17 gates pass with `gpu-g6-wifi-w5`. Written to BOOT and read back (post full p69 `fc807e36…`, all 21 protected checks match).

**Hardware: `gpu72`** (touch mode 3, with the AMP/Edge and GPU presentation stack of `gpu71`) `[H]`: no hang; `metal present frames=163 cpu=0 dead=0`. After the reboot, unlocking returned to Photos and the search swipe only scrolled the library, so the keyboard was not shown and the key shadows remain an owner check. The Photos thumbnails are neutral again in both screenshots. Afterwards `gpu71` was written back to BOOT and read back (post full p69 `fc807e36…`, as before). The first retry was refused before writing because its tag (`gpu71b`) did not match the preflight record.

**Owner run: `gpu71o`** (the `gpu71` image, booted and used by the owner) `[H]`:
- **Stability:** no hang or VM fault; `metal present frames=8806 backs=8805 cpu=0 timeouts=0 dead=0`; `metal gpu ... r0=17928/17928`.
- **Owner report:** video colours in Safari correct; no flicker; tearing remains; still laggy. Control Center draws its module glyphs as opaque black squares, keyboard key shadows show black stair-steps, and the home-screen widget is banded.
- **Lag:** each swap spends `call≈11 ms` in the presentation job (two 9.6 MB 2D-engine copies) on the compositor's thread.
- **Census:** backboardd samples `80:BGRA 70 115 80 1 30 30:LA08 500:420v:cv2`, so A8, RG8, LA08 and RGBA16F textures are in use.

**Hardware: `gpu73`** (diagnostic phases `gta4l-nm-phases=4`, touch mode 4, addon `metal-addon-a3d25`; R1 return at 907 s) `[H]`:
- **Method:** one boot, five 80 s windows. In each window the touch script opens Control Center, the search keyboard and the widget page, logs black-pixel counts per 250-row band (`metal measure`) and a 240×400 screenshot. Phase 1 put a full A610 barrier before every draw, 2 sampled LA08/L008 surfaces as luminance, 3 sampled A8 as R8 with `(0,0,0,R)`, 4 combined all three.
- **Result:** with the per-draw barrier (phases 1 and 4) Control Center draws every glyph and no black square (`cc black` band 0 = 0); without it (phases 2 and 3) the squares remain (`1485`). The texture-format changes have no effect. The black squares are a missing cache barrier inside an A610 batch, not a format bug.
- **Unchanged:** the widget's banding is the same in every phase, so it has another cause. The keyboard was dark-themed and the 240×400 screenshots cannot resolve key shadows.
- **Phase 0** caught the tablet on its boot logo at 276 s, so it gave no baseline; later windows start at 320 s (`gta4l-nm-phase-start`).
- **Stats line:** backboardd binds framebuffer-fetch pipelines often (`fb13169` binds, `fbb12851` framebuffer-fetch barriers, `d61839` draws, `ps11428` passes in `b838` batches) and leaves no command out (`sk0`).
- **Reading of the code:** an A610 batch with draws is one IB segment (`max_segments = 1`). The A740 path gets a CCU flush and UCHE invalidate at every segment boundary (`close_current_segment`, `ensure_a740_3d_static_init`); on A610 a pass end only flushes the CCUs, and nothing invalidates UCHE before a later pass or 2D-engine copy reads what an earlier one wrote. Only batches with compute get the engine-transition barrier.

**Hardware: `gpu74`** (barrier phases, `gta4l-fb-gpu-async=1`, `gta4l-mdp-probe=1`, `gta4l-dp-class-d=0`; addon `metal-addon-a3d26`; R1 return at 965 s) `[H]`:
- **No phase data:** a system alert (a long left and a short right button) covered the home screen from before 332 s and took every gesture; Control Center never opened, and every measurement is the same screen. The next run records the alert at full resolution and taps its right button.
- **Asynchronous presentation:** `metal present frames=224 cpu=0 timeouts=0 dead=0 call=187us retire=12us/24us`. The swap now spends about 0.2 ms in presentation instead of about 11 ms, and the previous job had always finished by the next frame. No hang or VM fault.
- **MDP probe:** skipped, because GCC's display AHB branch read `0x8000000b` (CLK_OFF set, but enabled and hardware-gated). The gate now accepts a hardware-gated branch.

**Hardware: `gpu75`** (phases 0–5 from 320 s, touch mode 4 with full-resolution crops, async presentation, `gta4l-mdp-probe=1`, `gta4l-dp-class-d=0`; addon `metal-addon-a3d27`; R1 return at 1027 s) `[H]`:
- **Phases:** 1 a full A610 barrier at every pass and blit boundary, 2 one before every framebuffer-fetch draw, 3 a UCHE invalidate at every pass and blit boundary, 4 one before every draw, 5 linear filtering where a sampler asked for nearest. The log ring kept phases 1–5; phase 0 and the alert crops were overwritten by the screenshots.
- **Control Center:** band-0 black pixels `1485 / 0 / 1485 / 0 / 1485` for phases 1–5. Only the framebuffer-fetch barrier (2) and the per-draw barrier (4) draw the module platters and glyphs; with the boundary barriers or linear filtering, the platters are missing and the glyphs are black squares.
- **Keyboard:** the full-resolution crop of the top key rows shows the black stair-step shadow strip in phases 1 and 5 and clean key shadows in phases 2, 3 and 4 (band-7 black pixels 895 against 403).
- **Widget page:** unchanged in every phase; the home-screen widget's banding has another cause.
- **Fix:** every draw of a framebuffer-fetch pipeline on A610 now takes the full A610 barrier (`IbWriter::a610_draw_barrier_` mode 2, the emitter's default); phase 2 now means the old behaviour.
- **MDP probe:** INTF_1 runs (`en=1`), `HSYNC_CTL` period 1252 pixels, `VSYNC_PERIOD_F0` 2,649,232 = 2116 lines, active lines 46–2045 (`DISPLAY_V_START/END_F0`); the line counter runs 0–2115 at 7.86 µs a line and the frame counter steps at the wrap. This is the timing `gta4l-fb-vsync` uses.
- **Presentation:** `frames=1280 cpu=0 timeouts=0 dead=0 call=136us retire=15us/878us`; no hang or VM fault.

**Hardware: `gpu76`** (the framebuffer-fetch barrier by default, `gta4l-fb-gpu-async=1`, `gta4l-fb-vsync=1`, `gta4l-dp-class-d` on, frame audit; touch mode 4, one round; addon `metal-addon-a3d28`, kernel `eec7b013…`; R1 return at 667 s) `[H]`:
- **Stability:** no hang or VM fault; `metal present frames=456 cpu=0 timeouts=0 dead=0`.
- **Tear-free start:** `present vsync total=2116 active=46..2045 line=7876ns row=1340 ready=1`; `vsync=286/170/6060us/11794us`: 286 jobs waited for the safe window (6.1 ms on average, 11.8 ms at most), 170 started at once. `call=3961us` per swap now includes that wait.
- **Frame audit:** `frames=256 flip_frames=11` (isolated), `fps_x10=58` over the script's span.
- **Control Center** (opened over Safari, which the unlock restored): light material, every module glyph drawn, `cc black` band 0 = 0.
- **Wallpaper:** still black at about 340 s. PosterBoard (pid 168) and its poster extensions' containers appear in the kernel log; whether its data store now opens needs the unified log or the owner.

**`gpu77`: owner image, not written.**
- **Contents:** kernel `eec7b013…`, addon `metal-addon-a3d28`, `gta4l-fb-gpu=1 gta4l-fb-gpu-async=1 gta4l-fb-vsync=1 gta4l-wifi=5 gta4l-usb-return=0`, the protection-class patch on by default. The 17 gates pass with `gpu-g6-wifi-w5`.
- **Refused before writing:** the flash tool's protected-partition check found EFS changed since the `gpu76` write (it matched before and after that write). BOOT still holds `gpu76`.
- **What changed (read only, compared with the verified EFS backup, which still matches the recorded hash):** one 4 KiB block, and in it one byte: the ext4 journal (JBD2) superblock's `s_feature_compat` went from `0x1` (`JBD2_FEATURE_COMPAT_CHECKSUM`, the obsolete v1 journal checksum) to `0`. The journal sequence is unchanged and its start is 0 (clean); no file data, inode or bitmap block changed. TWRP's fstab mounts `/efs` read-write at every boot (`EXT4-fs (mmcblk0p64): mounted filesystem with ordered data mode` at about 5 s, later shown `ro`), and only a Linux ext4/JBD2 driver writes that field; XNU has no ext4 driver. So TWRP's own mount cleared the flag during the TWRP session after `gpu76`.
- **Owner decision:** accept the new EFS state. EFS and SEC_EFS were read again first (unchanged since the diff); the flash tool now expects the new EFS hash, and the backup and the changed image are both kept outside the tree.
- **Written:** `gpu77` to BOOT and read back (post full p69 `af1b62b6…`, all 21 protected checks match), not booted.

**Owner run: `gpu77o`** (the `gpu77` image) `[H]`: Control Center draws correctly. Tearing is not reduced, it is still laggy, Settings > Wallpaper still shows "Wallpaper Limit Reached", and the home-screen widget is still banded. `metal present frames=643 vsync=394/249/5397us/11701us`; no hang.

**USB pairing prompt.** gpu74 and gpu79 lost their touch scripts to an alert. The owner identified it as iPadOS's "Trust This Computer?" prompt, raised by the bridge PC's usbmuxd. With the owner's approval, usbmuxd is masked on the bridge (`systemctl mask usbmuxd.service`; undo with `unmask`); gpu80 showed no prompt. The touch scripts never tap it.

**465 MHz** (`gta4l-gpu-fast`, owner-approved first step) `[H]`: the Wi-Fi stack's RPM vote holds VDDCX at level 416 (acknowledged in every Wi-Fi run). With that vote present the idle thread retunes GPUCC PLL1 to 930 MHz while gfx3d is parked on XO: `metal clock fast 930 MHz (gfx3d 465 MHz): pll1 mode=c0000007 l=30 alpha_u=70 cx=416` (gpu78–gpu81, about 33 s after boot), with no hang or recovery.

**Frame pacing** (`gpu80`, touch mode 5, 465 MHz) `[H]`: during the swipe loops about 100–116 frames a loop in every presentation mode. Most frame gaps are 25–50 ms (about 20–30 fps). GPU load is about 27% during the loops, the job submission takes about 0.1 ms, and the tear-free wait costs about 0.4 s a loop. The frame rate is limited on the CPU side (backboardd and NativeMetal), not by the GPU or presentation. `gpu82` profiles that CPU time (`gta4l-nm-cpuprof`).

**Wallpaper** `[H]`: the first `gta4l-dp-class-d` patch never fired. apfs.kext always reports `va_dataprotect_class` as supported and returns the inode's stored class, 0 on this volume (it drops class changes). The revised patch also maps class 0 to D on writable non-content-protected mounts and logs once; gpu80 shows `gta4l-dp-class-d: apfs class 0, reporting D` at 158 s. The background was still black during that run. In gpu77o, PosterBoard had crashed on its nil data store when the wallpaper screen opened.

**Hardware: `gpu81`** (tearing trace and strip copy, banding phases; addon `metal-addon-a3d29`) `[H]`:
- **Tearing cause confirmed:** `metal scan pipe=1 flip_ud=1`. The DPU pipe fetches the GOP framebuffer bottom to top, so a top-to-bottom copy crossed the scan wherever it started.
- **Fix:** `gta4l-fb-vsync` now copies the frame in 16 strips in fetch order, inside a start window computed from measured copy times (`metal vsync bands=16 flip=1 win=1534..2043`). Copies take 3.7–7.0 ms (about 5.1 ms on average); the job starts 35–85 µs after the kick.
- **Trace verdict:** with the GPU's always-on counter stamped at each copy's start and end, `metal scan tear torn=0/0/0 clean=754`.
- **Banding:** the widget's four flat levels (0x77/0x83/0x90/0x9d) turn green-free only in the phase that tints "other" textures (not IOSurface-backed, not mipmapped, not 8 texels or smaller). The bands are already in an offscreen render target that the compositor samples. Turnip's `ij_linear_pixel` rule (phase 5) does not change them; there is no Tier-2 descriptor use.

**`gpu82`/`gpu83`** (touch mode 5 with the driver's CPU profiler, `gta4l-nm-cpuprof`) `[H]`: no profile. In gpu82 the home gesture started in iPadOS's bottom-left corner (x 150), the screenshot gesture, and the loops stopped drawing after loop 1; the gestures now start at x 250. In gpu83 the profiler crashed backboardd as soon as it started, and every restart started it again (`metal client backboardd o17 c16`). The screen froze until the owner forced the reset. The profiler is not used on this board; `gta4l-nm-timing=1` measures commit timing with plain atomics instead. The strip copy's trace again showed `torn=0` (clean=339).

**Owner run: `gpu84`** (only the finished fixes: framebuffer-fetch barrier, asynchronous strip-copied tear-free presentation, 465 MHz, protection class D, Wi-Fi; addon `metal-addon-a3d30`, kernel `8820795f…`; no diagnostic arguments) `[H]`:
- **Tearing:** no longer noticeable.
- **Keyboard key shadows:** correct.
- **Control Center:** correct.
- **Wallpaper:** a gradient wallpaper can be chosen and is drawn; an image wallpaper cannot yet (left for later).
- **Still laggy.**
- **Home-screen widget:** still banded, now tinted by the blue wallpaper behind it. This fits a blurred-backdrop base with a separate stepped gradient on top.

**`gpu85`/`gpu86` and stopping** `[H]`:
- **gpu85 (banding round 2):** the touch script's unlock started at x 250 and did not unlock. Every window measured the lock screen, so the draw behind the widget's steps is still unidentified.
- **gpu86 (`gta4l-nm-timing=1`, timing in `commitAndWaitUntilSubmitted`):** backboardd crashed and restarted from its first frame (`o13 c12`) and presented nothing. The CPU profiler crash in gpu83 and this crash both read `CLOCK_THREAD_CPUTIME_ID` on the compositor thread. Neither instrument is used on this board.
- **Decision:** at the owner's request no further diagnostic runs were made. The planned gpu87 (passive band recorder) was stopped before flashing, and `gpu84` was written back to BOOT (post full p69 `3ecf1c3d…`, identical to its first write, 21 protected checks match).
- **Open:** the widget banding (cosmetic; a passive recorder, `gta4l-nm-band-record=1`, is built but untested on hardware) and CPU-bound lag (backboardd frames at about 20–30 fps with the GPU about 27% busy). The lag needs a CPU breakdown that does not use thread CPU clocks.

**`gpu87`** (presentation worker thread A/B, `gta4l-fb-present-thread`; commit timing, `gta4l-nm-timing`, wall clock only) `[H]`:
- **Frames per loop:** 82 and 95 with the display thread presenting (`thread=0`); 110–113 with the worker presenting (`thread=1`, one loop 153). The worker's strip copies tore.
- **Commit timing:** backboardd's commit took about 24.8 ms. Of that, 2.4 ms was the emit and submission and 22.4 ms was the wait until the submission was scheduled. 15.5 ms passed between commits.

**`gpu88`** (fence waiters woken by the GPU interrupt, `gta4l-gpu-irq-wake`, default 1; the worker runs only when frames are queued) `[H]`:
- **`thread=0`:** 123 and 121 frames a loop, torn 1 and 0. The average fence wait per loop was 7.5–7.7 ms. This is the fastest tear-free setting so far.
- **`thread=1`:** 102–111 frames a loop, torn 21–40 a loop.

**`gpu89`** (CPU-scheduler audit steps 1 and 2, [cpu-scheduling-audit.md](cpu-scheduling-audit.md)) `[H]`:
- **Changes:** slim A610 barriers on by default. The `hasDirectCaptureWrite` wait in the commit is dropped. The display swap wait sleeps on the GPU interrupt. The kernel polling threads are soft-bound to the E cluster, Wi-Fi polls less often, and the monitor reads EPSS.
- **Result:** 80–88 frames a loop with tear-free on; with it off, 117 and then 59.
- **Where the wait went:** it moved out of the commit (4.6 ms) into the display swap. 1072 of 1088 swaps waited, about 20 ms each, and 39.9 ms passed between commits. Fence waits averaged 8.5–17 ms a loop.

**`gpu90`** (`gpu89` + `gta4l-nm-cap-sync=1`) `[H]`:
- **Result:** 83–91 frames a loop. Loop 0 had only 33, because the compositor's first frames came late.
- **Where the wait went:** back into the commit (24.1 ms). One swap waited, and 19.8 ms passed between commits. Fence waits averaged 11.5–13.3 ms a loop.

**Reading of gpu88–gpu90** (gpu92 below shows the difference between runs was noise):
- **Not the cause:** neither the capture wait nor the swap wait made gpu89 slower. gpu90 puts the wait back in the commit and runs at the same rate.
- **The GPU jobs got longer:**
  - **Jobs over 8 ms:** 36% of all jobs in gpu88 (a count that includes the worker's strip jobs), 90–93% in gpu89/gpu90.
  - **GPU-busy samples per frame:** about 1.15 in gpu88's `thread=0` loops, about 1.6 in gpu89/gpu90. Every run has about 140 busy samples a loop, spread over fewer frames.
- **First suspect:** of the gpu89 changes, only the slim barriers change what the GPU executes. `gpu91` ruled them out.
- **Tearing:** every loop with tear-free on and the display thread presenting shows torn 0–1. The totals of about 230 torn come from the loops that turn tear-free off or present from the worker.
- **CPU clocks:** both clusters read their top EPSS state (`st=7/8`). The cap field decodes as 2995 MHz on the E cluster, which the Cortex-A53 cluster cannot reach, so that decode is wrong.

**`gpu91`** (`gpu90` + `gta4l-nm-slim-fbf=0`: the full A610 barriers again; same kernel and NativeMetal build) `[H]`:
- **Result:** 77–90 frames a loop (loop 0: 35). Fence waits averaged 11.9–13.3 ms a loop, and 93% of jobs were over 8 ms. This is the same as gpu90.
- **Verdict:** the slim barriers did not cause the drop and stay on.
- **Remaining candidates:** the kernel-side gpu89 changes, and whether gpu88's two loops repeat at all. `gpu92` reflashes gpu88's exact boot image (`f24fcde0…`) to check.

**`gpu92`** (gpu88's boot image again, byte for byte: `f24fcde0…`, post full p69 `ec5705bb…`) `[H]`:
- **Result:** the display-thread loops gave 43 and 77 frames; gpu88 gave 123 and 121 with the same image. The worker loops gave 81–139.
- **Verdict:** the gpu88-to-gpu89 drop was variance between runs; no gpu89 change cost frames.
- **What predicts a fast loop:** loops that repeat the same gestures differ by up to 1.8× between runs and within one run. The fast loop has the short fence waits: 139 frames with 6.1 ms, against 77–97 frames with 8.0–12.6 ms. Something below the GPU changes speed while the content stays the same.
- **Method:** frame counts from a single run cannot rank small changes. A comparison needs repeated loops in both settings, or a direct measure of what varies. `gpu93` reads the DDR clock (memory controller, read only) after every swipe and the GPU bus clocks once a loop (`gta4l-clk-measure=1`); nothing on this board votes DDR or bus bandwidth.

**`gpu93`** (`gpu90` + DDR clock readout + `gta4l-clk-measure=1`) `[H]`:
- **DDR and bus clocks are steady:**
  - **DDR:** 1555 MHz at every sample (memory-controller clock period at `0x0447d220`, read only), whether idle or animating.
  - **GPU bus branches:** `bimc_gpu_axi` and `memnoc_gfx` at 384 MHz in every loop.
  - **NoC clocks:** snoc 136–197 MHz, cnoc 57–73 MHz.
- **Verdict:** the board's missing DDR and bus votes do not limit the GPU. The loops still vary from 76 to 117 frames with these clocks unchanged.
- **Present job:** `metal scan ... copy=5421/3702/7297us back=5220us`. The scanout copy and the copy-back together take about 10.6 ms of GPU time per frame.
- **Copy rate:** one BGRA8 pixel per GPU clock (2.4 Mpx at 465 MHz = 5.16 ms), so the 2D engine's texel rate limits the copy, not DDR.
- **Next:** `gta4l-fb-wide` copies the same bytes as 8- or 16-byte integer texels, as NativeMetal widens its linear copies. `gpu94` alternates the formats loop by loop.

**`gpu96`** (Phase 0 baseline: touch mode 5 measures only the motion windows, a gesture and the 900 ms after it; GPU job time by submitter; the shadow census; the display/SMMU preflight; `gpu-timeline=1`; addon `metal-addon-a3d37`, kernel `f5971cb5…`) `[H]`:
- **Frame pacing in motion:**
  - **Intervals:** p50 46–55 ms and p95 67–96 ms in all eight loops.
  - **Share over 34 ms:** 74–80%.
  - The compositor presents about every third 60 Hz refresh.
- **GPU work per frame:**
  - **backboardd:** each job takes 19.8–26.1 ms, from the later of its submission and the previous retirement to its own retirement.
  - **Present job:** about 11 ms by the same measure, which matches its CP-stamped copies (5.1–5.6 ms scanout + 5.1–5.6 ms copy-back).
  - **Total:** about 34 ms of GPU time per presented frame, on one ring. The GPU is the limit, and the two copies are a third of it.
- **The GPU timestamps were not written:** `cp=0`. gta4l attaches its own ring (Gta4lGpuNative.cpp) and never enabled the stamps; fixed for the next run.
- **Clocks:** gfx3d measured at 465.0 MHz, `bimc_gpu_axi` at 384 MHz.
- **Shadow census (`sh`):**
  - **Imports:** one shadowed import, a 900×150 surface with a 1824-byte row pitch.
  - **Commits:** 707 retired synchronously with read-only shadows only (none for writes or shadowed presents).
  - **Wait:** those synchronous waits averaged 0 µs, so the shadow path costs nothing measurable here.
- **Display preflight:**
  - **MDSS / interrupts:** MDSS hardware `0x60030000`. MDP `INTR_EN` is 0 and `INTR_STATUS` shows INTF_1 VSYNC (bit 27) pending, so a hardware vsync interrupt is available.
  - **SMMU path:** the display's stream match (SMR4, `0x80020420`: SID 0x420, mask 2) goes to context bank 3. Its `CBAR` is `0x1f000` (stage 1, stage 2 bypass) and its `SCTLR` is `0xe0` (translation off): the DPU fetches physical addresses.
  - **Free SMMU resources:** 44 of 50 stream-match entries and 43 of 48 context banks are free.

**`gpu97`** (the GPU timestamps on gta4l's own ring; the copy-back off in alternate loops, `gta4l-fb-noback-ab=1`) `[H]`:
- **Timestamps:** every job is timed by the CP now (`ring timeline stamps on`). backboardd's job runs 19.7–24.5 ms of GPU time, the present job 10.2–11.0 ms with the copy-back and 5.3–5.6 ms without.
- **Pacing:** the p50 interval is 41–54 ms without the copy-back and 50–55 ms with it. The copy runs while backboardd works on the CPU, so it does not hold frames back.

**`gpu98`** (the deferred swap, `gta4l-fb-defer=1`, alternating with the old wait; NativeMetal's capture wait off) `[H]`:
- **What changes:** the swap call returns while backboardd's GPU work runs, and a worker sleeps on the GPU interrupt and kicks the display queue.
- **Pacing:** p50 45.5–51.6 ms with the deferred swap, 47.7–59.8 ms without, so the overlap gains about 10%. The scan model also shows 10–21 torn refreshes a loop in the deferred loops: the worker's kick lands outside the tear-free window. It stays off by default.
- **The telling loop:** loop 0 had a lighter backboardd job (15.8 ms) and reached a p50 of 26.6 ms, every second refresh. The frame interval follows backboardd's GPU job.

**`gpu99`** (465 and 600 MHz alternating loop by loop, the owner's approved A/B; gfx3d measured through the debug mux) `[H]`:
- **Clock:** 465.0 and 600.0 MHz measured mid-gesture, as selected.
- **backboardd's job:** 18.2–21.5 ms at 465 MHz, 17.9–21.6 ms at 600 MHz. The copies are unchanged too (about 5.4 + 5.3 ms).
- **Pacing:** p50 47.5–52.1 ms at both clocks.
- **Verdict:** a 29% faster core leaves the job's length unchanged, so the job is limited by memory traffic, not by shaders. On A610 NativeMetal renders every pass in system memory, so each blended layer, blur level and translucent surface is a DRAM read-modify-write. The remaining lever for the job itself is tiled (GMEM) rendering, which keeps the blending on chip. The 600 MHz clock stays off by default.

**`gpu100`–`gpu103`: tiled (GMEM) rendering on the A610** (`gta4l-nm-gmem=1`, default off) `[H]`:
- **gpu100 pass census:** backboardd draws about 12 passes a frame, about 3 of them full screen with 18 draws each. 98% of those load their colour first. GMEM candidates (>= 4 draws over >= 256 Kpx) are 77% of all pixels rendered.
- **Implementation (NativeMetal, host-verified):**
  - **Planner:** an A610 profile (Mesa GPUId(610): 128 KiB of tile GMEM below the 4 KiB colour CCU, tiles aligned to 32×16, at most 1024×1024).
  - **Register sequences:** the A740 GMEM sequences now emit the A6XX register variants, with the A610 sysmem path's register choices, and Mesa's A6XX events.
  - **CCU and LRZ:** RB_CCU_CNTL in its GMEM layout and back to sysmem after the pass, LRZ writes forced off, and a blit-cache clean (`PC_CCU_RESOLVE_TS`) at the end of the pass.
  - **Draw body:** outlined to an IB2 (the Rust layer already supports it), so each tile calls the body once.
  - **Framebuffer fetch:** reads GMEM (`TILE6_2` at `0x100000`) behind an on-chip barrier.
  - **Gate and tests:** the A740-tuned sysmem demotions do not apply to the A610. The pm4 suite gains four A610 GMEM cases: load, clear, full screen and full screen with framebuffer fetch.
- **gpu101 (GMEM without framebuffer-fetch passes):**
  - **Rendering and stability:** correct (screenshots of Control Center, search with the keyboard, dock, widgets), and stable (no fault, all jobs retired).
  - **Coverage:** only 130 of 2,701 candidates qualified.
  - **gpu102's reason census:** 95% (2,715) were excluded for framebuffer fetch.
- **gpu103 (with framebuffer fetch):** all 1,890 candidates render in GMEM.
  - **Slower:** backboardd's GPU job takes 39–61 ms (22 ms in sysmem, gpu100), and the motion p50 is 80–97 ms (one loop: 22 ms and 35 ms).
  - **Faults:** 44 GPU VM faults (no recovery). The log keeps no addresses; framebuffer-fetch reads beyond the GMEM window in later tiles are the first suspect.
- **Verdict:** without hardware binning each tile replays the whole pass: 18 draws in each of 76 tiles, each fetching draw behind a WFI barrier in every tile. GMEM stays off by default. To pay off, it needs VSC binning (draws culled per tile), and the faults need their addresses logged.

**`gpu104`: GMEM with VSC hardware binning** (`gta4l-nm-gmem=1`, default off) `[H]`:
- **Implementation (NativeMetal, host-verified):**
  - **Binning pass:** one RM6_BIN_VISIBILITY pass per GMEM pass, run between `VSC_BINNING_START` and `VSC_BINNING_END` events.
  - **VSC setup:** the A6XX VSC registers (`VSC_SIZE_BASE`, `VSC_PIPE_DATA_PRIM_BASE` and `VSC_PIPE_DATA_DRAW_BASE` through PKT4; no A7XX pseudo registers) and 16 pipe configs.
  - **Per-tile culling:** `CP_SET_BIN_DATA5` per tile, so the body skips draws that miss the tile.
  - **Tests:** the pm4 suite adds a full-screen + framebuffer fetch + VSC case (76 tiles, 77 body calls).
- **Fault logging:** the kernel now logs the Adreno context bank's FSR/FAR/FSYNR (`metal cbfault`).
- **Coverage:** all candidates render in GMEM (`ps`: 2,038 of 2,038 emitted, no rejections). Rendering faults are 46 in total, as in gpu103, so binning did not cause them.
- **Fault address:** `fsr=80000002 far=0x113000 fsynr=3`, a translation fault on a read at GMEM offset `0x13000`. The UCHE GMEM range is programmed, so the read came from a unit that skips UCHE (CP or VSC), not from a framebuffer-fetch texture read. It is not yet attributed.
- **Still slower:**
  - **backboardd's GPU job:** 34.5–50.1 ms (39–61 ms without binning; 22 ms in sysmem, gpu100).
  - **Motion pacing:** p50 70–93 ms, p95 115–154 ms.
- **Verdict:** binning removes the replay cost, but the A610's 128 KiB GMEM still loses to sysmem on this UI.
  - **Tile count:** a 1200×2000 RGBA8 pass needs 76 tiles of 64×512.
  - **Memory traffic:** 98% of the passes load their colour, so each tile reads and writes its whole area through GMEM. That is the same traffic as sysmem blending, plus per-tile restore, resolve and state cost. Blending over a few layers does not save enough DRAM traffic to cover it.
  - **Decision:** GMEM stays off by default. The remaining levers are fewer and smaller passes (blur and translucency) and the display path, not the tiling mode.

**`gpu105`: display page flip** (`gta4l-fb-flip=1`, default off; sysmem rendering, `gta4l-nm-cap-sync=1`) `[H]`:
- **Bring-up:** the display's stream reaches context bank 3 (one stream, `cbar=0001f000`, `cba2r=1`, so the AArch64 format). The bank took the table (`present flip on: va64=1 sctlr=00000027 fsr=0`), and the identity map kept the GOP framebuffer on screen with no fault.
- **Flips:**
  - **Count:** 1,027 frames, all flipped, from two surface windows (`maps=2/0`), each latched at a frame start.
  - **Latch wait:** 8.3 ms on average (17.1 ms at most), half a refresh as expected.
  - **Failures:** no latch timeout, no SMMU fault and no fallback. The screenshots (read from the surface on screen) show the home screen, search and the keyboard correctly.
- **GPU time:** the present job is the copy-back alone, 5.3–5.8 ms (10.3–11.3 ms with the scanout copy, gpu104). backboardd's job is 17.4–26.5 ms. Zero GPU VM faults.
- **Pacing unchanged:** the motion p50 is 46–61 ms (gpu100: 50–58 ms).
- **Why:** backboardd's commit is 27.6 ms. 3.9 ms of it is emit and submission, and 23.7 ms is the capture wait (`gta4l-nm-cap-sync=1`) for its own GPU work. The compositor stays serialised on its GPU job, so less presentation work does not shorten the frame. gpu106 runs the flip without the capture wait and with the deferred swap, alternating loop by loop (a flip cannot tear, so the deferred swap's gpu98 tearing no longer applies).

**`gpu106`: flip without the capture wait, deferred swap A/B** (`gta4l-fb-flip=1 gta4l-nm-cap-sync=0 gta4l-fb-defer=1 gta4l-fb-defer-ab=1`) `[H]`:
- **Stability:** 1,146 frames flipped (three surface windows), no latch timeout, no SMMU fault and zero GPU VM faults. Nothing went to the CPU.
- **Commit timing:** backboardd's commit falls to 9.3–10.0 ms (1.2–1.6 ms to submission, then 8 ms to scheduled), and 26–34 ms pass between commits. Of 1,140 swaps, 1,131 found the GPU busy and waited 17.8 ms on average.
- **Pacing:** loops with the deferred swap (0, 2, 4, 6) have a p50 of 38.5, 44.2, 49.9 and 52.0 ms; loops without it (1, 3, 5, 7) 60.2, 51.5, 45.7 and 44.7 ms. 43–78 frames a loop (gpu105: 54–72), 1,146 frames in all (gpu105: 1,027). The flip removed the deferred swap's tearing, and the gain is small.
- **What bounds the frame now:**
  - **The chain:** backboardd's CPU work (about 10 ms), its GPU job (19–26 ms), the wait for the next frame start (8.6 ms on average) and the copy-back (5.3–6.1 ms) run one after another.
  - **Why it cannot overlap:** with two surfaces, the compositor cannot start a frame until the other surface is off screen and copied back.
  - **The sum:** about 45 ms, three refreshes, which matches the p50.
  - **Remaining levers:** the copy-back (Phase 1.4) and backboardd's own GPU job.

**Phase 1.4: why the compositor needs the copy-back, and a damage-limited copy-back** (host only; static analysis of the 22H390 dyld cache's QuartzCore and IOMobileFramebuffer and of the kernel's `IOMobileFramebufferLegacy`; no hardware run yet) `[S]`:
- **How QuartzCore picks what to redraw** (`CA::WindowServer::IOMFBDisplay`, cache addresses):
  - **Buffers:** a list at display `+0x65c0` of 0x88-byte buffers: `+0x08` pin count, `+0x10` damage shape, `+0x20` surface (`create_buffer` 0x1843db578). A page (`+0x64c8`, 0x30 bytes each; current index `+0x6478`, shown `+0x647c`, count `+0x6480`) pins one buffer while its swap is in flight. `can_update_` (0x18435f8c0) unpins it once `IOMobileFramebufferSwapWait` reports that swap complete.
  - **Damage:** `Update::added_all_contexts` (0x18438777c) clips the frame's new damage to the display and keeps a copy in `Update+0x18`. `begin_update` (0x184396884) unions the damage into every buffer's shape. `allocate_buffer` (0x184394bbc) takes the unpinned buffer with the smallest damage, and `begin_update` (0x184396bd8) makes that buffer's accumulated damage the redraw shape.
  - **Reset:** `finish_update` (0x1843c6e78) empties the rendered buffer's shape, keeping this frame's damage only when `needs_overdrive`. A null shape means a full redraw, which is what a new or reallocated surface gets (`current_page_surface` 0x184397f34).
  - **Fast path:** reusing the shown buffer in place (0x1843966f8) happens only for empty damage (heap shape `+4 == 6` or tagged `1`).
- **What this rules out:** the redraw is the buffer's own age, whatever the retire timing, the swap queue depth or the number of surfaces. Synchronous retirement in `kickOnce` only changes which buffer is free. The only display property in the path is `Display::full_frame_required` (vtable `+0x50`, returns 0). So the §1.4 hypotheses (queue depth 1, a missing IOMFB property) are not the cause, and VSync-paced retirement alone will not remove the copy-back.
- **What can still leave a region stale** (open; a hardware run has to decide):
  1. **Flag `0x100000`:** an update with this flag in `Update+0x10c` adds its damage only to the buffer being drawn (0x184396880/0x1843968c8). That leaves one surface stale in exactly the gpu62 pattern (tile 76 kept a separate version in each surface for 25 frames). No setter of the flag was found statically.
  2. **Unfinished GPU work:** QuartzCore fences each layer's GPU work for the display with `IOMobileFramebufferSwapSetEventWait` (`swap_set_layer` 0x1843c4678; user request `+0x2a8 + 4·layer` event, `+0x50 + 8·layer` value). The gta4l display ignores it and uses `gta4l_gpu_swap_wait` over the work already submitted, so a frame whose command buffer reaches the ring after the swap is copied before it is drawn.
- **The dirty rectangle:** after `swap_set_layer`, `finish_update` passes the bounds of `Update+0x18` (the frame's own damage, scaled to the framebuffer) to `IOMobileFramebufferSwapDirtyRegion` (0x1843c7c4c; string `CADisplayIOMFB: swap_dirty_region returned error`).
  - **Userspace:** the library (0x1b7059d4c) writes x, y, w, h as int32 at user request `+0x298` and a 1 at `+0x2cc`. `SwapEnd` sends the 0x514-byte request `fb+0x18` as selector 5.
  - **Kernel:** `swap_submit` (0xfffffff004c20588) copies the rectangle to the kernel request at `+0x1a1` (packed) and the byte to `+0x228`. This is the same object `kickOnce` reads (`+0x318` updated, `+0xa48` surfaces).
- **The fallback, behind `gta4l-fb-damage` (default 0):**
  - **Why the cut is exact:** the copy-back target is the previous swap's source, so it holds exactly the previous frame, and so does the GOP framebuffer. QuartzCore's rectangle bounds the change since its previous frame. So copying the union of this swap's and the previous swap's rectangles is exact for consecutive swaps, and the previous rectangle gives one frame of slack.
  - **When the whole frame is copied:** every swap `validateSwap` sees takes a sequence number. A gap (a rejected or cancelled swap), a blank or scaled swap, a swap without a rectangle and `gta4l-fb-damage-full=N` copy the whole frame.
  - **The CPU path:** `gta4lCopyRect` writes the rectangle, and `copyBackFinish` cleans only its rows.
  - **The A610 path:** `gta4l_gpu_present_rects` and `presentCut` cut `copies[1]` in `presentLocked` (plain, present-thread and synchronous flip paths) and `a.back` in `flipAsyncLocked` with `gta4l_present_copy_rect` (16-pixel columns, 64-byte bases). `gta4l-fb-damage=2` also cuts the scanout copy in the plain job without scan timing.
  - **Diagnostics:** `gta4l-fb-damage-log=N` logs the raw request fields (also with the mode off). `gta4l-fb-damage-check=1` checks the rectangle's premise before the copy-back: outside it the frame must equal the previous one.
- **Host:** `test-gta4l-gpu-present.c` covers the cut (alignment, clipping, wide texels, refusals) and passes with 66,637 checks. `test-gta4l-gpu.py` and `test-gta4l-boot-args.py` pass. The generated `LegacyDisplay.cpp` compiles `-fsyntax-only` with the kernel's IOKit flags.
- **Next hardware run:**
  1. **Logs:** run with `gta4l-fb-damage-log=300 gta4l-frame-audit=1` to see whether the rectangles are framebuffer pixels and cover the motion.
  2. **CPU path:** run `gta4l-fb-damage=1 gta4l-fb-damage-check=1` without `gta4l-fb-gpu`. `bad=0` confirms the premise and `flip_frames` should stay at the copy-back's level.
  3. **A610 path:** run `gta4l-fb-damage=1` with `gta4l-fb-gpu` and compare the present job's time.
  4. **If the check fails:** a non-zero `bad` with stale tiles inside the old rectangles points to cause 2 (unfinished GPU work), not to the rectangle.

**`gpu107`: the display stack together** (`gpu106` + `gta4l-dpu-vsync=1 gta4l-fb-flip-async=1 gta4l-fb-damage=1 gta4l-fb-damage-log=300 gta4l-irq-affinity=1`) `[H]`:
- **Interrupts:**
  - **GPU SPI 177:** routed to cpu4 (`router=100`).
  - **MDSS SPI 186:** attached with only INTF_1's VSYNC enabled (`en=08000000`), also routed to cpu4. It gave 28,833 interrupts with gaps of 16.7–18 ms, one other interrupt and one DSI one, and no storm.
- **Asynchronous flip:** 1,383 frames, no fault, timeout, failure or fallback.
  - **Who armed the flips:** 1,248 from the GPU interrupt, 126 immediately, 5 at vsync, 4 by the worker.
  - **Superseded swaps:** 576.
  - **Swap to on-screen:** 20.6 ms on average, 91.7 ms at most.
  - **Swap call:** `metal present call=94us`, against 8.6–12.5 ms before.
- **Damage-limited copy-back:** 1,279 of 1,280 swaps cut to the dirty rectangles (65–87% of the frame copied, one full copy). The present job is 3.0–5.3 ms.
- **Commit timing:** 7.5–8.6 ms.
- **Pacing:**
  - **p50:** 24–34 ms, about two refreshes (gpu106: 38–60 ms; gpu100: 50–58 ms).
  - **Frames a loop:** 74–97 after the first (gpu106: 43–78).
  - **GPU busy:** about 55% of samples.
  - **Tail:** p95 and the maximum grew (115–165 ms, up to 0.8 s), because the faster gesture animations end inside the 900 ms window, so the idle gaps that follow count as frame gaps.
- **Screenshots:** Control Center, search with the keyboard and the App Library render correctly. Zero GPU VM faults.

**`gpu108`–`gpu110`: shadow-async, UBWC and run-to-run spread** (`gpu107`'s display stack in all three) `[H]`:
- **gpu108** (bundle `a3d43`, `gta4l-nm-shadow-async=1 gta4l-nm-ubwc=1`):
  - **Pacing:** p50 36–52 ms, commit 11.6–12.4 ms.
  - **Shadow counters:** `sa s693 a0 i0 k91 u7 f594 w0/0`. No commit qualified for the asynchronous shadow retire. 594 commits re-uploaded a shadow because the same surface also has a direct alias (`hasDirectAlias`), which is a per-frame CPU copy still to look at.
  - **UBWC:** applied (`ubwc1 n68 376x124 f80`), no refusal, no fault.
- **gpu109** (UBWC alone):
  - **Pacing:** p50 34–48 ms.
  - **backboardd's job:** 16.6–25.5 ms, the same as without UBWC.
  - **UBWC coverage:** only small private targets qualified (`ubwc1 n39 124x204`).
- **gpu110** (gpu107 repeated, bundle `a3d42`): p50 31–47 ms, commit 11.1–13.1 ms.
- **Reading:**
  - **gpu107 was a lucky run:** its script ended on the App Library, a lighter screen. With the display stack, the motion p50 is 31–48 ms against 50–58 ms in gpu100.
  - **The NativeMetal switches:** neither changed backboardd's GPU job measurably.
  - **The remaining serialisation:** the GPU is busy in about 55% of samples. backboardd's commit spends 9–12 ms waiting to be scheduled. Every frame alternates between the render server and the kernel's copy-back client, and each switch is a CPU drain of the GPU in table mode 1, so the next commit cannot reach the ring while the previous frame runs. gpu111 tests the CP table switch (`gta4l-gpu-ttbr-cp=1`).

**`gpu111`: CP page-table switch** (`gpu110` + `gta4l-gpu-ttbr-cp=1`) `[H]`:
- **Bring-up:** TrustZone granted the SMMU aperture (`tz smmu-aperture … ok=1`, `ttbr-cp aperture=1 x0=0x0`), and Publish's proof switch passed (`ttbr-cp mode=2 check=0x0`, FSR unchanged).
- **During the run:** `metal ksub … tbl=2650/1/2`, so 2,650 switches by the CP and one by the CPU. Zero VM faults and no restart.
- **Pacing:** 79–115 frames a loop (gpu110: 70–86). The p50 over loops 1–7 averages 39.4 ms (gpu110: 42.4 ms), and the time between commits fell to 17.5 ms. On by default from here.

**`gpu112`: Phase 5 on hardware** (`gpu111` + `gta4l-emmc-irq=1 gta4l-log=1 gta4l-gpu-idle-ondemand=1 gta4l-gpu-thermal=1`) `[H]`:
- **eMMC interrupts:** attached to INTID 380. 648,023 interrupts for 649,831 waits, 10 lost slices, interrupt mode never switched off, and nothing polled. The boot, Data and the run were normal; the error-line count is the same as gpu110/gpu111.
- **Idle thread:** parks on demand (79 parks).
- **GPU temperature:** read from TSENS sensor 15, 48–57 °C during the swipes (465 MHz, so log only).
- **Pacing:** p50 37–47 ms, 77–92 frames a loop, GPU busy in about 57% of samples, as in gpu111.
- **Where the frame time is now:** backboardd's own GPU job (19–28 ms a frame), plus the refresh it waits for. The presentation path adds about 0.1 ms on the swap and a 3–4 ms dirty-rectangle copy-back.

**`gpu116`** (kernel `50cba012…`, bundle `a3d45`; gpu115's arguments with `gta4l-fb-damage-hist=2 gta4l-fb-flip-back-wait=2 gta4l-nm-shadow-alias=2 gta4l-nm-pb=1 gta4l-nm-batch=2`, damage check and frame audit on; started by a second agent session) `[H]`:
- **NativeMetal submission:**
  - **Commit:** 5.1–5.5 ms (gpu115: 9.5 ms), 83–92 µs after the queue call.
  - **Shadow preparation:** `p2 r15/50/5030`, so 50 µs, down from 3.1 ms.
  - **Forced uploads:** `sa … f1`, down from 321–379, so the cached host-import identity (`alias=2`) removes them.
  - **Remaining submit time:** 5.0 ms, of which `bs`: emission 1.86 ms, cache clean 1.58 ms, preparation 1.39 ms, kernel submit 0.45 ms.
- **Diagnostics cost:** the post-latch verify takes 16.0 ms on average (63 ms at most): 13.8 ms for the damage check and 2.7 ms for the frame audit. It delays the swap retire and the compositor's next frame. gpu113–gpu115 ran with both on, so their pacing included this cost.
- **Early copy-back release:** `bw=2 early=113 late=0 ordered=111`.
- **Damage check:** still 35/761 mismatches with `hist=2` (no `dmg-dbg` detail in this run).
- **GPU hang at fence 241:** after 115 async flips, `[adreno recovery] hang #1 … reason=0`, no SMMU fault. Restart #1 completed, but the zap resume failed (`status=-3145801`). The present path saw the recovery during its copy-back job and turned GPU presentation off (`dead=1`), so the rest of the run was CPU-presented and its pacing numbers do not count. New in this run, and the suspects for the hang: the early copy-back release, the verify outside the presentation lock, the batched preparation, the clean merge and the damage history.

**`gpu117`** (gpu116's build; `gta4l-fb-damage-hist=2 gta4l-nm-shadow-alias=2 gta4l-nm-pb=1 gta4l-nm-batch=2`, copy-back wait 1, damage check and frame audit off) `[H]`:
- **Stability:** 1,262 async flips, no GPU hang, zero VM faults, no fallback. `exact=1262/0`.
- **Latch intervals over loops 1–7:** 17 at one refresh, 70 at two, 87 at three, 20 at four, 5 at five or more (gpu115: 0/49/117/27). The loop p50 is 50 ms in six loops and 33 ms in one.
- **GPU per frame during motion:** backboardd's job 22.6–30.4 ms plus a 3.2–4.9 ms copy-back, about 31 ms in all, close to two refreshes.
- **Copy-back wait:** the swap retires 10.5 ms after the copy-back is submitted (`sr` mean, 58 ms at most), because the copy waits in the ring behind the compositor's job. That is serial time before the compositor's next frame.
- **Commit timing:** 6.6 ms. `bs`: emission 2.66 ms, clean 1.63 ms, preparation 1.25 ms. `sa … f1`.
- gpu118 repeats this with the early copy-back release (`gta4l-fb-flip-back-wait=2`), to see whether gpu116's hang reproduces without the verify hook.

**`gpu118`** (gpu117 + `gta4l-fb-flip-back-wait=2`, the early copy-back release; no damage check or frame audit) `[H]`:
- **Stability:** 1,653 async flips, no GPU hang, zero VM faults, no fallback. `bw=2 early=1652 late=0 ordered=1650`. So gpu116's hang does not reproduce with the early release alone.
- **Swap retire:** 165 µs after the copy-back submit (gpu117: 10.5 ms).
- **Latch intervals over loops 1–7:** 36 at one refresh, 165 at two, 64 at three, 4 at four or five, 1 longer. **The p50 is 33.3 ms in every loop** (gpu117: 50 ms), with 86–112 new frames a loop (gpu117: 68–80).
- **GPU per frame during motion:** backboardd's job 23.8–29.3 ms plus a 3.7–4.7 ms copy-back, about 31 ms. The display path is now bounded by GPU time. Beating two refreshes needs a cheaper compositor job or no copy-back.
- **Commit:** 6.6 ms. `bs` emission 0.77 ms, clean 1.63 ms, `j1` (one merged clean span).

**`gpu119`** (gpu118 + `gta4l-fb-damage-check=1 gta4l-frame-audit=1 gta4l-fb-dmg-dbg=1`, without `gta4l-nm-pt2`, 681-byte line) `[H]`:
- **Stability:** 1,197 async flips, no GPU hang with the verify hook and the early release together, zero VM faults. gpu116's hang has not reproduced in gpu117–gpu119.
- **Damage check:** `dmgdbg sum checks=1024 bad=40 rgb=40 alpha_only=0 same=22`, and the frame audit has `flip_frames=76`. Stale pixels outside the copied rectangle are real RGB differences.
- **Where they recur** (`dmgdbg` RGB tile masks, printed as the 16 bits of tiles 64–79 then tiles 0–63, bit `ty * 8 + tx` on the 8x10 grid; the same spots as gpu113–gpu116, and on gpu119's home-screen screenshots they are app icons):
  - `10000000000000000000` (18 lines): tile 76, bottom row, column 4, the dock's Settings icon (first pixels (614,1896), (652,1912); gpu115 also (462,1928), the dock's Safari icon);
  - `…0050` (10 lines): tiles 4 and 6, top row, the Settings and App Store icons (first pixels (685,160), (916,176));
  - `…4040404040` (10 lines): column 6, rows 0–4, the right-hand icon column with its labels, persisting for 10+ checks (f=333–343) with a constant row count;
  - every failing line has RGB tiles; the all-zero masks are the alpha field (`atiles=`).
- **Surfaces:** three rotate, and 876 swaps were superseded..

**gpu119 analysis and fixes** (host only: `gpu113`–`gpu119` logs, the display generator and Gta4lGpuNative.cpp; no hardware run) `[S]`:
- **The checker compares the right pair at the right moment.**
  - `src` is the latched surface: its fences retired before the flip was armed, and `r0` confirms the write has finished. `dst` is the previous swap's surface, which the display holds until `done()`. The previous copy-back retired before the hook ran.
  - `w1` on both surfaces is expected: each one has been rendered after its last copy-back into it.
  - In the stable phase the same pair of surfaces passes every time (df78 against edc1) while the other two pairs fail with an identical row count (26). A race would not repeat that exactly.
- **The history is not the cause.**
  - The same pixels fail with `hist=1` (gpu113–gpu115) and `hist=2` (gpu116, gpu119), with the back wait at 1 (gpu113–gpu115) and at 2 (gpu119).
  - Superseded swaps are still flipped and committed in order (`gap=1`).
  - A cell model (QuartzCore's buffer-age redraw, three surfaces, async pinning, the hist=2 history, copy-back and the check) gives zero failures with complete damage, over 40 runs of 600 frames.
  - If QuartzCore redrew only each frame's own damage, the model fails about every second check, against gpu119's 40/1024. So QuartzCore redraws by buffer age, as Phase 1.4 found statically.
- **Cause: pixel changes no reported rectangle covers.**
  - Under buffer-age redraw the copy-back is redundant wherever the damage is complete. A surface can only diverge when a region changes without damage and one surface redraws it (from older pending damage) while the others keep the old pixels.
  - After that, no rectangle ever names the region, so no copy-back based on rectangles reaches it. The model reproduces gpu119's pattern: one surface odd, the other two equal, the failures persisting until the region is damaged again.
  - Whether QuartzCore omits the damage or NativeMetal renders the icon differently on a redraw (for example a stale texture read) cannot be told from the display side.
  - The spots are home-screen icons, not the status bar or home indicator, so no fixed band applies.
- **Mitigation: none in the default path; `gta4l-fb-damage-full=N` as a run argument.** In the model a whole copy every N swaps makes the three surfaces agree: every run with N=8, with the last failure about 19 frames after the change on average (12 with N=4, 59 with N=30). In about 58% of runs they settle on the old pixels, because a copy-back can make surfaces agree but cannot recover pixels that were never reported. Estimated cost at `copied_pct=80`: one extra fifth of a whole copy every N frames, about 0.1 ms a frame at N=8.
- **gpu116's hang was not the copy-back's, but the present path blamed itself.**
  - Copy fence 240 had retired (`r0=240/240` at 336.669 s) before fence 241 hung (336.775 s, no SMMU fault).
  - With `gta4l-fb-flip-back-wait=2` the copy stays pending until the next flip's finish. That retire compared the recovery count and turned GPU presentation off for good. The GPU itself carried on (`r0=335/335` at t=20).
  - Nothing links the hang to the verify hook running without the lock: the flip stays latched, every other slot user drains first, the hook only reads write-combined CPU mappings and nothing submits meanwhile.
  - The WidgetRenderer open and close just before the hang also happens in gpu117–gpu119. Those runs made 4,112 flips without a hang, gpu119 with the hook and the early release together.
- **Fix (Gta4lGpuNative.cpp):**
  - The GPU and vsync interrupts note when the pending copy-back retired on ring 0 with no recovery since it was submitted (`presentBackSettle`; the count is read after the fences, so a fence forced past by a restart never counts as clean).
  - A recovery found after that keeps the path on and counts `fr=` in `metal flip post`. The flip that finds it reports ok 2, so the display copies whole frames until its damage history is rebuilt.
  - A hang in the copy itself still turns the path off.
- **Fix (display):** after `cancelSwapsAfterTimeout`, `kickOnce` no longer takes the next swap while a flip is still in flight. Taking it would run `damageRects` and overwrite `damageNow`, which that flip's `finishAsyncFlip` then commits against the earlier surface.
- **Diagnostic (display, `gta4l-fb-dmg-dbg=1`):** each failing check also logs its own rectangle, both surfaces' redraw shapes from the reported rectangles, and the failing tiles inside each shape (`in=`) or outside both (`out=`); `dmgdbg sum` adds `redrawn_src=`, `redrawn_dst=`, `unreached=`. At the onset of a divergence (`same=0`), tiles in `in=` show a redraw with unreported new pixels; tiles only in `out=` would point back at the history.
- **Host:**
  - `test-gta4l-gpu.py` (new static rules for the above, ASan/UBSan) and `test-gta4l-boot-args.py` pass. `test-gta4l-gpu-present.c` passes, plain and with ASan/UBSan (66,676 checks).
  - Gta4lGpuNative.cpp compiles `-fsyntax-only -Werror` with the recorded kernel C++ flags and the NativeAdreno includes.
  - The generated `LegacyDisplay.cpp` compiles `-fsyntax-only` with the IOKit flags and `-Werror=format`.
- **Next hardware run:** gpu118's arguments plus `gta4l-fb-damage-check=1 gta4l-fb-dmg-dbg=1 gta4l-frame-audit=1`, then the same plus `gta4l-fb-damage-full=8`.
  - Expect `fr=0` and no `dead=1` unless a recovery hits the copy itself.
  - The first failing check of each episode (`same=0`) should carry the icon tiles in `in=`.
  - With `damage-full=8`, `dmgdbg` episodes and `GTA4L-FA flip` runs on the icon tiles should end within a few dozen frames.

**`gpu120`–`gpu121`: no copy-back** (gpu118's arguments + `gta4l-fb-copyback=0`; gpu120 also `gta4l-frame-audit=1`) `[H]`:
- **Stability:** gpu120 made 1,560 flips and gpu121 1,893, with no hang, VM fault or fallback in either.
- **Correctness (gpu120 against gpu119, frame audit):**
  - **Flip rate:** about the same: 86 flip lines by frame 1024 (gpu119: 76) and 120 by frame 1536.
  - **Sustained flips** (the same tile on three or more consecutive frames): 7 runs, the longest 9 frames, against 2 runs of at most 3 frames with the damage-limited copy-back. Five of the seven are in the first 90 frames (unlock), and the others come at frames 636 and 1422.
  - **Host analysis of gpu113–gpu119:** some icon pixels change with no dirty rectangle covering them. CoreAnimation either leaves out that damage, or NativeMetal renders the same icon differently on a redraw. Without a copy-back, each of the three surfaces can keep its own version of such a region until it is redrawn.
- **Speed:**
  - **gpu121 against gpu118** (neither with diagnostics):
    - **Latch intervals over loops 1–7:** 144 at one refresh, 206 at two, 23 at three, 8 longer (gpu118: 36/165/64/5). The mean is 1.74 refreshes (gpu118: 2.16), 92% are within two refreshes (gpu118: 74%), and there were 854 new frames (gpu118: 685).
    - **backboardd's job:** 24.9 ms (gpu118: 27.3 ms).
  - **gpu120 with the audit:** mean 2.21 refreshes, backboardd's job 27.7 ms. The 3.3 ms audit runs before the swap retires.
  - **Reading:** the copy-back costs 4.3 ms of GPU time a frame, about 14% of the ~31.5 ms total, and nothing else measurable (backboardd's job is not faster without it in gpu120). gpu121's larger gain is from one run and needs a repeat, given the spread seen between gpu107 and gpu110.
- **Screenshots:** gpu121's Control Center screenshot shows one dark row across the connectivity module. A screenshot reads the shown surface over several seconds while frames keep flipping, so this may be the screenshot, not the panel.

**`gpu122`–`gpu129`: a hang from the touch-mode-6 refactor** `[H]`:
- **Symptom:** every run with the touch-mode-6/7 kernel stopped logging 1–3 s after the first touch loop's report.
  - **The runs:** gpu122 (mode 6) and gpu123–gpu128 (mode 5).
  - **Configurations ruled out:** with and without `gta4l-nm-pass-prof=2`, with and without `gta4l-nm-ac=1`, with page flip off (gpu126), and with the older bundle `a3d45` (gpu128).
  - **What followed:** the tablet either reset into TWRP or froze (gpu128, where the owner forced the return). No panic screen or panic text appeared, even with the new eMMC panic capture (gpu127).
- **Cause:** the refactor that moved touch mode 5's loop into a shared `TouchLoop` helper for modes 6/7. gpu129 rebuilt the kernel from the source just before that refactor, with the damage-history fixes and panic capture kept. It ran all eight touch-mode-5 loops with bundle `a3d46` (p50 33.3 ms, 96–117 new frames a loop).
- **Branch:** the refactor is kept on the local branch `wip/touch-mode6` until it is fixed.

**`gpu130`–`gpu132`: pass profiler and the framebuffer-fetch barrier test** (gpu129's kernel and configuration, bundle `a3d46`) `[H]`:
- **Profiler (gpu130, gpu131; `gta4l-nm-pass-prof=2 gta4l-nm-ac=1`):**
  - **Top group:** a full-screen system-memory composite pass (class `M`) with framebuffer fetch, at about 15–16 ms per profiled instance (`pp#1 … SM2441ms n156 1200x2000 s100 f9.0 w10.8 c11.8`).
  - **What printed:** only that one group line, because NativeMetal sends profiler lines only while backboardd commits. The class and chain lines never printed, so blur is not attributed.
  - **Caveat:** the profiler inserts idle-waits around what it times.
  - **Shader cache:** no compile activity in the window (`ac … c0/0ms`).
- **gpu132 (`gta4l-nm-fbf-rect=1` alone, profiler off), against gpu129:**
  - **backboardd's job:** 23.8 ms (loops 2–7: 21.3–23.6 ms) against 22.8 ms (20.9–23.2 ms).
  - **New frames:** 759 against 760, a mean of 2.07 refreshes against 2.03.
  - **Stability:** no hang, zero VM faults.
  - **Rendering:** Control Center and the keyboard screenshots match gpu129.
  - **Reading:** no gain beyond run-to-run spread. Whether the switch removed many barriers in this workload is not measured (no `pp sv` line without the profiler).
- `metal measure` reports an all-black frame in gpu129 and gpu132 alike: it reads the GOP framebuffer, which page flip no longer updates.

**`gpu133`: the full pass-profiler rotation over 15 minutes of touch loops** (kernel `cd2e1c3`, bundle `a3d47`) `[H]`:
- **Configuration:** gpu131's arguments without `gta4l-nm-ac=1` and `gta4l-nm-pt2=1`, plus `gta4l-nm-pp-fast=1` and `gta4l-touch-loops=60`. All 60 touch-mode-5 loops ran (script 260–1136 s), and the tablet returned to TWRP on its own at 1260 s. No GPU hang and no VM fault.
- **What printed:** 27 bursts, one every 30 s, each the whole rotation (header, top groups, class, chain, savings and repeat lines), 445 lines in all. Some lines are glued to userland console text on the same log line, so the parser finds `GTA4L-NM` anywhere in a line.
- **backboardd's GPU frame (steady from the second burst to the last, 12,639 sampled batches):**
  - **Whole batch:** 18.4–18.9 ms on average (`tot`). Untimed baseline batches take 18.4 ms (`b0`), so the profiler's own idle-waits add little to this figure.
  - **By effect class, per frame (averaged over every frame that timed the class):** composite `M` 18.3–18.9 ms, blur `B` 0.5–0.6 ms, downsample `D` 0.9–1.0 ms. Variable blur, upsample, shadow, path, image, colour, copy, clear and unclassified are all 0.0 ms.
  - **Reading:** blur and its downsampling cost about 1.5 ms of an 18.5 ms frame (about 8%). Nearly the whole frame is composite-class passes: full-screen 1200×2000 system-memory passes that draw with framebuffer fetch.
  - **Classification caveat:** classes come from shader function names (`prof_class_of_name`). Anything with `ca_`, `blend`, `composite`, `fixed_frag` or `_shading_frag` in its name counts as `M`. A blur built from such shaders without "blur" or "filter_" in the name would be counted as composite. Blur-named shaders do exist in this workload and are timed as `B`.
- **Barriers:** 51.8 WFIs and 47.3 CCU flushes per emitted A610 batch (`pp sv … W51.8 C47.3`, `gta4l-nm-fbf-rect` off, so `fr0`).
- **Groups (cumulative, last full burst):**
  - **Same size, different cost:** a full-screen pass without framebuffer fetch (`37a1`, f0) takes 0.27 ms. Full-screen passes with about six fetch draws (`2409` f5.9, `52eb` f6.0) take 0.78–0.83 ms. A full-screen target scissored to 6% (`5d84`) takes 1.07 ms.
  - **Rare heavy passes:** `7747` (f9, w10.8) takes 13.7 ms and appears 10 times.
  - **Limit:** the group table keeps the first 64 pipeline signatures seen since boot. Later ones go to an uncounted "other" bucket, so the steady-state ranking is incomplete. The class and header figures do not have this limit.
- **Frame timing (perturbed by the bursts):** 7,272 new frames over 60 loops, a mean of 1.92 refreshes (gpu129: 2.05 over 8 loops). backboardd's job averaged 20.2 ms over all loops and 22.6 ms over loops 2–7 (gpu129: 21.9 ms).
- **Next measurement:** the same run with `gta4l-nm-fbf-rect=1`. Its `pp sv fr` count would show whether that switch actually removes per-draw barriers in this workload; gpu132 had no profiler to show it.

**`gpu134`: gpu133 with `gta4l-nm-fbf-rect=1`** (same kernel, bundle and loop count) `[H]`:
- **Run:** all 60 loops (script done at 1154 s), returned to TWRP at 1327 s, no GPU hang.
- **Barriers:** the switch left out 21.5 per-draw framebuffer-fetch barriers per batch. Those barriers would have added only 0.1 CCU flushes and 0.1 WFIs per batch (`pp sv fr21.5/0.1/0.1`), because they were already merged with the barriers next to them. WFIs per batch: 51.1 (gpu133: 51.8). CCU flushes: 46.6 (47.3). The per-draw barrier `gta4l-nm-fbf-rect` removes was not costing anything, which explains why gpu132 saw no gain.
- **Frame:** `tot` 18.3–18.4 ms, `M` 18.0–18.2 ms, `B` 0.6 ms, `D` 0.9 ms, `b0` 18.3 ms (gpu133: 18.5 / 18.5 / 0.6 / 0.9 / 18.4). New frames 7,358, mean 1.94 refreshes, backboardd's job 20.1 ms (gpu133: 7,272, 1.92, 20.2 ms).
- **The dominant pass:** this boot's first 64 signatures happened to include it. `pp#1 b632 SM17153ms n1135 1200x2000 s100 f10.8 w12.7 c13.7` is one full-screen system-memory composite pass with about 11 framebuffer-fetch draws, 13 WFIs and 14 CCU flushes, at 15.1 ms per instance. It appeared in 1,135 of the roughly 1,750 batches that timed class `M` (about 65%). It is the same pass as gpu131's `pp#1` (15.6 ms, f9.0 w10.8 c11.8).
  - **Comparison:** the full-screen pass with six fetch draws (`2409`) takes 0.83 ms, and a full-screen pass without fetch takes 0.27 ms. So about 1.4 ms per fetch draw in this pass is not explained by the barriers (13 WFIs at most a few hundred µs). The likely cost is the draws themselves, if each one covers the whole 1200×2000 target and reads and writes it through system memory. That is not yet measured per draw.
- **Reading:** backboardd's frame is about 15 ms of one fetch-heavy full-screen composite pass, plus about 3 ms for everything else. Blur shaders take 0.6 ms and downsampling 0.9 ms. What that pass draws (which layers, which blend modes, and whether its fetch draws really cover the full screen) is the next unknown.

**`gpu135`: the heavy full-screen pass, draw by draw** (kernel `cd2e1c3`, bundle `a3d48`, gpu133's arguments with `gta4l-touch-loops=30` and `gta4l-nm-draw-prof=1`) `[H]`:
- **Run:** all 30 loops (script 260–747 s), returned to TWRP on its own, no GPU hang, no submit error. 15 captures, one every 30 s.
- **The pass:** in 10 of the 15 captures the slowest full-screen pass was the same one: 15 draws, 5 of them framebuffer fetch, 16.5–18.1 ms with the per-draw waits. The others were a 34-draw pass (13.3 ms), a 6-draw pass (2.5 ms, twice), a near-empty pass at the end of the script and an 11-draw first capture (31.8 ms, with one 11.3 ms fetch draw).
- **Per draw, mean of the 10 captures:**
  - draws 0–2: 3.24, 3.29 and 3.27 ms (2.6–3.7 ms);
  - draw 3: 6.80 ms (6.795–6.801 ms in every capture);
  - draws 4–14: 10–190 µs each, 0.59 ms together. The five framebuffer-fetch draws among them take 0.45 ms in all.
  - **Total:** 17.2 ms, of which draws 0–3 are 16.6 ms (96%).
- **What draws 0–3 are:** six-vertex quads (two triangles) with the full-screen scissor, no framebuffer fetch, and trivial fragment shaders. Draws 0–2 use one full register and an instruction length of 1, so all their work is a prefetched texture sample. Draw 3 uses two registers and length 4. All of the pass's shaders are specialisations of CoreAnimation's `fixed_frag_lph_cph`: different VAs and instruction lengths under one function name, so the name does not tell the variants apart. The pass reads six textures.
- **Reading:**
  - **gpu134's explanation was wrong.** Framebuffer fetch and its barriers are not the cost.
  - **What the cost is:** four full-screen textured quads. A full-screen pass without texture work takes 0.27 ms (gpu133 `37a1`), so the time goes into sampling the textures: about 3.3 ms for each of the first three quads and 6.8 ms for the fourth.
  - **Likely causes (not yet measured):** the source textures' layout (linear IOSurfaces rather than tiled or UBWC), their size relative to the screen (minification without mipmaps), the format, or the rotation of the sampled image.
- **Next measurement:** the texture behind each of these draws: size, format, layout and sampler.

**`gpu136`: what the four slow quads draw** (kernel `cd2e1c3`, bundle `a3d50`, gpu135's arguments) `[H]`:
- **Run:** all 30 loops (script 259–744 s), returned to TWRP on its own, no GPU hang, no submit error. 14 captures, 1,687 capture lines. 11 of the captures caught the same pass (9 draws, 15.4–18.1 ms with the per-draw waits, mean 16.6 ms).
- **Per draw, mean of the 11 captures:** draws 0–2 take 3.08, 3.10 and 3.10 ms, draw 3 takes 6.83 ms (6.79–7.16), and draws 4–8 take 0.43 ms together.
- **What draws 0–3 are:**
  - All four are opaque: blending is off (`ONE`/`ZERO`), all four channels are written, and the colour target is `MTLPixelFormatBGRA8Unorm` (80). The target is linear, neither UBWC nor tiled (pass flags bits 3 and 4 clear).
  - The vertices come from one interleaved buffer (stride 48). Vertex UBO 0 is the pixel-to-clip transform for 1200×2000: scale 1/600 and −1/1000, offset (−1, 1).
  - **Draws 0–2 are solid colour fills of the whole screen,** with no texture. The four corners are (0,0)–(1200,2000) and the colour is a per-vertex half-float. The colours are black (draw 0), black (draw 1) and slate RGB (55, 69, 85) (draw 2). None of them has a fragment-shader texture prefetch, and their shaders are one register and one instruction long. **gpu135's reading that they sample a texture was wrong.**
  - **Draw 3 is a full-screen textured quad:** white vertex colour, and texture coordinates that run 0→1 from top to bottom at a constant 0.5 across. That is a vertical gradient looked up from a gradient texture. It samples in the shader rather than through a prefetch, so no descriptor was captured. Its indirect fragment constants (16 dwords at vec4 4) were not found among the command's resources.
- **Fill cost:** a full-screen fill (2.4 Mpx) takes about 3.1 ms, which is about 0.78 Gpx/s or 3.1 GB/s of BGRA8 writes into the linear target. In the one capture where the frame's damage was 960×384 (capture 10), the same three fills covered only that rectangle and took 0.40 ms each, the same rate per pixel. So the cost scales with the pixels covered. The gradient quad costs about twice a fill.
- **Overdraw:** each of draws 1–3 covers the whole screen opaque, with blending off. Unless draw 3's shader discards pixels, draws 0–2 (about 9.3 ms, 56% of the pass) write pixels that draw 3 then overwrites. CoreAnimation sends them anyway; why it does not cull them is not known.
- **The rest of the batch:** the captured batches have 12–33 passes and take 18.6–44.3 ms on the GPU in total. Besides the captured pass, they include a full-screen pass with about 30 draws (2.2 ms) and one with 28 draws (8.1 ms).
- **Logging caveats:**
  - Capture 0 printed no detail for its draw 6 (an 11.5 ms framebuffer-fetch draw). The sender in `NativeAdrenoMetalV2.mm` keeps its line index when a newer capture is published while it is still sending, so a slow send can splice two captures together.
  - Textures sampled without a prefetch and indirect constants outside the command's resource list are not resolved yet.
- **Reading:** about 16 ms of backboardd's 18 ms GPU frame is four opaque full-screen layers drawn on top of each other: black, black, slate, and a gradient. The gradient is the only one that stays visible, and it may be the fallback backdrop shown while the wallpaper is missing (see the black-wallpaper note). Speeding up the composite pass itself would not change much: the time is fill bandwidth into a linear target plus fully hidden overdraw.
- **Possible directions, nothing changed yet:**
  - Find out why CoreAnimation draws the three hidden layers (its occlusion culling, or the missing wallpaper scene).
  - Drop draws that a later opaque full-coverage draw in the same pass hides completely.
  - Render to a tiled or UBWC target instead of a linear one.

**`gpu137`: gpu136 with `gta4l-nm-occlude=1`** (kernel `cd2e1c3`, bundle `a3d51` built by the `native-metal` workflow on a GitHub `macos-26` runner, CDHash `a61f81a6…`, NativeMetal patch `cf05a3d5…`) `[H]`:
- **Run:** all 30 loops (script 261–784 s), returned to TWRP on its own at 923 s, no GPU hang, no submit error. 13 captures.
- **What the eliminator did:** two `oc` lines arrived, covering 1,779 and 2,422 passes. All passes were eligible (one colour target, no depth). It analysed 11,398 and 15,075 draws, proved 684 and 920 occluders, and removed 69 and 73 draws (3 and 4 Mpx). Refusals by category (pipeline/blend/state/read/geometry): 1,994/3,254/4,102/0/1,364 and 2,311/3,384/6,691/0/1,769.
- **The heavy pass was not touched:** 9 of the 13 captures caught a full-screen pass with 18 draws (16.9–18.3 ms, mean 17.0 ms; gpu136's pass had 9). Its draws 0–3 still take 3.31, 3.37, 3.31 and 6.80 ms, the same as gpu136. Their recorded geometry matches the case the host test models: four corners (0,0)–(1200,2000), indices 0,1,2,2,3,0, vertex UBO 0 with scale 1/600 and −1/1000 and offset (−1, 1). So one of the occluder checks refuses these draws on the device. The category counters do not say which one.
- **Frame time unchanged:** `tot` 18.6–20.5 ms, settling to 18.7–18.8 ms (gpu136: 18.6–19.0 ms). The 1200×2000 target took 18.3 ms per sample (gpu136: 17.3–18.2 ms).
- **Telemetry gap:** only 2 `oc` lines arrived instead of one per 10 s. `nm_v2_kernel_text` lets one line through every 16 s for all senders, so most `oc` lines were dropped. Each line covers everything since the previous one, so the two lines together still count the whole run.
- **No screenshots:** this harness takes none. Picture correctness is not checked beyond the run finishing without errors.
- **Reading:** the eliminator runs on hardware without errors and removes some draws. It does not yet remove the draws that matter, because one of its checks refuses those full-screen fills. The time is unchanged.
- **Next:** the bundle now numbers each refusing check (`oq`, and `of` for full-target draws) and sends its lines straight to the text port, 150 ms apart, as the pass profiler does. The same run again will show which check refuses the fills.

**`gpu138`: which check refuses the hidden fills** (gpu137 with bundle `a3d52`, CDHash `36c6b326…`, NativeMetal patch `7f15d92e…`, same arguments) `[H]`:
- **Run:** all 30 loops (script 259–760 s), returned to TWRP on its own at 928 s, no GPU hang, no submit error. Sending straight to the text port works: 44 `oc` windows arrived, each with its `oq` and `of` lines (gpu137: 2).
- **Removals:** the same as gpu137. In a steady window (about 2,500 passes and 15,000 draws), about 950 occluders are proven and about 120 draws (3–5 Mpx) are removed. Of about 11,500 full-target draws per window, about 90 are removed.
- **Why full-target draws are refused** (`of`, typical window, check number:count):
  - **37: about 4,900.** The draw's pass set no viewport or scissor (`(Some(vp), Some(_)) = (st.viewport, st.scissor)` in `analyze_draw`). This is the most frequent refusal.
  - **39: about 2,900.** Blending is on, so the draw is not opaque. This refusal is correct.
  - **40: about 1,300.** The occluder's shader or pipeline flags (discard, extra outputs, reads the target, culling and so on).
  - **42: about 1,300.** The vertices do not prove a rectangle (`proves_rect`).
  - **24: about 30.** Out-of-range window coordinates.
- **What check 37 means:** CoreAnimation's composite passes mostly leave the viewport and scissor at Metal's default. The emitter programs that default explicitly at every pass begin (`emit_metal_default_dynamic_state` with `NM_DYN_RESET_ALL`): viewport (0, 0, render width, render height), depth 0–1, scissor equal to the whole target. Check 37 was written conservatively to require state set inside the pass, so it refuses exactly those passes.
- **Frame time:** `tot` 18.1–18.9 ms, the same as gpu136/137. Captures: the heavy full-screen pass had 6 draws this boot (15.0–17.9 ms).
- **Reading:** the hidden fills are not removed because the eliminator does not use the default viewport and scissor that the hardware actually gets. Nothing has changed yet. The proposed fix: when the pass sets neither, use the default the emitter programs at pass begin.

**`gpu139`/`gpu140`: occlusion with the pass-begin default viewport, on against off** (kernel `cd2e1c3`, bundle `a3d53` built by the `native-metal` workflow on `macos-26`, CDHash `b1153b0e…`, NativeMetal patch `5ae1ca17…`; both runs use the same image inputs and gpu138's arguments plus `gpu-timeline=1`, and only gpu139 adds `gta4l-nm-occlude=1`) `[H]`:
- **Runs:** both completed all 30 loops and returned to TWRP on their own (926 and 924 s), with no GPU hang, VM fault or submit error.
- **What occlusion did (gpu139, 42 windows):**
  - It examined 112,993 passes. 95,991 were eligible, and 17,002 (15%) were skipped because they bind or declare a resource that aliases their colour target.
  - It analysed 635,468 draws, proved 69,538 occluders, and removed 25,397 draws covering 34,463 Mpx (4.0% of draws; gpu138: 0.8%).
  - Among full-target draws, 23,438 of 448,076 were removed.
  - Check 37 no longer appears. The remaining refusals are 39 (blending, 296,557), 40 (shader or pipeline flags, 157,002), 42 (not a provable rectangle, 92,924), 24 and 23 (too many indices or vertices), and 45 (points and lines, 1,184). Checks 44 (a writer earlier in the pass) and 46 (ill-conditioned transform) never reached a window's top five.
- **GPU time per batch:**

  | | gpu140 (off) | gpu139 (on) |
  | --- | --- | --- |
  | `pp` `tot` | 17.2–18.0 ms, settled 17.9 | 12.8–13.8 ms, settled 12.9 |
  | backboardd job, ws / act | 18.6 / 19.9 ms | 13.5 / 14.3 ms (loops 8+) |

- **Display cadence (all 30 loops):**

  | | gpu140 (off) | gpu139 (on) |
  | --- | --- | --- |
  | New frames | 3,620 | 4,029 (+11%) |
  | Mean refreshes per frame | 1.95 | 1.70 |
  | Frames held for one refresh | 25.7% | 42.0% |
  | Frames held for two or fewer | 81.1% | 90.1% |

  The median touch-to-latch figures did not move (p50 33.3 ms, p95 50.0 ms, first frame about 190 ms).
- **Captures:** gpu140's heavy pass is the familiar 15-draw full-screen pass (15.3–18.0 ms). gpu139 never caught the four-fill pass. Its slowest full-screen passes were a 29-draw pass (8.9–9.2 ms) and a 3-draw pass whose one blended full-screen draw takes 8.2–8.8 ms.
- **Screenshots:** all six checkpoints decode completely (1,600 records each) in both runs. Between on and off they differ in at most 9 sampled pixels, all in the status bar (the clock). The Control Center checkpoint (174) shows Home in both runs.
- **Reading:** with the viewport default fixed, occlusion removes the hidden layers. backboardd's GPU work per frame falls by about 5 ms (28%) and the compositor delivers 11% more frames, with no visible change in the sampled screenshots. This is the largest single gain in this series. The flag stays default-off until the owner decides.

**`gpu141`: gpu139 repeated (occlusion on, same bundle and arguments)** `[H]`:
- **Run:** all 30 loops, returned to TWRP on its own, no hang or submit error. 43 `oc` windows.
- **Occlusion:** 112,674 passes (15,922 skipped for target aliasing), 636,153 draws, 70,000 occluders, 23,943 draws (34,317 Mpx) removed. This is within 6% of gpu139 on every count.
- **GPU time:** `tot` 12.7–13.4 ms, settled 12.8 ms. backboardd job 13.5 / 14.4 ms (ws / act, loops 8+).
- **Cadence:** 3,923 new frames, 1.69 refreshes per frame, 43.4% held for one refresh, 90.5% for two or fewer. gpu139 had 4,029, 1.70, 42.0% and 90.1%; gpu140 (off) had 3,620, 1.95, 25.7% and 81.1%.
- **Screenshots:** against gpu140 (off), at most 8 sampled pixels differ per checkpoint, all scattered (status bar and single pixels).
- **Heaviest remaining passes:** a 29-draw full-screen pass (8.2–8.8 ms) and a 3-draw pass (7.8–7.9 ms) whose one full-screen draw blends (ONE, ONE_MINUS_SRC_ALPHA) a texture sampled over about 480×800 texels across the screen. That looks like the 483×803 blurred backdrop scaled up.
- **Reading:** gpu139's gain reproduces. Occlusion takes backboardd's GPU frame from about 18 ms to about 13 ms.
- **What is left, and why:** filling the linear 1200×2000 BGRA8 target is the limit. The GPU runs at 465 MHz (`gta4l-gpu-fast=1`, `metal clock fast 930 MHz (gfx3d 465 MHz)`) and DDR at 1555 MHz. An opaque full-screen fill took 3.1 ms (gpu136), and a blended full-screen draw takes about 8 ms. The 600 MHz operating point is available on every speed bin, but clock changes need the owner's approval.

**`gpu142`: occlusion on, with the new planner and capture telemetry (bundle `a3d54`, CDHash `e601f018`, patch `e3d07fdc`, built on macos-26)** `[H]`:
- **Run:** all 30 loops, returned to TWRP on its own at 924 s, no hang or submit error. 40 `oa` windows, 15 draw captures (13 closed by their `pe` line; the first and the last were cut off).
- **Occlusion:** 113,863 passes, 644,475 draws, 73,046 occluders, 25,996 draws (34,163 Mpx) removed. `tot` 12.5 ms (gpu141 12.8, gpu140 off 17.5, same method). Against gpu140, at most 7 sampled pixels differ per screenshot checkpoint (status bar).
- **Planner records match the captures:** in all 14 captures with a `po` line, the planner pass at the same render-pass ordinal had the same size and kept-draw count (`mo0`).
- **The heavy composite pass, draw by draw** (21 draws in the plan):
  - The opaque-gradient variant (captures 1, 5, 6): the first three full-screen fills are removed (`RO RO RO`), and the gradient (`O`) takes 6.8 ms.
  - The blended variant (captures 2, 9): both black fills are removed (`RO RO`), the slate fill stays as an occluder (2.7–2.8 ms), and the blended gradient is refused at check 39 (6.4–6.7 ms).
  - This is the outcome the audit's acceptance criteria asked for. The 17 small draws after it are refused at 39 (blending) or 40 (shader/raster flags) and take 10–200 µs each.
- **What remains:** each heavy pass ends in one full-screen draw that nothing covers:
  - the 29-draw pass ends in a blended draw of 7.1–7.7 ms;
  - the 3-draw passes start with one draw of 7.5–8.0 ms (opaque or blended);
  - one single-draw pass takes 9.6 ms (blended).

  Occlusion cannot remove these. Their cost is fill and blend bandwidth.
- **Alias skips:** all 14,123 alias-skipped passes match through a bindless texture reference that has the same backing (root BO) as the colour target but a disjoint GPU address range (`r14123 d14123`, `t0 o0 k0 w0`). None are the target itself, none overlap, and none of the matching references may write. These look like other textures of the same heap. They are false positives of the `backing_key` comparison, which `batch_builder.rs` `pass_body_references_any_target` avoids by comparing VA ranges. The skipped passes are small (1–3 draws, `a1`/`a2` in the `pq` lists). Not changed yet.
- **Indices:** the indexed draws use uint16 indices: `i0,1,3,3,2,0` or `i0,1,2,2,3,0` from offsets 1,024–18,688 in the index buffer, base vertex 0. The `pv` vertices are now read through them.

**`gpu143`: did not boot** (bundle `a3d55`, CDHash `467a4ead`, patch `29db2290`; gpu142's arguments without `gta4l-nm-occlude=1`, plus `gta4l-gpu-mhz=600 gta4l-gpu-thermal=1 gta4l-clk-measure=1`) `[H]`: the tablet left TWRP, never enumerated over Apple USB, and was back in TWRP 60 s later. No new persistent log was written (the pulled log is byte-identical to gpu142's). The kernel is the same as gpu142's. The command line was 758 bytes, within the loader's 1024.

**`gpu144`: the same bundle with gpu142's arguments minus `gta4l-nm-occlude=1`** `[H]` (the harness was stopped after the flash; the boot itself ran untouched and the log was pulled after the tablet returned):
- **Run:** all 30 loops, back in TWRP at 529 s of waiting, no submit error, VM fault or recovery.
- **Occlusion on by default:** 114,034 passes, all analysed. 13,877 passes referenced other resources of the target's heap at disjoint ranges and were analysed (`oa d`). Under gpu142's rule those were the skipped ones. 670,323 draws, 86,971 occluders, 26,306 draws (34,172 Mpx) removed.
- **GPU time:** `tot` 11.9 ms (gpu142 12.5, gpu141 12.8, gpu140 off 17.5).
- **Screenshots:** against gpu140 (off), at most 24 sampled pixels differ per checkpoint, scattered (status bar and single pixels).
- **Captures:** 14 of 15 closed by `pe`; every `po` record matched its pass by ordinal.
- **Reading:** the new bundle is not what stopped gpu143. The cause lies in gpu143's three added arguments, which are bisected from gpu145.

**`gpu145`: did not boot** (gpu144 + `gta4l-gpu-thermal=1 gta4l-clk-measure=1`, no 600 MHz) `[H]`: back in TWRP at 61 s, no Apple USB, no new log (the pulled log is gpu144's, generation 377).

**Cause of gpu143/gpu145 (audit by a second model, confirmed by gpu146):** `package/Gta4lBootArgs.c` builds the effective command line: the configured arguments, then the live `gta4l-touch-nt-panel=<panel>` token (38 bytes on this tablet), then each compiled default from `configs/gta4l_18_bootargs` (247 bytes) whose key is absent, each only if it still fits in 1,023 bytes. With 740 and 758 configured bytes, `offline-mobile-graphics-load=1` no longer fit and was silently skipped. XNU then does not load `IOMobileGraphicsFamily` before the legacy display probe, which is consistent with a panic before the persistent log starts; neither failed boot left a log, so the exact failure is inferred. A second limit sits one byte lower: NativeMetal's `kern.bootargs` readers pass a 1,023-byte buffer, so a 1,023-byte line makes them fail and every NativeMetal option reads as unset. `scripts/test-gta4l-boot-args.py --effective` now sizes each built payload's line with the longest panel token and refuses it above 1,022 bytes (728 configured bytes).

**`gpu146`: gpu145 minus `gta4l-buttons-log=1`** (720 configured, 1,005 effective bytes, nothing dropped) `[H]`:
- **Run:** booted, Apple USB at 188 s, all 30 loops, back in TWRP at 924 s, no VM fault, rejection or recovery.
- **Thermal reader:** TSENS sensor 15 read throughout. The GPU peaked at 50.4 °C at 465 MHz, with no cap.
- **Clock measurement:** gfx3d measured at 465.0 MHz and `bimc_gpu` at 384 MHz mid-gesture.
- **GPU time:** the final cumulative `tot` is 12.5 ms (occlusion on by default). `pp` summaries are cumulative, so averaging them (12.2 ms) is wrong.
- **Widget tile:** at t100/t110 the top-left widget differs from gpu140/gpu144 but matches gpu129 and gpu136 exactly below the status bar. Both predate occlusion, so this is recurring widget state, not an occlusion regression.

**`gpu147`: 465/600 MHz A/B** (gpu146 + `gta4l-gpu-mhz=600`, minus the redundant `gta4l-gpu-fast=1`; 721 configured, 1,006 effective bytes; kernel with the fail-safe thermal ceiling) `[H]`:
- **Run:** booted (Apple USB at 190 s), all 30 loops, back in TWRP at 924 s. PLL0 locked; every loop measured the clock it asked for (gfx3d 465.0 or 600.0 MHz, `bimc_gpu` 384 MHz in both arms). No VM fault, rejection, timeout or recovery.
- **Thermal:** peak 52.6 °C, no cap, no invalid reading (`bad=0 downfail=0`).
- **Paired loops 8–29 (11 pairs, classified by measured gfx3d):**

| Metric | 465 MHz median | 600 MHz median | Paired median | 600 better |
| --- | ---: | ---: | ---: | ---: |
| `act_ws` (GPU job, µs) | 14,457 | 12,455 | −13.0% | 11/11 |
| `act_kern` (µs) | 3,170 | 3,258 | +2.4% | 4/11 |
| New frames per loop | 139 | 141 | +1.4% | 6/11 |
| One-refresh share | 39.6% | 48.3% | +8.7 pp | 10/11 |
| Input p95 (ms) | 235.5 | 234.1 | −1.3% | 7/11 |
| First response (ms) | 181.2 | 187.0 | +7.7% | 2/11 |

- **Disturbance:** loops 19–21 have abnormal cadence (loop 19: 52 new frames, a 209 ms request gap, a 532 ms tail gap, 405 ms first response). The cause is unconfirmed: the t170 screenshot that shows the app switcher was taken at 328 s, during loop 0. Without the two pairs that include those loops, `act_ws` is still −13.0% in 9/9 pairs.
- **Screenshots:** t172–176 differ from gpu146 only in the widget tile, which shows the same recurring bands.
- **Frame rate while swiping** (60 Hz panel, phase-1 latch intervals, loops 19–21 left out): 34.6 FPS at 465 MHz against 37.3 FPS at 600 MHz (gpu146 at 465 MHz: 34.9). The most common interval stays 33.3 ms (30 FPS) at both clocks.
- **Audit (second model):** motion pacing improves (requests over 34 ms 16.0% → 9.0%; intervals of three or more refreshes 10.3% → 5.2%). Paired first response is +14.2 ms (600 slower in 9/11 pairs; the same placebo pairing on gpu146 varies by 13.6 ms per pair), input p50 +3.5 ms, and the settle-tail `tail_max` median 78 → 94 ms, over 100 ms in 4/9 loops against 1/9. It also found that a refused clock selection followed by a cap could leave 600 MHz running.
- **Reading:** unlike gpu99, 600 MHz now shortens backboardd's GPU job by about 13% and smooths motion. The frame count barely moves (about 140 per loop). The first-response and tail-gap regressions are not settled, so 465 MHz stays the default until an uncapped repeat (gpu148) with per-gesture first responses decides them.

**`gpu148`: repeat of gpu147** (same arguments and bundle; kernel with the stale-selection retry and per-gesture first responses) `[H]`:
- **Run:** booted (Apple USB at 187 s), all 30 loops, back in TWRP at 923 s. Every loop measured its scheduled clock. No VM fault, rejection, timeout, recovery or clock failure.
- **Thermal:** peak 52.6 °C, no cap. One invalid TSENS reading before 141 s (`bad=1`); a cap needs three in a row.
- **Paired loops 8–29 (11 pairs):**

| Metric | 465 MHz median | 600 MHz median | Paired median | 600 better |
| --- | ---: | ---: | ---: | ---: |
| `act_ws` (GPU job, µs) | 14,330 | 12,212 | −14.6% | 10/11 |
| Frame rate while swiping | 35.3 FPS | 37.8 FPS | +8.6% | 11/11 |
| One-refresh share | 39.3% | 48.1% | +9.8 pp | 11/11 |
| New frames per loop | 142 | 145 | +2.8% | 9/11 |
| Requests over 34 ms | 13.3% | 8.2% | −5.7 pp | 10/11 |
| Input p95 (ms) | 238.2 | 228.6 | −10.9 ms | 11/11 |
| First response (ms) | 180.1 | 184.5 | −0.3 ms | 6/11 |
| `tail_max` (ms) | 87.2 | 94.2 | +14.9 ms | 4/11 |

- **Per gesture:** 44 gesture pairs, first response −1.0 ms paired median, 600 MHz faster in 24/44. gpu147's +14 ms first-response difference did not repeat.
- **Screenshots:** within 11 pixels of gpu146 at every checkpoint.
- **Reading:** two boots agree: 600 MHz shortens backboardd's GPU job by 13–15% and raises the swipe frame rate by about 8.6%, with no first-response cost. The settle-tail gap stays slightly longer (+15 ms).
- **Audit (second model) of gpu147+gpu148:** over all 22 pairs the GPU job is −2.1 ms (21/22) and the corrected swipe frame rate +8.45% (20/22; frame rate now from the exact refresh misses). First response stays inconclusive (+4.8 ms, 8/22 faster). `tail_max` measures gaps between presentation requests in the 650 ms settle phase, so it follows sparse redraws after motion, not dropped refreshes; it stays a diagnostic. Gesture 1's first response of about 330 ms is the 300 ms horizontal swipe itself. The audit also found that a refused raise from XO left the thermal tick treating a possibly running clock as parked (fixed in `21d4835`).

**`gpu149`: thermal qualification** (600 MHz, `gta4l-gpu-thermal-dc=500`, 28 loops so the last loop asks for 600 MHz; kernel `21d4835`, bundle `a3d55`) `[H]`:
- **Run:** booted (Apple USB at 194 s), all 28 loops, back in TWRP at 928 s. No VM fault, rejection, timeout, recovery, clock failure or stale selection; no invalid reading.
- **Cap:** `metal thermal capped: gpu=50.1C` at 357 s, as loop 0 ended. Every later loop scheduled for 600 MHz selected and measured 465.0 MHz (loops 1–27), while the GPU stayed between 42 and 52.9 °C, inside the hysteresis band.
- **Release:** `metal thermal released: gpu=39.8C ... gfx3d 600 MHz` at 754 s, after the loops, with loop 27's 600 MHz request pending. The selected source went back to 600 MHz; no load followed to measure it.
- **Reading:** the cap, the hold through the band and the release threshold work on hardware. Restoring 600 MHz under load after a release is not yet measured.

**`gpu150`: shader-cache telemetry** (bundle `a3d56`: the compositor's `ac` line as its own record; profiling flags removed, `gta4l-nm-ac=1`; kernel `21d4835`, so touch mode 5 still alternated 465/600 MHz; return at 800 s) `[H]`:
- **Run:** booted (Apple USB at 187 s), 30 loops, back in TWRP at 864 s. No VM fault, rejection, timeout, recovery, cap or stale selection; peak 55.7 °C.
- **Shader cache, backboardd:** `ac d3p0` (its explicit persistent directory) from the first record at 375 s: `m127 h63/0/0 c0/0ms st0/0e0`, i.e. 63 shaders loaded from the disk cache, 127 reused in memory, nothing compiled and nothing new to store. The counters stopped moving at 487 s (`m137 h67`), and the Control Center and keyboard checks after the loops added more, all from the cache (`m175 h83` at 814 s). No cold compile in the whole boot.
- **Shader cache, SpringBoard:** `ac d6p0 m2 h3/0/0 c0/0ms` (`~/Library/Caches`).
- **Reading:** the AIR shader cache persists across boots and serves everything backboardd and SpringBoard draw. Shader compilation does not cost this workload anything, so the run length no longer needs to cover cache warm-up and `MTLBinaryArchive` is not worth implementing for it.
- **600 MHz, a third boot:** GPU job −14.1% (10/11 pairs), swipe frame rate +6.8% (9/11), one-refresh share +6.1 pp, `tail_max` −17.8 ms (9/11), input p95 −7.4 ms. First response +15.1 ms (600 faster in 3/11); per gesture +4.3 ms median (14/44), largest on the home gesture (+25.6 ms). Over gpu147, gpu148 and gpu150, first response is +14, −0.3 and +15 ms, still unsettled.
- **Audit (second model) of gpu150 and `3ce3651`:** the cache key holds the cache format, chip, compiler revision, flags and shader inputs, not the bundle build, so a telemetry-only bundle reuses the cache; no cache repair, warm-up run or `MTLBinaryArchive` is needed for this workload. Over the three A/B boots, first response is +13.5 ms pooled paired median (600 faster in 11/33), mostly the home gesture; the measure takes the first latched presentation after touch-down, which an already queued animation can satisfy, so the mechanism is open. Findings fixed in `41016aa`: the clock sample took `gClockLock` without checking it (a null lock with `gta4l-gpu-idle-clock=0`); a skipped or retried sample shortened phase 1 by its 55 ms; a zero gfx3d count could read as valid; the A/B flag suppressed normal 600 MHz selection after its loops. The submission path's switch now reports `pend` (refused on a pending UPDATE) and `kickmax`. Decision rule: keep 465 MHz as the default until four fixed-clock boots (600, 465, 465, 600) are compared on identical loops and per gesture.

**`gpu151`: fixed 600 MHz thermal recovery** (`gta4l-gpu-mhz=600 gta4l-gpu-thermal-dc=500 gta4l-touch-cool=14`, 22 loops; kernel `3ce3651`, bundle `a3d56`; return at 900 s) `[H]`:
- **Run:** booted (Apple USB at 188 s), all 22 loops, back in TWRP at 963 s. No VM fault, rejection, timeout, recovery, clock failure (`fails=0`) or stale selection; no invalid reading.
- **Cap:** `metal thermal capped: gpu=50.4C` at 263 s, during boot warm-up and before loop 0 (355 s). All 22 loops selected and measured 465.0 MHz with valid samples (`msel=465 mv=0`).
- **Cooldown:** `touch cool start loop 14` at 528 s (45.4 °C), `touch cool done ... waited=180s gpu-dc=404` at 709 s: the 180 s limit ran out 0.4 °C above the 40.0 °C release, so loops 14–21 ran capped and no release happened. Peak 55.1 °C.
- **Reading:** a cap that lands before any load holds for the whole run. Restoring 600 MHz under load after a release is still unmeasured; the repeat (gpu156) uses a 53 °C ceiling (release at 43 °C) and a 300 s cooldown limit.

**`gpu152`–`gpu155`: fixed-clock boots** (one clock per boot, 600/465/465/600; common arguments plus `gta4l-gpu-thermal=1 gta4l-clk-measure=1`, normal 85 °C ceiling; kernel `41016aa`, bundle `a3d56`; 30/30/22/22 loops) `[H]`:
- **Runs:** all four booted (Apple USB at 187–194 s), ran every loop and returned to TWRP. No VM fault, cap, clock failure, refusal on a pending UPDATE (`pend=0`) or stale selection; the longest switch a submission made was 16–19 µs (`kickmax`); peak 56.3–56.6 °C. Every loop 8–21 is a valid sample at its boot's clock with all four responses.
- **Loops 8–21, boot medians (600: gpu152, gpu155; 465: gpu153, gpu154):**

| Metric | gpu152 (600) | gpu153 (465) | gpu154 (465) | gpu155 (600) | 600 − 465 |
| --- | --- | --- | --- | --- | --- |
| backboardd GPU job (µs) | 12,196 | 14,090 | 14,226 | 12,175 | −1,972 (−13.9%) |
| Swipe frame rate | 38.1 | 36.0 | 35.7 | 39.1 | +2.75 FPS |
| One-refresh share | 51.6% | 45.4% | 42.9% | 52.5% | +7.9 pp |
| Requests over 34 ms | 9.4% | 16.5% | 12.8% | 8.9% | −5.5 pp |
| Request p95 (ms) | 36.4 | 45.6 | 44.9 | 35.3 | −9.4 ms |
| First response (ms) | 177.5 | 184.9 | 173.2 | 191.6 | +5.5 ms |
| Gesture 2 / 3 (ms) | 124.5 / 185.2 | 125.3 / 177.4 | 130.7 / 179.1 | 123.3 / 174.7 | −4.1 / +1.7 ms |
| Gesture 4, home (ms) | 76.3 | 62.0 | 62.6 | 89.7 | +20.7 ms |

- **Matched pairs:** first response −7.4 ms (gpu152 − gpu153) and +18.4 ms (gpu155 − gpu154), which disagree; the home gesture is slower at 600 MHz in both (+14.3, +27.1 ms), as in gpu150 (+25.6 ms). Its first response spreads 13–152 ms in every boot, in a short cluster and a 126–152 ms cluster. Gpu152 against gpu153 over loops 8–29 agrees on the frame-rate and GPU-job gains.
- **Reading:** a fixed 600 MHz boot repeats the in-boot A/B result: a 14% shorter compositor GPU job and about 2.75 FPS more while swiping. The home gesture's first response is the open cost. The current measure takes the first latch whose swap followed touch-down, so a redraw already running when the finger lands can answer it early; whether 600 MHz delays the real response or finishes an earlier redraw sooner is the next question (`touch resp` line: `pre`, `sw`, `q`). The default stays 465 MHz until it is answered.

**`gpu156`: fixed 600 MHz thermal recovery** (`gta4l-gpu-thermal-dc=530` releasing at 43 °C, `gta4l-touch-cool=10 gta4l-touch-cool-max=300`, 18 loops; kernel `41016aa`, bundle `a3d56`) `[H]`:
- **Run:** booted (Apple USB at 187 s), all 18 loops, back in TWRP at 967 s. No VM fault, clock failure or stale selection; one cap.
- **Cap and recovery:** capped at 53.8 °C at 343 s during loop 0 (loop 0's sample measured 600 MHz before it; loops 1–9 measured 465.0 MHz). `touch cool start loop 10` at 473 s (47.6 °C); `metal thermal released: gpu=42.9C ... gfx3d 600 MHz` at 498 s; cooldown done after 26 s. Loops 10–17 selected and measured 600.0 MHz (`msel=600 mv=0`) under load without a second cap.
- **Reading:** the cap, hold and release now work end to end on hardware, including restoring 600 MHz under load.
- **Audit (second model) of gpu151–156:** gpu156 qualifies thermal recovery (sensor-fault and refused-switch recovery remain fault-injection gaps). The two fixed pairs trigger the six-boot rule: the overall first response differs by 25.8 ms between them and gesture 4 is above one refresh in both. Gesture 4 is the bottom-edge home swipe ((500,997) → (500,500), 250 ms) that dismisses Search, about 2.5 s after gesture 3, so ordinary animation settling is an unlikely explanation. The first measure cannot separate an unrelated redraw from the response: the driver's swap time follows the display's queue (3,494 of 6,569 flips superseded in gpu152), so a frame the compositor asked for before the touch can count. Findings fixed in `39510a1`: touch-down was published after the HID notification, and `pre` read the latch from the finish worker; the display now passes each swap's `validateSwap` time and damage rectangle (`touch frames`). The default stays 465 MHz.

**`gpu157`: first-response attribution** (in-boot A/B, `gta4l-gpu-mhz=600 gta4l-gpu-mhz-ab=1`, 30 loops; kernel `fe1e0d8`, bundle `a3d56`) `[H]`:
- **Run:** booted (Apple USB at 188 s), 30 loops, back in TWRP at 867 s. No VM fault, cap, clock failure, `pend` refusal or stale selection; `kickmax` 19 µs; peak 55.4 °C.
- **600 vs 465 (11 pairs):** GPU job −13.8% (11/11), swipe frame rate +7.1% (11/11), one-refresh share +4.6 pp, first response +16.7 ms (3/11), per gesture +6.2 ms (15/44).
- **Gesture 4 has two kinds of first frame.** 15 of 22 are cheap: they latch 9–13 ms after the driver accepts them, and the time since the previous latch plus the response is 500.0 ms (median), the period of a blinking text cursor in the Search field. They are not a response to the touch. The other 7 are heavy (29–31 ms from acceptance to latch) at 129–141 ms, the same at both clocks (465: 133 ms, the one sample; 600: 129–141 ms).
- **Why the clock moves the median:** touch-down lands 383–491 ms after the last cursor latch, so the next blink is due 9–117 ms after the touch. The cursor wins whenever it is due within about 96 ms, just before the response's own acceptance (98–110 ms after the touch). At 465 MHz the blink was due 9–88 ms after the touch in 10 of 11 loops; at 600 MHz 57–108 ms, winning in 5 of 11. The gesture-4 cost is the cursor's phase relative to the touch, which the earlier Search animation sets, not a later response.
- **Reading:** the gesture-4 regression is a measurement artefact, pending confirmation from `touch frames` (damage area and request time) in gpu158–159. For gestures 2 and 3 the median acceptance-to-latch is the same at both clocks (34 and 17 ms).

#### Replaying fixed-clock runs on the host

Use the decoded logs outside the checkout. With `LOGS` set to their parent directory, the first two pairs can be checked without another boot.

```sh
python3 scripts/test-gta4l-gpu-pacing.py
python3 scripts/gta4l_gpu_pacing.py \
  --base "465:$LOGS/gpu153/log.log" "465:$LOGS/gpu154/log.log" \
  --test "600:$LOGS/gpu152/log.log" "600:$LOGS/gpu155/log.log"
```

Each column uses the median of loops 8–21. The difference is the test mean of boot medians minus the baseline mean. The replay gives +2.751 FPS and +5.505 ms overall first response for these four boots. A missing loop, invalid clock or incomplete set of four responses fails the comparison. Frame rate uses the exact extra refresh count, including intervals longer than six refreshes.

`first ms` keeps the original average of four first latches per loop. For runs with `touch frames`, `home tiny %` counts first redraws covering 1–1,000 pixels. `home large ms` uses the first of the three logged flips requested at or after touch-down with damage covering at least half the panel (1,200 thousand pixels). The threshold separates cursor-sized damage from the Search dismissal in gpu158. It is a proxy for visible motion. Unknown request times and unknown or ambiguous rectangles cannot establish onset. `home observed` counts loops with a qualifying flip. Missing observations are never assigned zero latency. These diagnostics leave the original first-response comparison intact.

#### gpu158 and gpu159 close the clock comparison [H]

Both ran 22 loops on the same 18.7.12 kernel (`39510a1`, embedded SHA-256 prefix `19075a33`) and NativeMetal bundle `a3d56`. The only clock difference was `gta4l-gpu-mhz=465` or `600`. Both used the normal thermal ceiling, measurement enabled, no alternation, and a 700 s return. The BOOT images at `out/gta4l/combined2/boot-18-gpu{158,159}.img` had SHA-256 prefixes `70133324` and `46fd85bc`. Each passed 18 gates, BOOT readback and protected checks, enumerated at 187 s and returned to TWRP at 764 s. Generations 390 and 391 had no missing or torn log blocks.

| Loops 8–21 | gpu158, 465 MHz | gpu159, 600 MHz |
| --- | ---: | ---: |
| GPU job | 13.99 ms | 12.40 ms |
| Swipe rate | 35.95 FPS | 38.38 FPS |
| First home latch | 60.25 ms | 109.44 ms |
| First home damage at most 1,000 pixels | 12/14 | 7/14 |
| First large home redraw requested | 107.81 ms | 110.65 ms |
| First large home redraw latched | 138.01 ms | 142.49 ms |
| Peak GPU temperature over the boot | 56.0 °C | 57.3 °C |

All 19 tiny first redraws fell within 0.46 ms of 500 ms after the previous latch. Their timing and area support the cursor explanation. All 28 gestures had a large redraw within the three recorded flips. Its median onset shifted by +4.48 ms. The first flip was requested after touch-down every time. Damage and timing cannot identify the drawing client or directly measure the panel's optical response.

There were no GPU faults, rejections, recoveries, flip timeouts, clock failures, pending refusals, stale selections or thermal caps. gpu159 had one invalid temperature sample by the first report at 51 s and none afterwards. The Control Center and Search screenshots show the known intermittent widget banding across boots. No new corruption was evident.

```sh
python3 scripts/gta4l_gpu_pacing.py \
  --base "465:$LOGS/gpu153/log.log" "465:$LOGS/gpu154/log.log" "465:$LOGS/gpu158/log.log" \
  --test "600:$LOGS/gpu152/log.log" "600:$LOGS/gpu155/log.log" "600:$LOGS/gpu159/log.log"
```

**Decision.** All 84 loops qualified. At 600 MHz the six-boot result was +2.65 FPS, +6.72 percentage points for a single refresh, −1.84 ms per compositor job and −3.69 ms input p95. The original overall first response increased from 174.99 to 184.41 ms (+9.42 ms), above the agreed 8 ms limit. Only the last pair has damage attribution. Keep 465 MHz as the default and 600 MHz opt-in. The comparison ends here. The next test changes Core Animation buffering alone against gpu158.

#### gpu160, Core Animation triple buffering [H]

`ca-triple-buffer=1` was the only added argument relative to gpu158. Both used the same kernel, NativeMetal `a3d56`, 465 MHz and 22 loops. `out/gta4l/combined2/boot-18-gpu160.img` (BOOT `b2e997ea`, payload `23bcde0c`, kernel `19075a33`) passed all 18 gates and readback. USB enumerated at 193 s and TWRP returned at 766 s. Generation 392 had no missing or torn blocks. No GPU fault, timeout, fallback, clock failure or thermal cap occurred. Peak temperature was 56.0 °C. The widget bands varied as before. Control Center and the keyboard rendered.

```sh
python3 scripts/gta4l_gpu_pacing.py --base "465:$LOGS/gpu158/log.log" --test "465:$LOGS/gpu160/log.log"
```

backboardd reported `ca t1n2i181 f0h0`, confirming the call to set `CA_FORCE_TRIPLE_BUFFERING` at index 181. This does not prove the queue depth changed. Swipe FPS fell from 35.95 to 34.60, one-refresh share from 44.74% to 40.91%, and input p95 rose from 236.83 to 242.41 ms. The share of flip gaps over 34 ms rose in 14/14 matched loops (medians 14.63% and 21.86%). Only 13/14 home gestures showed a large redraw within three flips. This single comparison gives no reason to enable triple buffering. Leave it off.

Two distinctions matter when interpreting the earlier results. The `touch active` gaps are between driver entries for successful flips (`presentPace`), downstream of the display queue. They do not measure when Core Animation requested each frame. Also, `act_ws` includes the 650 ms settle tail and a short retirement allowance, whereas the refresh histogram stops 250 ms after the swipe.

Host checks on the 465 MHz source (`876f7cc`) included the GPU, pacing and boot argument tests, the 18.7.12 defconfig, tree and kernel build (output `kernel/kernel.macho` under the profile, SHA-256 prefix `fc9a9a50`). The linked `_gGpuMhz` value was 465 in both the rebuilt kernel and the gpu160 image input. The rebuild was host-only.

#### Reading the mode-5 motion counters

Starting with kernel source `84e2edf`, the replay reports compositor (`ws`) and kernel (`kern`) CP execution time for jobs retiring during the swipes and the first 250 ms afterwards. `CP ms per WS job` sums the two counts times their respective mean durations and divides by compositor job count before taking the loop median. This estimates serial GPU work per compositor submission. Jobs can cross a measurement boundary and submissions need not be one per frame.

The two hypothetical rates remove only missed ticks followed within 2 or 5 ms by a display arm, when the driver already accepted the swap at the tick. Each calculation holds the remaining misses and displayed frame count fixed. They are separate sensitivity estimates. Neither predicts the effect of moving work earlier on later frames. The standard GPU host suite now runs the replay tests, including unequal job counts and exact histogram validation.

#### gpu161, missed-refresh stages at 465 MHz [H]

gpu161 is the first hardware run with the lost-refresh counters. It used 465 MHz, 22 loops, NativeMetal `a3d56`, the normal thermal ceiling and the same motion arguments as gpu158. The BOOT image at `out/gta4l/combined2/boot-18-gpu161.img` (BOOT prefix `fe2816d1`, payload `06b864a8`, kernel `bba25c3c`, source `84e2edf`) passed all 18 preflight gates, BOOT readback and the protected-partition checks. USB enumerated at 189 s and the tablet returned to TWRP at 736 s. Generation 393 had 0 missing and 0 torn blocks. There were no GPU faults, rejections, flip timeouts, recoveries, clock failures, pending refusals or thermal caps; peak temperature was 55.1 °C.

| Loops 8–21 | gpu158 | gpu161 |
| --- | ---: | ---: |
| Swipe rate | 35.95 FPS | 34.52 FPS |
| One-refresh share | 44.74% | 37.96% |
| GPU job | 13.99 ms | 14.40 ms |
| First response | 166.86 ms | 177.04 ms |
| Home gesture, large redraw latched | 138.01 ms | 141.89 ms |

gpu161 is a stage baseline, not an A/B against gpu158: the kernels differ by the instrumentation, and the 1.4 FPS difference is within the spread seen between fixed 465 MHz boots.

Across those 14 loops the histogram counted 554 missed refreshes. Their stage at the DPU IRQ was: 37 with no validation yet (`req`), 0 validated but still in the display queue (`queue`), 507 waiting for the GPU fence (`fence`), 10 armed but not yet latched (`armed`), and 0 unknown. The fence stage was 91.5% of all missed refreshes. Of those 507, 97 (19.1%) armed within 2 ms after the IRQ and 179 (35.3%) within 5 ms.

The replay reports a 19.72 ms mean compositor job and 4.57 ms mean kernel job retiring in the motion windows, with 23.98 CP ms per compositor job. The 2 ms and 5 ms replay sensitivities are 37.42 and 39.88 FPS. Those hold every other miss and the displayed frame count fixed; they are upper bounds for arming those frames earlier, not predictions for the next frames. Even the 5 ms estimate stays well below 60 FPS, so earlier compositor wakeups alone cannot close the gap. The next single test is the 745 MHz diagnostic OPP against this 465 MHz baseline.

#### gpu162, 745 MHz diagnostic OPP [H]

gpu162 added `gta4l-gpu-mhz=745` and `gta4l-gpu-thermal-dc=700` to gpu161's motion and display arguments, without `gta4l-gpu-thermal=1` because 745 forces the thermal monitor on (the configured line stays inside the 1,022-byte limit). It used 22 loops, NativeMetal `a3d56` and source `1baa9b8`. The BOOT image at `out/gta4l/combined2/boot-18-gpu162.img` (BOOT prefix `e911922f`, payload `a0f14521`, patched kernel `5deaee3c`, input kernel `5ebe0e94`) passed all 18 preflight gates, BOOT readback and the protected-partition checks. USB enumerated at 190 s; the 760 s watcher expired just before the automatic return, and the log shows the reset recovery at 735.6 s (about 766 s wall time). Generation 394 had 0 missing and 0 torn blocks.

- **Clock path:** the QFPROM speed bin was known (bin 2, support `0x4`), the Wi-Fi stack's VDDCX vote was 416, and the temperature stayed below the clamped 70 °C ceiling. PLL0 locked with `mode=c0000007 l=4d` (1490 MHz VCO), all loops 8–21 measured gfx3d at 745.0 MHz (`msel=745 mv=0`), and `bimc_gpu` remained 384 MHz. After the loops PLL0 was turned off and restored (`mode=00000000 l=3e`); the final idle sample reports 465 MHz. There were no GPU faults, rejections, flip timeouts, recoveries, clock failures, pending refusals, stale selections or thermal caps; `kickmax` was 17 µs and peak temperature 55.7 °C.
- **Loops 8–21, gpu161 against gpu162:**

| Metric | gpu161, 465 MHz | gpu162, 745 MHz | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 34.52 FPS | 38.64 FPS | +4.12 FPS (+11.9%) |
| One-refresh share | 37.96% | 50.83% | +12.87 pp |
| Flip gap over 34 ms | 15.39% | 11.11% | −4.28 pp |
| Flip gap p95 | 45.69 ms | 36.54 ms | −9.16 ms |
| Compositor GPU job | 14.40 ms | 10.85 ms | −3.55 ms (−24.7%) |
| Input p95 | 239.70 ms | 239.31 ms | −0.39 ms |
| First response | 177.04 ms | 183.02 ms | +5.98 ms |
| Home large redraw latched | 141.89 ms | 134.26 ms | −7.62 ms |
| Home first response tiny share | 64.3% | 42.9% | −21.4 pp |
| Motion compositor job | 19.72 ms | 14.24 ms | −5.49 ms |
| Motion kernel job | 4.57 ms | 4.55 ms | −0.02 ms |
| CP ms per compositor job | 23.98 ms | 18.60 ms | −5.38 ms |

- **Missed refreshes:** across loops 8–21 the total fell from 554 to 480. Their stage at the DPU IRQ was 48 with no validation yet (`req`), 0 in the queue, 426 waiting for the GPU fence (`fence`), 6 armed but not latched (`armed`) and 0 unknown. The fence stage remains 88.8% of misses. Of those 426, 45 armed within 2 ms and 119 within 5 ms. The replay's 5 ms fence-arm sensitivity rose from 39.88 to 42.14 FPS.
- **First response:** the +5.98 ms average is within the agreed 8 ms limit and includes the cursor artefact: fewer loops were answered first by the 1,000-pixel cursor redraw (42.9% against 64.3%), so more loops took the real large redraw as their first response. The large home redraw itself arrived 7.62 ms sooner, and input p95 was unchanged.
- **Reading:** 745 MHz is a real gain at native resolution and the diagnostic clock path works end to end, including PLL0 lock and restoration. The remaining misses are still predominantly GPU-fence misses, and the 5 ms sensitivity stays far below 60 FPS. The next single test keeps 745 MHz and enables the existing but hardware-untested NativeMetal runtime options (`gta4l-nm-reuse=1`, `gta4l-nm-merge=2`, `gta4l-nm-store-elide=1`) on bundle `a3d57`. Only if that changes the frame time beyond the observed boot spread will the options be isolated; otherwise the next work is the remaining full-screen compositor fill and CPU submission path.

#### gpu163, three NativeMetal runtime options at 745 MHz [H]

gpu163 kept 745 MHz and added `gta4l-nm-reuse=1 gta4l-nm-merge=2 gta4l-nm-store-elide=1` on NativeMetal bundle `a3d57` (CDHash `36672518`, patch `88f95162`). The redundant ceiling argument and button logging were dropped so the command line stayed inside the 1,022-byte limit (723 configured, 1,017 effective bytes, 5 bytes headroom); 745 MHz still clamps the thermal ceiling to 70 °C. The BOOT image at `out/gta4l/combined2/boot-18-gpu163.img` (BOOT prefix `9b0d0a19`, payload `e4ddedcb`, patched kernel `5deaee3c`, source `cbd9a1d`) passed all 18 gates, BOOT readback and protected checks. USB enumerated at 188 s and TWRP returned at 764 s. Generation 395 had 0 missing and 0 torn blocks. PLL0 locked (`l=4d`) and restored (`l=3e`), all 22 loops ran at 745 MHz, peak temperature was 56.0 °C, and no fault, rejection, timeout, recovery, clock failure or thermal cap occurred.

| Loops 8–21 | gpu162 | gpu163 | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 38.64 FPS | 38.68 FPS | +0.04 FPS |
| One-refresh share | 50.83% | 50.00% | −0.83 pp |
| Flip gap over 34 ms | 11.11% | 7.75% | −3.36 pp |
| Flip gap p95 | 36.54 ms | 35.65 ms | −0.88 ms |
| Compositor GPU job | 10.85 ms | 10.80 ms | −0.05 ms |
| Input p95 | 239.31 ms | 237.54 ms | −1.77 ms |
| First response | 183.02 ms | 186.87 ms | +3.85 ms |
| Home large redraw latched | 134.26 ms | 137.20 ms | +2.93 ms |
| CP ms per compositor job | 18.60 ms | 18.60 ms | 0.00 ms |

Total missed refreshes were 466 (gpu162: 480), with 40 no-request, 0 queued, 418 GPU-fence, 8 armed and 0 unknown. The 5 ms fence-arm sensitivity was 43.61 FPS (gpu162: 42.14).

**Reading.** The combination did not change the compositor's GPU work or swipe frame rate beyond run spread, so all three stay off and are not tested individually. The timing text channel printed only the occlusion records, so individual activation counts were not captured; with no measurable benefit, isolation runs are not justified. The next single test removes `gta4l-nm-timing=320` at 745 MHz, which otherwise emits four occlusion text lines every 10 s during the loops, to check whether that telemetry overhead costs frames.

#### gpu164, 745 MHz without periodic occlusion logging [H]

gpu164 removed `gta4l-nm-timing=320` from gpu162's 745 MHz configuration, also dropping the redundant ceiling arg and button logging, and ran NativeMetal `a3d57` (the newer telemetry-only bundle). The BOOT image at `out/gta4l/combined2/boot-18-gpu164.img` (BOOT prefix `ebb16907`, payload `f7223bcd`, patched kernel `5deaee3c`, source `c7fb0dc`) passed all 18 gates, BOOT readback and protected checks; the command line was 646 configured and 940 effective bytes. USB enumerated at 188 s and TWRP returned at 767 s. Generation 396 had 0 missing and 0 torn blocks. PLL0 locked (`l=4d`) and restored (`l=3e`), all 22 loops ran at 745 MHz, peak temperature was 56.6 °C, and no fault, cap or clock failure occurred. Only the single `ca` report line reached the NativeMetal log.

| Loops 8–21 | gpu162 | gpu164 | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 38.64 FPS | 38.31 FPS | −0.33 FPS |
| One-refresh share | 50.83% | 50.00% | −0.83 pp |
| Flip gap over 34 ms | 11.11% | 9.00% | −2.11 pp |
| Flip gap p95 | 36.54 ms | 38.85 ms | +2.32 ms |
| Compositor GPU job | 10.85 ms | 10.99 ms | +0.14 ms |
| Input p95 | 239.31 ms | 242.40 ms | +3.09 ms |
| First response | 183.02 ms | 196.43 ms | +13.41 ms |
| Home large redraw latched | 134.26 ms | 126.82 ms | −7.45 ms |
| CP ms per compositor job | 18.60 ms | 18.68 ms | +0.07 ms |

Total missed refreshes were 468, with 61 no-request, 0 queued, 403 GPU-fence, 4 armed and 0 unknown; the 5 ms fence-arm sensitivity was 43.01 FPS. **Reading:** removing the periodic occlusion text sends did not improve frame time; the changes are within the run spread (the first-response move is dominated by gesture variance, while the large home redraw was 7.4 ms sooner). Keep telemetry off for cleaner logs, but it is not a performance lever. The next screened test at 745 MHz enables `gta4l-fb-wide=2` and drops the old `ca-free-wakeup=1` and `gta4l-fb-defer=1` switches to check whether the copyback texel rate or Core Animation wakeup pacing is on the critical path.

#### gpu165, wide copyback and lean display flags at 745 MHz [H]

gpu165 kept 745 MHz and bundle `a3d57`, removed `gta4l-nm-timing=320`, `ca-free-wakeup=1` and `gta4l-fb-defer=1`, and added `gta4l-fb-wide=2` (8- and 16-byte integer texels for the byte copies). The BOOT image at `out/gta4l/combined2/boot-18-gpu165.img` (BOOT prefix `995e420b`, payload `8c7f2954`, patched kernel `5deaee3c`, source `98a1087`) passed all 18 gates, BOOT readback and protected checks. USB enumerated at 188 s and TWRP returned at 766 s. Generation 397 had 0 missing and 0 torn blocks. PLL0 locked (`l=4d`) and restored (`l=3e`), all 22 loops ran at 745 MHz, peak temperature was 56.0 °C, and no GPU fault, rejection, timeout, recovery, clock failure or thermal cap occurred.

| Loops 8–21 | gpu162 | gpu164 | gpu165 |
| --- | ---: | ---: | ---: |
| Swipe rate | 38.64 FPS | 38.31 FPS | 39.03 FPS |
| One-refresh share | 50.83% | 50.00% | 52.79% |
| Flip gap over 34 ms | 11.11% | 9.00% | 7.81% |
| Compositor GPU job | 10.85 ms | 10.99 ms | 10.80 ms |
| Motion kernel job | 4.55 ms | 4.63 ms | 3.77 ms |
| Input p95 | 239.31 ms | 242.40 ms | 236.89 ms |
| First response | 183.02 ms | 196.43 ms | 185.51 ms |
| Home large redraw latched | 134.26 ms | 126.82 ms | 123.93 ms |

Mean copyback time fell to 2.95 ms from 3.54 ms in gpu162, and the motion-window kernel job fell by 0.78–0.86 ms, consistent with the wider copy texels. The swipe-rate gain over gpu162 is only +0.39 FPS and below the 1.5 FPS isolation threshold, so the clock/display changes are not individually attributed. `gta4l-fb-defer=1` is ignored by asynchronous flips; `gta4l-fb-wide=2` is retained because it cuts the copy job without changing pixels. The lean configuration is the best measured result so far and the candidate for default promotion.

#### gpu166, default 745 MHz and thermal recovery [H]

Source `65b0d84` makes 745 MHz the default for mode 6, selects PLL0 automatically after the Wi-Fi CX vote, caps to 465 MHz on thermal trips or invalid samples and returns to 745 MHz after cooling. gpu166 removed `gta4l-gpu-mhz=745` from the command line, kept `gta4l-fb-wide=2`, set `gta4l-gpu-thermal-dc=530`, and paused at loop 10 with `gta4l-touch-cool=10 gta4l-touch-cool-max=300`. It used bundle `a3d57` and 22 loops. The BOOT image at `out/gta4l/combined2/boot-18-gpu166.img` (BOOT prefix `04456aa8`, payload `09234c45`, patched kernel `0eba08c4`, input kernel `9786b07c`, source `65b0d84`) passed all 18 gates, BOOT readback and protected checks; the command line was 680 configured and 974 effective bytes. USB enumerated at 190 s and TWRP returned at 763 s. Generation 398 had 0 missing and 0 torn blocks. No GPU fault, rejection, timeout, recovery, clock failure, pending refusal or stale selection occurred.

- **Automatic default:** PLL0 locked (`mode=c0000007 l=4d`) during boot without any touch-script request. Idle samples from t=17 to t=21 reported 745 MHz, and loops 0–1 measured 745 MHz.
- **Cap:** `metal thermal capped: gpu=53.2C ceiling=53.0C gfx3d 465 MHz caps=1` at t=22, during loop 2. Loops 3–9 measured 465 MHz (`msel=465 mv=0`). The loop-2 clock sample crossed the selection change (`mhz=465 gfx3d=745000 msel=745`); it is excluded from the comparison.
- **Release:** `touch cool start loop 10 capped=1 gpu-dc=476`; `metal thermal released: gpu=42.9C ceiling=53.0C gfx3d 745 MHz caps=1`; `touch cool done loop 10 capped=0 waited=15s gpu-dc=429 mhz=745`. All loops 10–21 measured 745 MHz with valid samples. The final idle sample reports `capped=0 caps=1 mhz=745`, so the GPU stays at the default after the loops. Peak recorded temperature was 55.4 °C.
- **Performance, loops 10–21 against gpu165 loops 8–21:** swipe rate 38.99 vs 39.03 FPS, compositor GPU job 10.93 vs 10.80 ms, motion kernel job 3.93 vs 3.77 ms, one-refresh share 51.2% vs 52.8%, input p95 238.0 vs 236.9 ms, first response 177.8 vs 185.5 ms. This confirms the default path matches the explicit 745 MHz runs.

**Reading.** 745 MHz with wide copyback is the verified normal configuration, with working automatic selection and thermal recovery. Further native-resolution gains are outside the tested clock and runtime switches: 600 and 745 MHz both plateau near 39 FPS, and the remaining frame interval is the serialized compositor CPU/GPU work rather than the GPU clock alone. Reaching 60 FPS at 1200×2000 would require deeper NativeMetal CPU/command-submission work or an owner decision on an optional lower internal resolution.

#### gpu167–169, compositor submission and visible flicker [H]

All three 22-loop boots used native 1200×2000, a 745 MHz selection, wide copyback and `gta4l-nm-timing=320 gta4l-nm-pt2=1 gta4l-nm-nooc=1 gta4l-nm-directlog=1 gta4l-nm-ws-async=1`. gpu169 added `gta4l-nm-occlude=0`. Each `out/gta4l/combined2/boot-18-gpuNNN.img` passed 18 preflight gates, BOOT readback and protected checks. Kernel SHA-256 prefixes were `9786b07c` before packaging and `0eba08c4` embedded. Generations 399–401 had zero missing or torn blocks. No GPU fault, rejection, flip timeout or clock failure appeared. gpu169 briefly capped at 107.6 s on an invalid temperature sample and released at 108.6 s, before the gestures.

| Measure | gpu167 | gpu168 | gpu169 |
| --- | ---: | ---: | ---: |
| Bundle / board source | a3d58 / `0e1e4a8` | a3d59 / `0511337` | a3d59 / `0511337` |
| BOOT / payload | `f80dfde2` / `bd5ffd97` | `29e57aeb` / `00bb6575` | `d05ec0bc` / `d63a02aa` |
| USB / TWRP return (s) | 190 / 769 | 190 / 763 | 189 / 766 |
| Swipe FPS | 39.46 | 41.85 | 36.30 |
| One refresh | 54.4% | 66.4% | 51.2% |
| First response (ms) | 194.4 | 169.2 | 171.9 |
| Motion compositor / kernel job (ms) | 13.94 / 3.80 | 14.84 / 4.04 | 20.89 / 3.95 |
| Commit wall time (ms, final pt) | 9.13 | 4.37 | 2.89 |
| Copy-back pending or unknown at reuse (whole boot) | 0 | 114 | 200 |

Replay the motion medians for loops 8–21 using the explicit selection-only mode. All three runs omitted hardware frequency sampling (`mhz=745 gfx3d=0 msel=0 mv=4`). The normal comparison continues to require a valid frequency measurement.

```sh
python3 scripts/gta4l_gpu_pacing.py --selection-only --base "745:$LOGS/gpu167/log.log" --test "745:$LOGS/gpu168/log.log"
python3 scripts/gta4l_gpu_pacing.py --selection-only --base "745:$LOGS/gpu168/log.log" --test "745:$LOGS/gpu169/log.log"
```

gpu167 stayed inline. gpu168 relaxed the wait on non-present buffers and recorded 1,992 inline submissions against 5,408 commits. Its batch timing measured 3.59 ms in occlusion and 2.20 ms cleaning about 5,431 KiB of non-IOSurface imports. Disabling occlusion removed the CPU cost, but each motion compositor job grew by 6.05 ms. Keep occlusion on.

The owner observed frequent black flickers in gpu169 and had not watched the earlier runs. The relaxed submission wait can let a swap reach the kernel before its producer. The increase in `back_reuse` makes the ordering worth checking. This count includes unreadable fence state, and a later fence can still correctly order a swap. Neither this count nor the absence of GPU faults establishes what appeared on the panel. The older gpu56 failures also included rejected batches. Treat gpu168's throughput as provisional. Commit `8d5a5a0` gates offload on the main thread, a hooked finish method and a recent external update. Verify the gate and visual behavior separately.

#### Checking for black flashes during motion [S]

The optional frame audit retains the 8×10 tile hashes. A bright image, a black image and a different bright image can evade an exact hash reversal. The same pixel reads now count samples with all three colour components below 16, ignoring alpha. A tile with at most 25% dark samples arms the check. A transition to at least 75% dark for one to three audited frames followed by at most 25% dark counts one return. Mixed tiles and longer dark intervals reset it. `pulse f` names the zero-based return frame. `black` totals are cumulative through the named count, including returns after the first 64 event lines.

This tests sampled memory in the flip worker after latch and before copy-back. An intentional animation can trigger it. A flash confined to scanout, a small region or a frame outside the sample window can escape it. Audit overhead changes timing, so use a separate run for sustained performance. Host checks covered the thresholds, alpha, startup, short and sustained dark intervals with the generated helpers under ASan/UBSan. The 22H390 defconfig, tree and kernel build produced `kernel/kernel.macho` (SHA-256 prefix `c081b81b`).

#### Bounded frame audit and occlusion work [S]

`gta4l-frame-audit=2` samples the first 1,280 frames with the continuous audit's thresholds, then stops requesting the verification callback for this purpose. The independent damage check remains available. Require the fifth summary and `fa=0/0/0` on every measured `touch post` line before comparing later motion with an unaudited boot. The later frames have no pulse coverage.

NativeMetal patch `80f79fd8` on `7b8620c` stops reading geometry for blended draws after the last potentially opaque pipeline bind. A later opaque cover is required to remove such a draw. Destination dependencies and state operations stay in the plan. Each analyzed indexed quad can read one bounded index span, one matrix and four unique positions. The previous code performed six index reads, one matrix read and six position reads per quad. All reuse ends at the draw boundary.

The patch applied cleanly against the pinned component. In the patched NativeMetal checkout, `cargo test -p metal-plan --lib --offline` passed 84 tests and `cargo test -p native-metal-v2-ffi --lib --offline batch_stage_tests` passed seven. The 21-layer fixture retained the gradient and all 17 blended layers with 24 buffer reads. A temporary differential test enumerated all 4,096 six-quad sequences using the Cartesian product of full/partial geometry and opaque/blended pipelines. The per-draw trace bytes, removal counts and removed pixel totals matched the previous patch `c04f9bf1` (combined SHA-256 prefix `60a0dc8e60e3`). These host checks do not measure tablet performance.

#### gpu170, guarded submission and continuous black-frame check [H]

The macOS 26 artifact from run `51987964493` used board revision `8d5a5a0`, NativeMetal `7b8620c`, patch `c04f9bf1`, signed binary `b5692bd8` and CDHash `f37bc536` (a3d60). Kernel source `98d3b45` added the pulse check. The image at `out/gta4l/combined2/boot-18-gpu170.img` (BOOT `3d001aa8`, payload `81a5eb60`, input kernel `c081b81b`, embedded kernel `ad0bde1e`) passed 18 gates with 1,016 effective argument bytes. BOOT readback and protected partition checks passed. The SM-T505N reached Apple USB at 189 s and TWRP at 767 s. Generation 402 had all 22 loops, zero missing or torn blocks (decoded log SHA-256 prefix `f7fd19891879`).

The owner reported no more flicker. The final complete summary covered 4,608 frames with zero black returns. There were 310 frames with exact tile reversals (792 tiles), including two large reversals with a gap of over a second on one side. Across the entire log the largest reversal with both gaps under 100 ms was 17 of 80 tiles. Zero black returns cannot rule out optical flashes or establish which earlier change caused them. All four home checkpoints differed from gpu167 only in the top 12 sampled rows.

All 4,775 flips used exact fences with no pending or unknown copy-back at reuse, VM fault, rejection, recovery, CPU fallback, flip failure or timeout. The last commit report had 4,470 commits and 4,471 inline submissions. These counters do not pair one to one. There is no sign of the broad offload seen in gpu168. Leave unguarded submission disabled.

On the gpu167 configuration with occlusion enabled, add `gta4l-frame-audit=1 gta4l-clk-measure=1`. The measured clock was 744.994–745.006 MHz, peak temperature 55.1 °C, no cap. Replay with `python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu165/log.log" --test "745:$LOGS/gpu170/log.log"`. The audit ran on 1,842 frames in loops 8–21 and cost a median 4.48 ms per frame across those loops. The resulting 32.53 FPS is diagnostic only. The final batch window spent 3.10 ms analyzing occlusion and 2.09 ms on cache maintenance. The 27 non-IOSurface roots averaged 2,032 KiB in buffers, 1,027 KiB in textures and 2,334 KiB in other resources. No managed imports were reported.

#### Split cache maintenance [S]

NativeMetal patch `bafa14f4` on `7b8620c` adds an opt-in comparison of `gta4l-nm-batch=6` against `=2`. It uses the existing coalesced spans only while leases are pinned and the device mutex is released. For at least 1 MiB it divides the work near the byte midpoint, splitting a range only at a 64-byte boundary. Both callbacks keep the existing cache clean and barrier. The synchronous dispatch joins them before the address-space generation check, cache bookkeeping or GPU submit. The `b3` suffix `pN` counts batches sent through this path, including cases where the scheduler runs both callbacks on one thread.

The patch applied against a clean index. In NativeMetal, `cargo test -p native-metal-v2-ffi --lib --offline -- --test-threads=1` passed 61 tests including 384 boundary cases and validation of the cache-line union. An isolated host harness linked the Apple callback branch to the toolchain's Linux libdispatch and passed both split tests. Neither host result validates cache visibility or scheduling on the tablet. The board GPU suite also passed.

#### gpu171, bounded black-frame audit and geometry-skipping occlusion [H]

The macOS 26 artifact from run `51990207791` used board revision `7213cc4`, NativeMetal `7b8620c`, patch `80f79fd8`, signed binary `ec4bd64c` and CDHash `baaa70d1` (a3d61). Kernel source `06d89d8` added the bounded frame audit; the tree kernel was `39d283c0`, the patched input `525c6acc` and the embedded kernel `7dd49352`. The image at `out/gta4l/combined2/boot-18-gpu171.img` (BOOT `cb6bc6fb`, payload `74ebea93`) passed 18 gates with 996 effective argument bytes, BOOT readback and protected checks; p69 changed from `bfdbde0b` to `540e4873`. The SM-T505N reached Apple USB at 190 s and returned to TWRP at about 764 s. Generation 403 had all 22 loops with zero missing or torn blocks (decoded log SHA-256 prefix `09114a6e1088`).

The boot kept native 1200×2000, 745 MHz selection, wide copyback and the gpu167 timing arguments (`gta4l-nm-timing=320 gta4l-nm-pt2=1 gta4l-nm-nooc=1 gta4l-nm-directlog=1`), removed `gta4l-nm-ws-async=1` and `gta4l-nm-occlude=0`, and used `gta4l-frame-audit=2 gta4l-clk-measure=1`. Loops 8–21 measured 744.994–745.006 MHz. No thermal cap occurred, peak temperature was 55.7 °C, and no GPU fault, rejection, recovery, flip timeout or copy-back pending at reuse appeared. All 5,533 flips used exact fences.

The bounded audit stopped sampling after its fifth summary at 423.1 s: `frames=1280 flip_frames=107 flip_tiles=267 same_surface=1 copybacks=1278`, with `black frames=1280 returns=0 tiles=0 peak=0`. Every `touch post` line from loop 6 through loop 21 reported `fa=0/0/0`, so the audit hook was inactive throughout measured loops 8–21. The continuous audit's 4.48 ms per-frame cost is absent from those loops.

The new occlusion code reduced CPU time in `b2` while cleaning the same resource volume. At 470.3 s and 615.8 s, `o` was 2,543 and 2,433 µs versus gpu170's 3,139 and 3,096 µs, with pin `p` 116/114 vs 119/104 µs and cleaned roots `h` 26/5,203 KiB and 25/5,335 KiB vs 27/5,080 KiB and 27/5,393 KiB. Occlusion time fell by about 0.6 ms per batch (19–21%) with no change in cleaned bytes beyond run spread.

| Loops 8–21 | gpu165 | gpu170 | gpu171 |
| --- | ---: | ---: | ---: |
| Swipe rate | 39.03 FPS | 32.53 FPS | 40.00 FPS |
| One-refresh share | 52.79% | 34.70% | 54.33% |
| Flip gap over 34 ms | 7.81% | 26.55% | 5.33% |
| Flip gap p95 | 36.56 ms | 45.98 ms | 33.94 ms |
| Compositor GPU job | 10.80 ms | 10.99 ms | 11.05 ms |
| Motion WS job | 13.86 ms | 14.76 ms | 14.68 ms |
| Motion kernel job | 3.77 ms | 3.88 ms | 3.89 ms |
| Input p95 | 236.89 ms | 241.71 ms | 237.54 ms |
| First response | 185.51 ms | 167.95 ms | 182.74 ms |
| CP ms per WS job | 17.46 ms | 18.49 ms | 18.41 ms |

Replay the measured clocks:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu165/log.log" --test "745:$LOGS/gpu171/log.log"
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu170/log.log" --test "745:$LOGS/gpu171/log.log"
```

**Reading.** The bounded audit removed the continuous audit overhead and restored the measured swipe rate to 40.00 FPS with `fa=0/0/0` in loops 8–21. The NativeMetal geometry skip cut occlusion batch time from 3.10–3.14 ms to 2.43–2.54 ms without increasing cache maintenance; keep occlusion enabled. The +0.97 FPS against gpu165 is below the 1.5 FPS isolation threshold and the run still enabled timing flags, so the frame-rate difference is not attributed to one change. The next boot enables `gta4l-nm-batch=6` to measure split cache cleaning, with per-gesture logging from `16bfc85` breaking down the four gestures.

#### gpu172, split cache cleaning and per-gesture pacing [H]

The macOS 26 artifact from run `51992456928` used NativeMetal `7b8620c`, patch `bafa14f4`, signed binary `f372c780` and CDHash `d5a10d79` (a3d62), packaged on board revision `440346f`; the kernel carried the per-gesture logging from `16bfc85`. The tree kernel was `b9c21a82`, the patched input `0083c0f2` and the embedded kernel `06fcbeec`. The image at `out/gta4l/combined2/boot-18-gpu172.img` (BOOT `a7ed3c01`, payload `b612eeb8`) passed 18 gates with 996 effective argument bytes, BOOT readback and protected checks; p69 changed from `540e4873` to `70ae6d03`. The SM-T505N reached Apple USB at 190 s and returned to TWRP at 764 s. Generation 404 had all 22 loops with zero missing or torn blocks (decoded log SHA-256 prefix `86adf40e0ceaa01d`).

The boot matched gpu171 except for `gta4l-nm-batch=6` in place of `=2`, the new a3d62 bundle and the gesture-logging kernel. Loops 8–21 measured 744.994–745.004 MHz with no thermal cap (peak 55.4 °C), fault, rejection, recovery or timeout. All 5,294 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`.

**Split cache cleaning.** Both batch reports used the split path on every recorded batch (`p1964` with `n1964`, `p2636` with `n2636`). Cache-clean stage `bs c` fell from gpu171's 2,167–2,190 µs to 1,639–1,905 µs with the same roots and bytes (27 roots, 5,207 KiB vs 25 roots, 5,335 KiB), saving 0.28–0.53 ms per batch. Occlusion (`o` 2,401–2,530 µs), pin (`p` 115–117 µs), PM4 emission (`e` 1,128 µs) and submit (`k` 635 µs) stayed in range. Commit wall mean / pre-handoff mean fell from gpu171's 8,178/8,108 µs to 7,742/7,671 µs.

**Bounded audit.** The fifth summary at 439.4 s covered `frames=1280 flip_frames=85 flip_tiles=334 same_surface=3 copybacks=1278`, with `black frames=1280 returns=0 tiles=0 peak=0`. Loop 6 still sampled 63 frames (`fa=63/4449/9509`); loop 7 through loop 21 reported `fa=0/0/0`, so measured loops 8–21 had no audit overhead.

| Loops 8–21 | gpu171 | gpu172 | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 40.00 FPS | 41.05 FPS | +1.06 FPS |
| One-refresh share | 54.33% | 57.15% | +2.82 pp |
| Flip gap over 34 ms | 5.33% | 5.88% | +0.55 pp |
| Flip gap p95 | 33.94 ms | 34.08 ms | +0.14 ms |
| Compositor GPU job | 11.05 ms | 11.49 ms | +0.44 ms |
| Motion WS job | 14.68 ms | 14.75 ms | +0.07 ms |
| Motion kernel job | 3.89 ms | 4.03 ms | +0.14 ms |
| Input p95 | 237.54 ms | 239.09 ms | +1.56 ms |
| First response | 182.74 ms | 190.62 ms | +7.88 ms |
| Home large redraw | 126.36 ms | 124.64 ms | −1.72 ms |
| Cache clean stage (`bs c`) | 2.17–2.19 ms | 1.64–1.91 ms | −0.28 to −0.53 ms |
| Commit wall / pre-handoff mean | 8.18 / 8.11 ms | 7.74 / 7.67 ms | −0.44 ms |

Per-gesture medians over loops 8–21 (each reconciles with the loop motion totals):

| Gesture | Swipe FPS | WS job | Kernel job |
| --- | ---: | ---: | ---: |
| Widgets | 37.50 | 19.79 ms | 4.61 ms |
| Back | 43.45 | 15.43 ms | 3.59 ms |
| Search | 38.40 | 15.55 ms | 5.00 ms |
| Home | 44.35 | 10.06 ms | 3.41 ms |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu171/log.log" --test "745:$LOGS/gpu172/log.log"
```

**Reading.** Split cleaning did not halve the stage or frame time, but the `bs c` stage fell by 0.28–0.53 ms and commit wall by 0.44 ms on every split batch, with no fault or ordering regression; keep `gta4l-nm-batch=6` as a candidate pending a second run. The +1.06 FPS gain is below the 1.5 FPS isolation threshold. The gesture split shows where the remaining budget goes: the widget page has a 19.8 ms compositor job and Search has a 15.5 ms compositor plus 5.0 ms kernel job, while Home already reaches 44.35 FPS with a 10.1 ms compositor job. The next optimization should target the widget-page compositor job and the per-batch CPU stages, not the GPU clock.

#### gpu173, write-tracked shared arena cleaning [H]

The macOS 26 artifact from run `52000306227` used board revision `f35e0ba`, NativeMetal `7b8620c` and patch `09eae81e` (a3d63); the kernel source and tree hashes matched gpu172 (`16bfc85`, tree `b9c21a82`, patched input `0083c0f2`, embedded kernel `06fcbeec`). The image at `out/gta4l/combined2/boot-18-gpu173.img` (BOOT `46bdb3b4`, payload `533387cb`) passed 18 gates with 996 effective argument bytes, BOOT readback and protected checks; p69 changed from `70ae6d03` to `cfe73d91`. The SM-T505N reached Apple USB at 188 s and returned to TWRP at 762 s. Generation 405 had all 22 loops with zero missing or torn blocks (decoded log SHA-256 prefix `891c4dd4ffcdb4f5`).

The boot matched gpu172 exactly; only the a3d63 bundle changed. Loops 8–21 measured 744.994–745.004 MHz with no thermal cap (peak 54.4 °C), fault, rejection, recovery or timeout. All 5,276 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=121`, `flip_tiles=337`, `same_surface=7`; `fa=0/0/0` from loop 6 through loop 21.

**Range cleaning.** Shared descriptor and data arena chunks now mark only the byte ranges each command buffer allocates. The non-IOSurface other-kind root in `b3` fell from 2 roots/2,336–2,337 KiB to 1 root/36–37 KiB, and total cleaned roots fell from 5,110–5,207 KiB to 3,054–3,103 KiB. `bs c` fell from gpu172's 1,639–1,905 µs to 1,078–1,260 µs (0.56–0.65 ms per batch), and commit wall mean and pre-handoff mean fell from 7,742/7,671 µs to 7,387/7,315 µs.

| Loops 8–21 | gpu172 | gpu173 | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.05 FPS | 39.37 FPS | −1.68 FPS |
| One-refresh share | 57.15% | 53.66% | −3.49 pp |
| Flip gap over 34 ms | 5.88% | 7.41% | +1.52 pp |
| Flip gap p95 | 34.08 ms | 36.23 ms | +2.15 ms |
| Compositor GPU job | 11.49 ms | 11.70 ms | +0.22 ms |
| Motion WS job | 14.75 ms | 15.12 ms | +0.37 ms |
| Motion kernel job | 4.03 ms | 4.12 ms | +0.08 ms |
| Input p95 | 239.09 ms | 245.31 ms | +6.22 ms |
| First response | 190.62 ms | 184.11 ms | −6.51 ms |
| Cache clean stage (`bs c`) | 1.64–1.91 ms | 1.08–1.26 ms | −0.56 to −0.65 ms |
| Commit wall / pre-handoff mean | 7.74 / 7.67 ms | 7.39 / 7.32 ms | −0.36 ms |
| Cleaned non-IOSurface bytes | 5,110–5,207 KiB | 3,054–3,103 KiB | −2,056 KiB |
| Missed refreshes on GPU fence | 388 | 432 | +44 |

Per-gesture medians over loops 8–21:

| Gesture | gpu172 FPS | gpu173 FPS | gpu173 WS / kernel job |
| --- | ---: | ---: | ---: |
| Widgets | 37.50 | 37.50 | 19.87 / 4.58 ms |
| Back | 43.45 | 41.05 | 16.18 / 3.67 ms |
| Search | 38.40 | 38.77 | 15.57 / 5.03 ms |
| Home | 44.35 | 40.80 | 10.62 / 3.40 ms |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu172/log.log" --test "745:$LOGS/gpu173/log.log"
```

**Reading.** Range tracking did what it was meant to do: the shared descriptor arena's per-batch clean shrank to the written slices, cutting ~2 MiB and ~0.6 ms per batch and ~0.36 ms of commit wall, with zero black returns or faults. The single gpu173 run still measured 1.68 FPS lower with more GPU-fence misses, so the frame-rate change is treated as run/workload variation rather than a CPU regression; keep the range tracking and repeat the comparison in gpu174. The upstream PR #100 bundle (direct-mapped `batch_builder` lookups, read-only `GlobalAddr` reorder, 256 MiB compute SSBO threshold) is the next isolated test.

#### gpu174, upstream PR #100 and best measured result [H]

The macOS 15 artifact from run `52002455962` used board revision `b0088fe`, NativeMetal `7b8620c` and patch `aead01fc` (a3d64, PR #100 applied); the kernel source and tree hashes matched gpu172/gpu173 (`16bfc85`, tree `b9c21a82`, patched input `0083c0f2`, embedded kernel `06fcbeec`). The image at `out/gta4l/combined2/boot-18-gpu174.img` (BOOT `2fdfd2a6`, payload `17723469`) passed 18 gates with 996 effective argument bytes, BOOT readback and protected checks; p69 changed from `cfe73d91` to `513dd560`. The SM-T505N reached Apple USB at 189 s and returned to TWRP at 768 s. Generation 406 had all 22 loops with zero missing or torn blocks (raw log window SHA-256 prefix `821284e3c4e31b86`, decoded log prefix `31b2b78ccbb433b5`).

The boot matched gpu173 except for the a3d64 bundle. Loops 8–21 measured 744.994–745.006 MHz with no thermal cap (peak 55.4 °C), fault, rejection, recovery or timeout. All 5,541 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=93`, `flip_tiles=291`, `same_surface=0`; `fa=0/0/0` from loop 6 through loop 21.

**CPU stages.** `bs` at the final comparable window was `a2703/731/124 s104 e1121 c1179/1 k613 r25/2884 l131/63` against gpu173's `a2750/763/132 s113 e1130 c1260/1 k619 r26/3054 l136/65`. Commit wall mean / pre-handoff mean fell from gpu173's 7,387/7,315 µs to 7,141/7,069 µs (gpu172: 7,742/7,671 µs).

| Loops 8–21 | gpu172 | gpu173 | gpu174 | Δ vs gpu172 |
| --- | ---: | ---: | ---: | ---: |
| Swipe rate | 41.05 FPS | 39.37 FPS | 41.25 FPS | +0.20 FPS |
| One-refresh share | 57.15% | 53.66% | 58.96% | +1.81 pp |
| Flip gap over 34 ms | 5.88% | 7.41% | 5.80% | −0.09 pp |
| Flip gap p95 | 34.08 ms | 36.23 ms | 34.71 ms | +0.63 ms |
| Compositor GPU job | 11.49 ms | 11.70 ms | 10.90 ms | −0.59 ms |
| Motion WS job | 14.75 ms | 15.12 ms | 14.46 ms | −0.29 ms |
| Motion kernel job | 4.03 ms | 4.12 ms | 3.94 ms | −0.10 ms |
| Input p95 | 239.09 ms | 245.31 ms | 240.29 ms | +1.20 ms |
| First response | 190.62 ms | 184.11 ms | 173.90 ms | −16.72 ms |
| Home first response | 122.17 ms | 116.55 ms | 84.34 ms | −37.84 ms |
| Commit wall / pre-handoff mean | 7.74 / 7.67 ms | 7.39 / 7.32 ms | 7.14 / 7.07 ms | −0.60 ms |
| Missed refreshes on GPU fence | 388 | 432 | 392 | +4 |

Per-gesture medians over loops 8–21:

| Gesture | gpu172 FPS | gpu174 FPS | gpu174 WS / kernel job |
| --- | ---: | ---: | ---: |
| Widgets | 37.50 | 38.82 | 19.55 / 4.61 ms |
| Back | 43.45 | 44.00 | 14.38 / 3.40 ms |
| Search | 38.40 | 39.23 | 15.51 / 4.97 ms |
| Home | 44.35 | 41.51 | 9.88 / 3.28 ms |

Home's tiny-redraw share was 71.4% on gpu174 versus 21.4% on gpu172 and 35.7% on gpu173, so its median is not a matched-workload comparison.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu172/log.log" --test "745:$LOGS/gpu174/log.log"
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu173/log.log" --test "745:$LOGS/gpu174/log.log"
```

**Reading.** gpu174 is the best aggregate result so far: 41.25 FPS, 58.96% one-refresh share, 10.90 ms compositor GPU job, 7.14 ms commit wall, zero black returns/faults. Against gpu173 (the isolated PR #100 comparison) it gained 1.88 FPS, cut the compositor GPU job by 0.80 ms and commit wall by 0.25 ms; against gpu172 it gained 0.20 FPS with the range-clean CPU savings still in place. The isolated 0.20 FPS gain over gpu172 is below the isolation threshold and part of the GPU-job drop is run variation, but every change lowered measured CPU cost with no correctness signal, so keep range tracking, `gta4l-nm-batch=6` and PR #100. Widgets remains the slowest gesture at 38.82 FPS with a 19.5 ms compositor GPU job; Search is second at 39.23 FPS.

#### gpu175, opt-in 950 MHz GPU clock [H]

The boot used source `4daf5c7` (kernel input `64e791d3`, patched `082462c1`), bundle a3d64 and gpu174's command line plus `gta4l-gpu-mhz=950` (payload `65c01eff`, BOOT `80a631d6`, 1,014 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `513dd560` to `0862741f`. The SM-T505N reached Apple USB at 189 s and returned to TWRP at 768 s. Generation 407 had all 22 loops with zero missing or torn blocks (raw log window SHA-256 prefix `4b03c98cd537b16d`, decoded log prefix `0d71e91df7d92fc3`).

PLL0 locked at the 950 MHz target (`l=62`, mode `c0000007`). Loops 8–21 measured 949.992–950.006 MHz with no thermal cap (peak 56.3 °C), fault, rejection, recovery or timeout. All 5,437 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=96`, `flip_tiles=255`, `same_surface=10`; `fa=0/0/0` from loop 7 through loop 21.

| Loops 8–21 | gpu174 (745 MHz) | gpu175 (950 MHz) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 41.52 FPS | +0.27 FPS |
| One-refresh share | 58.96% | 59.85% | +0.89 pp |
| Flip gap over 34 ms | 5.80% | 5.88% | +0.09 pp |
| Flip gap p95 | 34.71 ms | 34.68 ms | −0.03 ms |
| Compositor GPU job | 10.90 ms | 10.09 ms | −0.81 ms |
| Motion WS job | 14.46 ms | 12.90 ms | −1.56 ms |
| Motion kernel job | 3.94 ms | 3.97 ms | +0.04 ms |
| Input p95 | 240.29 ms | 235.40 ms | −4.89 ms |
| First response | 173.90 ms | 194.51 ms | +20.61 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 7.04 / 6.96 ms | −0.10 / −0.11 ms |
| Missed refreshes on GPU fence | 392 | 365 | −27 |

Per-gesture medians over loops 8–21:

| Gesture | gpu174 FPS | gpu175 FPS | gpu175 WS / kernel job |
| --- | ---: | ---: | ---: |
| Widgets | 38.82 | 35.00 | 18.18 / 4.59 ms |
| Back | 44.00 | 45.52 | 13.49 / 3.51 ms |
| Search | 39.23 | 39.23 | 13.91 / 4.89 ms |
| Home | 41.51 | 42.47 | 8.64 / 3.40 ms |

Home's tiny-redraw share was 14.3% on gpu175 versus 71.4% on gpu174, so its median is not a matched-workload comparison. The final `bs` line was `a2508/699/119 s99 e1117 c1207/1 k591 r25/2915 l131/631`, against gpu174's `a2703/731/124 s104 e1121 c1179/1 k613 r25/2884 l131/63`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "950:$LOGS/gpu175/log.log"
```

**Reading.** 950 MHz locks and runs safely for a full boot, cutting the compositor GPU job by 0.81 ms and motion WS job by 1.56 ms, but the 0.27 FPS aggregate gain is below the 1.5 FPS isolation threshold and the owner saw no smoothness change. The remaining cost is CPU/WS serialization and fixed per-frame work, not the GPU clock; keep 745 MHz as default and 950 MHz opt-in. Next, gpu176 adds the opt-in `gta4l-ddr-max=1` BIMC 1804 MHz RPM vote at 950 MHz (dropping `gta4l-nm-pt2=1` to stay inside the argument budget) to test whether memory bandwidth limits the GPU and copy-back jobs.

#### gpu176, BIMC 1804 MHz vote acknowledged but DDR unchanged [H]

The boot used source `6ca9991` (kernel input `8b93078b`, patched `ed80701c`), bundle a3d64, and gpu175's command line minus `gta4l-nm-pt2=1` plus `gta4l-ddr-max=1` (payload `145b8e44`, BOOT `9432f7e7`, 1,015 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `0862741f` to `15ac110a`. The SM-T505N reached Apple USB at 188 s and returned to TWRP at 769 s. Generation 408 had all 22 loops with zero missing or torn blocks (raw log window SHA-256 prefix `f170576ce6811d63`, decoded log prefix `6a205be98e73dd2c`).

PLL0 locked at 950 MHz (`l=62`); loops 8–21 measured 949.994–950.006 MHz with no thermal cap (peak 56.6 °C), fault, rejection, recovery or timeout. All 5,431 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=103`, `flip_tiles=252`, `same_surface=1`; `fa=0/0/0` from loop 6 through loop 21.

The RPM acknowledged the new vote: `rpm-vote bimc-max state=0 type=0x326b6c63 id=0 key=0x7a484b value=1804000 sent=1 got=1 result=1`. However every `metal cpu` sample from t=0 through t=40 still read `ddr=1555MHz`, so the memory-controller clock never changed. The likely cause is that Linux `clk-smd-rpm.c` enables RPM clock scaling (`QCOM_SMD_RPM_MISC_CLK`, id `2`, key `ENABLE`, active and sleep sets) before rate votes take effect; this boot sent no scaling-enable vote.

| Loops 8–21 | gpu175 (950) | gpu176 (950 + vote) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.52 FPS | 40.57 FPS | −0.95 FPS |
| One-refresh share | 59.85% | 58.07% | −1.77 pp |
| Flip gap p95 | 34.68 ms | 35.71 ms | +1.02 ms |
| Compositor GPU job | 10.09 ms | 9.95 ms | −0.15 ms |
| Motion WS job | 12.90 ms | 12.97 ms | +0.07 ms |
| Commit wall / pre-handoff mean | 7.04 / 6.96 ms | 7.13 / 7.05 ms | +0.08 / +0.09 ms |
| Missed refreshes on GPU fence | 365 | 362 | −3 |

Per-gesture medians over loops 8–21: Widgets 34.64 FPS, Back 46.00, Search 38.40, Home 40.36; Home's tiny-redraw share was 42.9% versus 14.3% on gpu175. The 0.95 FPS change is single-run/workload variation and cannot be attributed to the DDR vote because the DDR clock remained at 1555 MHz. The owner reported somewhat noticeable smoothness during this boot, but the aggregate numbers do not confirm a frame-rate gain; the next boot must verify the actual DDR clock before drawing conclusions.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "950:$LOGS/gpu175/log.log" --test "950:$LOGS/gpu176/log.log"
```

**Reading.** The RPM accepted the BIMC rate request but did not apply it: DDR stayed at 1555 MHz. gpu177 will first send the two scaling-enable votes (`MISC_CLK` id 2, key `ENABLE`=1, active and sleep) and then the BIMC 1804 MHz active vote; success requires `metal cpu` to report `ddr=1804MHz`.

#### gpu177, RPM scaling enabled and DDR reached 1805 MHz, then panic [H]

The boot used source `cecbe69` (kernel input `9f690d52`, patched `8fb77198`), bundle a3d64, and gpu176's command line (payload `4412eced`, BOOT `204c3a50`, 1,015 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `15ac110a` to `e9dfc0ed`. The SM-T505N left TWRP but never reached Apple USB; the first boot attempt showed a kernel panic, and a second boot attempt showed a black screen and then rebooted without panic text. Generation 410 captured 405 blocks / 106,891 bytes with zero missing or torn blocks (raw log window SHA-256 prefix `eafe21676bdda8f1`, decoded log prefix `d30ce0ba37c4d644`); the persistent log ends at 163.43 s.

Both scaling-enable votes and the BIMC rate vote were acknowledged (`result=1`), and the rate vote took effect: PLL0 locked at 950 MHz (`l=62`) and `metal cpu` reported **`ddr=1805MHz`** at t=0 (50.8 s) and t=4 (119.3 s), versus 1555 MHz in gpu176. However, the boot slowed sharply before the panic: the 28 MB modem segment `idx=22` finished at 114.3 s (gpu176: 53.8 s), `w3-efs modemst1` at 136.9 s (gpu176: 59.0 s), and `w3-preload` at 163.1 s (gpu176: 64.7 s). After `pas-auth ok` and `mpss-state t=0 item=absent` at 163.43 s the log stops; no Apple USB, compositor, frame audit or touch loops occurred.

**Reading.** Enabling global RPM clock scaling made the BIMC vote effective, but unvoted RPM bus clocks were scaled low, slowing eMMC and firmware preload ~10x, and the boot then failed before enumeration. A follow-up Gemini Neon (High) audit identified the ordering bug against Linux `clk-smd-rpm.c`: the probe handoff-votes every SM6115 RPM clock in both active and sleep sets (`bimc`, `snoc_periph`, `cnoc`, `snoc`, `snoc_lpass`, `mmnrt`, `mmrt`, `qup`, `ipa`, `ce1`, `qdss`) before calling `clk_smd_rpm_enable_scaling()` (Linux commit `d6edc31f3a68` warns that unvoted clocks otherwise drop to 0 kHz). gpu177 sent `scaling-active`/`scaling-sleep` before `bimc-max` and with none of the other bus votes, leaving the eMMC path (`snoc_periph`/`snoc`/`cnoc`) and display `mmrt` unvoted. The audit also found the board `rpm.img` BIMC table has levels 8 = 1,555,200 kHz and 9 = 1,804,800 kHz with an `INT_MAX` sentinel, and SM-T505N's LPDDR4X (supported-hw `0x80`) qualifies for level 9; the boot ran 127.7 s at 1805 MHz through GPU selftests and SHA-verified firmware reads, so 1804 MHz itself is not implicated. Do not run scaling-only `gta4l-ddr-max=2`; a safe DDR test must first handoff-vote all listed clocks (enable or rate, active and sleep) and skip scaling if a handoff vote fails; the current scaling gate does not fold earlier critical failures or the scaling-vote result into its return value. The full handoff sequence is now implemented behind `gta4l-ddr-max=1` (host suite passes; hardware verification in progress), using 2,147,483 kHz (INT_MAX/1000 truncated; the vendor `DIV_ROUND_UP` value is 2,147,484 kHz, and mainline Linux handoff sends raw INT_MAX) for the fabric clocks and 1,804,800 kHz for BIMC. gpu178 instead tested the safe priority target: `gta4l-nm-ubwc=1` on the gpu174 745 MHz baseline, because the `uM` census reports 1,195/1,162 MiB (92–95%) of render-target allocation bytes qualify for lossless UBWC 1.0.

#### gpu178, UBWC 1.0 on the 745 MHz baseline [H]

The boot used the gpu177 kernel binary (`cecbe69`, input `9f690d52`, patched `8fb77198`), bundle a3d64 and gpu174's command line (745 MHz default, no DDR vote) plus `gta4l-nm-ubwc=1` (payload `2650fd01`, BOOT `05405072`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `e9dfc0ed` to `7dae60fb`. The SM-T505N reached Apple USB at 189 s and returned to TWRP at 766 s. Generation 411 had all 22 loops with zero missing or torn blocks (raw log window SHA-256 prefix `e04791e20130cc08`, decoded log prefix `2ebf2a4914759439`).

Loops 8–21 measured 744.994–745.004 MHz with no thermal cap (peak 54.4 °C), fault, rejection, recovery or timeout. All 5,621 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=106`, `flip_tiles=210`, `same_surface=1`; `fa=0/0/0` from loop 6 through loop 21. UBWC applied without refusal (`ubwc1 n100 124x204 f80`, no VM faults); the `uM` census reported `q1156/0 r37/1/0/0/1/0/53/0`.

| Loops 8–21 | gpu174 | gpu178 (UBWC) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 40.62 FPS | −0.63 FPS |
| One-refresh share | 58.96% | 58.91% | −0.05 pp |
| Flip gap over 34 ms | 5.80% | 6.46% | +0.66 pp |
| Flip gap p95 | 34.71 ms | 35.55 ms | +0.83 ms |
| Compositor GPU job | 10.90 ms | 10.30 ms | −0.60 ms |
| Motion WS job | 14.46 ms | 13.77 ms | −0.69 ms |
| Motion kernel job | 3.94 ms | 3.88 ms | −0.05 ms |
| Input p95 | 240.29 ms | 239.19 ms | −1.10 ms |
| First response | 173.90 ms | 176.71 ms | +2.81 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 7.20 / 7.13 ms | +0.06 ms |
| Missed refreshes on GPU fence | 392 | 395 | +3 |

Per-gesture medians over loops 8–21:

| Gesture | gpu174 FPS | gpu178 FPS | gpu178 WS / kernel job |
| --- | ---: | ---: | ---: |
| Widgets | 38.82 | 33.75 | 19.33 / 4.48 ms |
| Back | 44.00 | 45.76 | 14.45 / 3.41 ms |
| Search | 39.23 | 39.23 | 14.95 / 4.93 ms |
| Home | 41.51 | 40.80 | 9.25 / 3.19 ms |

Home's tiny-redraw share was 57.1% on gpu178 versus 71.4% on gpu174. The final `bs` line was `a2473/705/119 s99 e1152 c1210/2 k595 r26/3003 l133/629`, against gpu174's `a2703/731/124 s104 e1121 c1179/1 k613 r25/2884 l131/63`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu178/log.log"
```

**Reading.** UBWC 1.0 ran cleanly on 745 MHz and cut the compositor GPU job by 0.60 ms and motion WS job by 0.69 ms (Search −0.55 ms, Home −0.63 ms, Widgets −0.22 ms), with zero faults or audit signals. Aggregate FPS was 0.63 FPS lower in this run (below the 1.5 FPS isolation threshold) and Widgets' FPS fell with a changed workload, while commit wall rose 0.06 ms; UBWC is a safe opt-in candidate but not a demonstrated FPS win. Next, gpu179 isolates `gta4l-nm-occlude=0` on the gpu174 baseline to test the ~2.5 ms CPU occlusion cost identified by the audit.

#### gpu179, occlusion disabled [H]

The boot used the same kernel (`cecbe69`, input `9f690d52`, patched `8fb77198`) and bundle a3d64, with gpu174's command line plus `gta4l-nm-occlude=0` (payload `497de06c`, BOOT `9ba9da42`, 1,015 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `7dae60fb` to `a464a44f`. The SM-T505N reached Apple USB at 188 s and returned to TWRP at 766 s. Generation 412 had all 22 loops with zero missing or torn blocks (raw log window SHA-256 prefix `bfe6d10ad1000c69`, decoded log prefix `2791e4be47358d84`).

Loops 8–21 measured 744.994–745.004 MHz with no thermal cap (peak 55.1 °C), fault, rejection, recovery or timeout. All 5,277 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=103`, `flip_tiles=209`, `same_surface=1`; `fa=0/0/0` from loop 7 through loop 21.

| Loops 8–21 | gpu174 (occlusion) | gpu179 (off) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 37.74 FPS | −3.51 FPS |
| One-refresh share | 58.96% | 44.74% | −14.22 pp |
| Flip gap over 34 ms | 5.80% | 10.56% | +4.76 pp |
| Flip gap p95 | 34.71 ms | 37.28 ms | +2.56 ms |
| Compositor GPU job | 10.90 ms | 15.79 ms | +4.90 ms |
| Motion WS job | 14.46 ms | 20.67 ms | +6.21 ms |
| Motion kernel job | 3.94 ms | 3.93 ms | −0.01 ms |
| Input p95 | 240.29 ms | 235.43 ms | −4.87 ms |
| First response | 173.90 ms | 201.20 ms | +27.30 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 5.41 / 5.32 ms | −1.73 ms |
| Missed refreshes on GPU fence | 392 | 461 | +69 |

Per-gesture medians: Widgets 32.00 FPS (WS 26.75 ms), Back 38.57 (21.63), Search 35.78 (22.42), Home 42.12 (14.34). `b2` reported occlusion cost `o0`; the final `bs` line was `a209/849/157 s137 e1284 c1347/6 k810 r25/2956 l132/646`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu179/log.log"
```

**Reading.** Disabling occlusion saved about 1.7 ms of commit wall but cost 4.9 ms of compositor GPU job and 6.2 ms of WS time, dropping the swipe rate by 3.5 FPS and one-refresh share by 14.2 pp. Occlusion is essential; keep it enabled. Next, gpu180 tests `gta4l-emmc-irq=1` on the gpu174 baseline to replace the 10 µs eMMC polling with interrupts and measure whether it reduces CPU/jitter cost.

#### gpu180, interrupt-driven eMMC I/O [H]

The boot used the same kernel (`cecbe69`, input `9f690d52`, patched `8fb77198`) and bundle a3d64, with gpu174's command line plus `gta4l-emmc-irq=1` (payload `7f4895ac`, BOOT `cb0de614`, 1,013 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `a464a44f` to `92c18d43`. The SM-T505N reached Apple USB at 190 s and returned to TWRP at 771 s. Generation 413 had all 22 loops with zero missing or torn blocks (raw log window SHA-256 prefix `cde00da36834566c`, decoded log prefix `854e9f9720de370b`).

Loops 8–21 measured 745 MHz with no thermal cap (peak 54.8 °C), fault, rejection, recovery or timeout. All 5,320 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames with `black returns=0`, `flip_frames=102`, `flip_tiles=353`, `same_surface=7`; `fa=0/0/0` from loop 6 through loop 21. The eMMC IRQ attached at INTID 380 and at 336 s had handled 649,500 of 651,171 waits with `slices=1671 lost=9 polled=0`; the interrupt path stayed on.

| Loops 8–21 | gpu174 | gpu180 (eMMC IRQ) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 40.36 FPS | −0.89 FPS |
| One-refresh share | 58.96% | 55.65% | −3.31 pp |
| Flip gap over 34 ms | 5.80% | 6.25% | +0.45 pp |
| Flip gap p95 | 34.71 ms | 35.36 ms | +0.65 ms |
| Compositor GPU job | 10.90 ms | 11.24 ms | +0.35 ms |
| Motion WS job | 14.46 ms | 14.33 ms | −0.13 ms |
| Motion kernel job | 3.94 ms | 3.94 ms | +0.01 ms |
| Input p95 | 240.29 ms | 236.02 ms | −4.28 ms |
| First response | 173.90 ms | 197.27 ms | +23.37 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 7.43 / 7.35 ms | +0.28 ms |
| Missed refreshes on GPU fence | 392 | 382 | −10 |

Per-gesture medians: Widgets 33.81 FPS (WS 20.47 ms), Back 42.11 (14.89), Search 38.77 (15.48), Home 40.72 (10.01). Home's tiny-redraw share was 35.7% versus 71.4% on gpu174. The final `bs` line was `a2787/757/131 s108 e1185 c1285/1 k622 r27/3074 l135/64`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu180/log.log"
```

**Reading.** Interrupt-driven eMMC I/O works as designed with no polling fallback, but performance stayed inside run spread: FPS −0.89 (below noise), commit wall +0.28 ms, GPU job +0.35 ms. It is not a demonstrated win; keep `gta4l-emmc-irq=1` off by default. Next, gpu181 tests the corrected full RPM handoff (`gta4l-ddr-max=1`, all SM6115 RPM clocks voted active+sleep before scaling, BIMC 1804.8 MHz) at 745 MHz to verify DDR 1805 MHz and bus pinning without the gpu177 failure.

#### gpu181, corrected RPM handoff reaches DDR 1805 MHz but HIMAX touch fails [H]

The boot used source `a50ac1b` (kernel input `c00516b2`, patched `80ab21dc`), bundle a3d64, and gpu174's command line plus `gta4l-ddr-max=1` (payload `97c4a141`, BOOT `3ae735a3`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `92c18d43` to `810137ab`. The SM-T505N reached Apple USB at 189 s and returned to TWRP at 764 s. Generation 414 had 3,662 blocks, 4,663,521 bytes and zero missing or torn blocks (raw log window SHA-256 prefix `eb9e2c7ec0f80207`, decoded log prefix `8cfbc5a6660e9376`).

All 22 handoff votes (11 clocks, active and sleep, including qdss and all bus/MMAXI/QUP/IPA/CE1/BIMC clocks) and both scaling-enable votes (24 total) returned `result=1`. `metal cpu` reported `ddr=1805MHz` at t=0, t=4 and t=40, PLL0 locked at 745 MHz (`gpu-dc` peak 46.7 °C, no thermal cap), and WiFi preload timing was normal (`modem.b22` read done 53.8 s, `w3-preload ok` 64.2 s, `pas-auth ok` 64.5 s), with no panic or boot slowdown.

However, the HIMAX touch driver failed to initialize: `GTA4L-HIMAX: exit st=8 err=-2 id=002e1083 hid=0/0/0` (normal boots: `exit st=11 err=0 ... hid=1/0/0`). The touch script ran all 22 loops and recorded isolated one-frame loops 5 and 14 (`gfx3d=0 bimc_gpu=0 snoc=0 msel=0 mv=1`); the injected gestures never reached a live touch/HID path, so no compositor workload or FPS could be measured. The failure class is an SPI transport error during the 65,542-byte firmware upload, after the controller ID read succeeded (stage 8 `HIMAX_ERR_IO`). gpu181 sent raw `INT_MAX` for the handoff RATE votes, which is mainline Linux handoff convention; gpu182 tested the truncated 2,147,483 kHz value (`INT_MAX/1000`; vendor `DIV_ROUND_UP` is 2,147,484 kHz) and failed identically. GPT Astra 6.3 (High) reproduced the mechanism in a host register model: the shared `QcomGeniSpi` driver cleared `SE_GENI_M_IRQ_STATUS` before servicing TX/RX FIFO watermarks, so faster handoff clocks let the TX watermark reassert before refill, producing a stale watermark and `GENI_M_TX_FIFO_WR_ERR`, which the board glue maps to `HIMAX_ERR_IO`. The GENI SPI serial clock root (GCC QUPv3 S0) is separate from the RPM QUP wrapper vote.

**Reading.** The full handoff fixed the panic and verified `ddr=1805MHz` with normal eMMC/WiFi timing. The HIMAX failure leaves FPS unmeasured; gpu182 retests the same 745 MHz setup with truncated 2,147,483 kHz handoff rates to isolate rounding before the shared GENI SPI fix is tested.

#### gpu182, Linux-converted handoff rate still fails HIMAX before HID starts [H]

The boot used source `44af944` (kernel input `ba5340ec`, patched `df6bc9e5`), bundle a3d64, and gpu174's command line plus `gta4l-ddr-max=1` with handoff RATE 2,147,483 kHz (payload `ab61d911`, BOOT `2cd73b70`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `810137ab` to `53fda974`. The SM-T505N reached Apple USB at 187 s and returned to TWRP at 12:25. Generation 415 had 2,699 blocks, 3,235,208 bytes and zero missing or torn blocks (raw log window SHA-256 prefix `3460b57082b27138`, decoded log prefix `a26a67c45fd5998c`).

All 24 votes (22 handoff active+sleep plus 2 scaling) returned `result=1` with value `2147483` for the bus/handoff clocks, `ddr=1805MHz` at t=0, and WiFi preload timing stayed normal. HIMAX still failed identically at stage 8 (`exit st=8 err=-2 id=002e1083 hid=0/0/0`): the ID read succeeds, but firmware upload fails with `HIMAX_ERR_IO`. Because `gta4l_hid_start()` is called only after HIMAX reaches stage 10, `NativeHidInput`/`IOHIDEventDriver` never start and the physical buttons (which depend on the NativeHidInput report-2 sink) also do not work. The touch script ran 13 captured loops with isolated one-frame loops 0, 4 and 9; no compositor workload or FPS could be measured.

The decisive comparison is gpu177: with scaling enabled and BIMC at 1805 MHz but **without** the bus/qdss/qup/mmrt handoff votes, HIMAX succeeded (`exit st=11 err=0 ... hid=1/0/0`) and `NativeHidInput` started at 86.99 s (its captured log still showed deferred IOHIDEventDriver matching). Adding the handoff votes exposed the GENI SPI FIFO watermark acknowledgment race described under gpu181, not a specific DDR/QUP vote. The shared fix in `QcomGeniSpi` 69c304e clears watermark IRQs after servicing, keeps the first error IRQ in the snapshot and snapshots premature command completion; gpu183 keeps gpu182's exact RPM settings and retests HIMAX at 745 MHz with that fix.

#### gpu183, fixed GENI SPI watermark order restores HIMAX/HID on DDR 1805 MHz [H]

The boot used board source `ec0fb37` (kernel input `ed9550f7`, patched `0b7c43b9`), UniXNU `e6176d3` pinning shared `QcomGeniSpi` `69c304e`, bundle a3d64, and gpu182's exact command line plus `gta4l-ddr-max=1` (payload `e8ba4507`, BOOT `e7af7d46`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `53fda974` to `ef422728`. The SM-T505N left TWRP at 2 s, reached Apple USB at 194 s and returned to TWRP at 762 s. Generation 416 slot 0 had 3,895 blocks, 4,719,715 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `2279919fda51f27c`, decoded log prefix `896194b3ecd84884`).

All 22 handoff votes and both scaling-enable votes (24 total) returned `result=1` with value `2147483` for the handoff clocks and `1804800` for BIMC; `metal cpu` reported `ddr=1805MHz` from t=0 through t=40, PLL0 locked at 745 MHz (`l=4d`) and WiFi preload timing stayed normal (`w3-preload ok` at 64.2 s). HIMAX initialized successfully: `GTA4L-HIMAX: ready reset=0 irq=0 poll=1` and `exit st=11 err=0 id=002e1083 hid=1/0/0`, with no first-failure SPI line. `NativeHidInput` started at 86.70 s and `IOHIDEventDriver` attached at 160.04 s (`keyboard: 232 digitizer: 10`). The touch script ran loops 0–21; loops 8–21 had 140–158 frames each (33–158 across all 22 loops), so the touch-to-HID-to-compositor path was active; physical button presses were not part of this automated run (`gta4l-buttons-log` was off; `NativeHidInput` start is the dependency that installs the button sink and starts the poller). The exit line's new trailing diagnostic fields were garbled by a missing variadic argument in this build; it did not affect HIMAX and is fixed in source after the boot (`589b0da`).

Loops 8–21 measured 744.994–745.004 MHz with no thermal cap (peak `max-dc=529`, 52.9 °C), GPU fault, rejection, recovery or timeout. All 5,523 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`. The bounded audit's fifth summary covered 1,280 frames (`black returns=0`, `flip_frames=108`, `flip_tiles=333`, `same_surface=0`, `copybacks=1278`); `fa=0/0/0` from loop 6 through loop 21.

| Loops 8–21 | gpu174 | gpu183 (DDR 1805) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 40.73 FPS | −0.53 FPS |
| One-refresh share | 58.96% | 60.00% | +1.04 pp |
| Flip gap over 34 ms | 5.80% | 7.20% | +1.40 pp |
| Flip gap p95 | 34.71 ms | 36.49 ms | +1.78 ms |
| Compositor GPU job | 10.90 ms | 10.63 ms | −0.27 ms |
| Motion WS job | 14.46 ms | 13.65 ms | −0.81 ms |
| Motion kernel job | 3.94 ms | 3.59 ms | −0.35 ms |
| Input p95 | 240.29 ms | 241.87 ms | +1.58 ms |
| First response | 173.90 ms | 177.42 ms | +3.52 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 6.75 / 6.69 ms | −0.39 / −0.38 ms |
| Missed refreshes on GPU fence | 392 | 375 | −17 |

Per-gesture medians over loops 8–21: Widgets 34.29 FPS (WS 19.44 ms), Back 45.52 (14.26), Search 40.80 (14.38, kernel 4.43), Home 39.01 (9.55; tiny-redraw share 92.9% versus 71.4% on gpu174). The final `bs` line was `a2514/695/117 s95 e1117 c1171/1 k578 r26/2927 l133/642`, against gpu174's `a2703/731/124 s104 e1121 c1179/1 k613 r25/2884 l131/63`; the final `pt` line was `c5014 6753/6688/64/16254` against gpu174's `c5115 7141/7069/71/16418`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu183/log.log"
```

**Reading.** The GENI SPI FIFO acknowledgment-order fix restored HIMAX initialization and the `NativeHidInput`/`IOHIDEventDriver` stack on which the button path depends. DDR 1805 MHz ran cleanly at 745 MHz with normal eMMC/WiFi timing and zero faults, cutting commit wall by 0.39 ms, GPU job by 0.27 ms, motion WS job by 0.81 ms and motion kernel job by 0.35 ms, raising one-refresh share by 1.04 pp and reducing missed GPU fences by 17. Aggregate swipe rate was 0.53 FPS lower than gpu174 (below the 1.5 FPS isolation threshold) with shifted Widgets/Home workloads (Home tiny-redraw share 92.9% versus 71.4%), so global RPM/DDR scaling is not a demonstrated FPS win. Keep `gta4l-ddr-max=0` as the release default and leave `=1` diagnostic-only; the QUP-only retry is no longer needed. The next safe candidates remain opt-in UBWC (gpu178 cut GPU job 0.60 ms and WS job 0.69 ms without an FPS win), buffer/texture cache-range tracking, the occlusion fast path and background daemon quieting.

#### gpu184, occlusion pipeline-check fast path [H]

The boot used board source `4995e79` (kernel input `90bac53d`, patched `d89af3e9`; includes the HIMAX exit-log fix `589b0da`), UniXNU `e6176d3` pinning `QcomGeniSpi` `69c304e`, bundle a3d65 (CDHash `9620ce39`, NativeMetal patch `0216b4f1`), and gpu174's exact command line without `gta4l-ddr-max=1` (payload `305ab240`, BOOT `0a870d32`, 996 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `ef422728` to `f39e6c83`. The SM-T505N left TWRP at 2 s, reached Apple USB at 193 s and returned to TWRP at 768 s. Generation 417 slot 1 had 3,759 blocks, 4,705,112 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `4d67130fe24628a4`, decoded log prefix `1b862c5a88a8c3e8`).

HIMAX reached stage 11 with the fixed exit diagnostics (`exit st=11 err=0 id=002e1083 hid=1/0/0 mc=00000000 cc=eabe6523/eabe6523 tr=1/1 gs=00000000/00000000/0 rcg=00100000/80000000`), `NativeHidInput` started at 86.72 s and `IOHIDEventDriver` at 160.45 s; loops 8–21 ran with 144–175 frames each (93–175 across all 22 loops). Loops 8–21 measured 745 MHz with no cap (peak `max-dc=513`, 51.3 °C), fault, rejection, recovery or timeout. All 5,634 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `flip_frames=127`, `flip_tiles=264`, `same_surface=0`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21.

The occlusion change checks pipeline/raster refusal flags before fetching vertex buffers or projecting vertices, and projects candidate occluders once. The `b2` occlusion stage fell from gpu174's 2,510 µs in the final window (2,620 µs earlier) to 2,037 µs (2,081 µs earlier), cutting phase-1a (`a`) from 2,703 to 2,231 µs; commit wall mean / pre-handoff mean was 7,068/6,994 µs versus gpu174's 7,141/7,069 µs.

| Loops 8–21 | gpu174 | gpu184 (occlusion fast path) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 41.49 FPS | +0.24 FPS |
| One-refresh share | 58.96% | 59.08% | +0.12 pp |
| Flip gap over 34 ms | 5.80% | 5.10% | −0.70 pp |
| Flip gap p95 | 34.71 ms | 34.09 ms | −0.62 ms |
| Compositor GPU job | 10.90 ms | 11.01 ms | +0.11 ms |
| Motion WS job | 14.46 ms | 14.56 ms | +0.10 ms |
| Motion kernel job | 3.94 ms | 3.96 ms | +0.02 ms |
| Input p95 | 240.29 ms | 236.88 ms | −3.42 ms |
| First response | 173.90 ms | 183.36 ms | +9.47 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 7.07 / 6.99 ms | −0.07 / −0.08 ms |
| Missed refreshes on GPU fence | 392 | 373 | −19 |

Per-gesture medians over loops 8–21: Widgets 38.82 FPS (WS 19.43 ms), Back 43.72 (15.23), Search 38.77 (15.49), Home 43.17 (10.23; tiny-redraw share 42.9% versus 71.4% on gpu174). The final `bs` line was `a2231/715/123 s100 e1120 c1261/2 k672 r24/3150 l126/61`, the paired `b2` line `n2741 l1 d11 o2037 p113 x69 i0/0K h24/3150K`, and the final `pt` line `c5548 7068/6994/73/16577`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu184/log.log"
```

**Reading.** The fast path cut about 0.47 ms of occlusion CPU and phase-1a time with no GPU, frame-audit or input regression; the +0.24 FPS aggregate change is below the 1.5 FPS threshold and the Home workload shifted (tiny-redraw share 42.9% versus 71.4%), so keep it as a CPU saving rather than a demonstrated FPS win. Next, gpu185 tests four-way cache cleaning (`ef0da73`) on this baseline.

#### gpu185, four-way cache cleaning [H]

The boot used board source `ef0da73` (same kernel input `90bac53d`, patched `d89af3e9`), bundle a3d66 (CDHash `4fe73857`, NativeMetal patch `644cf86a`), and gpu184's exact command line without `gta4l-ddr-max=1` or `gta4l-nm-ubwc=1` (payload `3a64352b`, BOOT `eb0153d0`, 996 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `f39e6c83` to `374298bd`. The SM-T505N left TWRP at 2 s, reached Apple USB at 193 s and returned to TWRP at 767 s. Generation 418 slot 0 had 3,805 blocks, 4,713,838 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `c6813039cb61bbf2`, decoded log prefix `8840c881e3e518d8`).

HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 ...`, fixed exit diagnostics), `NativeHidInput` started at 86.66 s and `IOHIDEventDriver` at 162.42 s; loops 8–21 ran with 146–165 frames each (62–165 across all 22 loops). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=526`, 52.6 °C), fault, rejection, recovery or timeout. All 5,567 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `flip_frames=114`, `flip_tiles=315`, `same_surface=3`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21.

Above 2 MiB the coalesced cache clean now splits into four cache-line-aligned byte-balanced parts (two for 1–2 MiB). The final `bs` report had cache-clean `c963/1` µs versus gpu184's `c1261/2` µs (first report `c824/0` versus `c1105/1`), with phase-1a `a2146` vs `2231` µs and PM4 emission `e1108` vs `1120` µs. Commit wall mean / pre-handoff mean fell to 6,369/6,293 µs from gpu184's 7,068/6,994 µs and gpu174's 7,141/7,069 µs.

| Loops 8–21 | gpu174 | gpu185 (four-way clean) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 41.41 FPS | +0.16 FPS |
| One-refresh share | 58.96% | 61.41% | +2.45 pp |
| Flip gap over 34 ms | 5.80% | 6.95% | +1.15 pp |
| Flip gap p95 | 34.71 ms | 34.98 ms | +0.26 ms |
| Compositor GPU job | 10.90 ms | 10.93 ms | +0.03 ms |
| Motion WS job | 14.46 ms | 14.14 ms | −0.32 ms |
| Motion kernel job | 3.94 ms | 3.93 ms | −0.01 ms |
| Input p95 | 240.29 ms | 238.30 ms | −1.99 ms |
| First response | 173.90 ms | 190.62 ms | +16.73 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 6.37 / 6.29 ms | −0.77 / −0.78 ms |
| Missed refreshes on GPU fence | 392 | 369 | −23 |

Per-gesture medians over loops 8–21: Widgets 34.29 FPS (WS 20.26 ms), Back 44.00 (15.18), Search 40.80 (15.12), Home 42.02 (9.62; tiny-redraw share 64.3% versus 71.4% on gpu174). The 22 unknown misses all fell in loop 8, which had a 383.33 ms latch gap; the 16-entry tick history deliberately classifies gaps that size as unknown, so this does not establish 22 missing request timestamps. Excluding loop 8, the median is 41.49 FPS. The final `bs` line was `a2146/721/125 s106 e1108 c963/1 k616 r27/3110 l133/635`, paired `b2` `n2723 l1 d11 o1952 p114 x68 i0/0K h27/3110K`, and final `pt` `c5187 6369/6293/75/16938`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu185/log.log"
```

**Reading.** Four-way cleaning cut the cache-clean stage by about 0.30 ms per batch and commit wall by about 0.70 ms against gpu184, with no faults, caps or audit signals. Swipe rate was only +0.16 FPS over gpu174 (below the isolation threshold) while one-refresh share rose 2.45 pp; Widgets remained on the slower boot-to-boot workload. Keep four-way cleaning. Next, gpu186 tests the lone-draw occlusion skip (`943e779`) and UBWC (`gta4l-nm-ubwc=1`).

#### gpu186, lone-draw occlusion skip plus UBWC [H]

The boot used board source `943e779` (same kernel input `90bac53d`, patched `d89af3e9`), bundle a3d67 (CDHash `cce2a025`, NativeMetal patch `b8e2892b`), and gpu185's command line plus `gta4l-nm-ubwc=1` (payload `261bf23a`, BOOT `f2e71873`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `374298bd` to `7caab8c9`. The SM-T505N left TWRP at 2 s, reached Apple USB at 193 s and returned to TWRP at 764 s. Generation 419 slot 1 had 3,816 blocks, 4,711,315 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `62adeba8ac97bb62`, decoded log prefix `9bf20b6a2515ba31`).

HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0 ...`), `NativeHidInput` started at 86.72 s and `IOHIDEventDriver` at 162.17 s; loops 8–21 ran with 153–201 frames each (110–201 across all 22 loops). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=532`, 53.2 °C), GPU fault, VM fault, rejection, recovery or timeout. All 5,769 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `flip_frames=130`, `flip_tiles=388`, `same_surface=5`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21.

The lone-draw skip bypassed occlusion analysis for passes with at most one draw; combined with UBWC (`ubwc1 n172 244x404 f80`, census `uM q1358/0 r19/1/0/0/1/0/66/0`), the final `bs`/`b2` stages were `a1940/705/121 s93 e1121 c935/2 k618 r26/2994 l130/624` and `n2765 l1 d10 o1753 p113 x63 i0/0K h25/2994K`. Against gpu185, occlusion `o` fell 1,952→1,753 µs, cache clean 963→935 µs, GPU job 10.93→10.54 ms, motion WS 14.14→13.83 ms, and commit wall 6.369/6.293→6.109/6.039 ms.

| Loops 8–21 | gpu174 | gpu186 (lone-draw + UBWC) | Δ |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 42.06 FPS | +0.81 FPS |
| One-refresh share | 58.96% | 61.32% | +2.36 pp |
| Flip gap over 34 ms | 5.80% | 5.56% | −0.24 pp |
| Flip gap p95 | 34.71 ms | 35.84 ms | +1.12 ms |
| Compositor GPU job | 10.90 ms | 10.54 ms | −0.36 ms |
| Motion WS job | 14.46 ms | 13.83 ms | −0.63 ms |
| Motion kernel job | 3.94 ms | 3.95 ms | +0.01 ms |
| Input p95 | 240.29 ms | 238.60 ms | −1.70 ms |
| First response | 173.90 ms | 172.33 ms | −1.57 ms |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 6.11 / 6.04 ms | −1.03 / −1.03 ms |
| Missed refreshes on GPU fence | 392 | 376 | −16 |

Per-gesture medians over loops 8–21: Widgets 38.04 FPS (WS 18.85 ms), Back 45.26 (13.83), Search 40.80 (15.23), Home 42.69 (9.61; tiny-redraw share 71.4%, matching gpu174). The final `pt` line was `c5625 6109/6039/70/16576`.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu174/log.log" --test "745:$LOGS/gpu186/log.log"
```

**Reading.** This is the best measured aggregate so far: 42.06 FPS, 61.32% one-refresh, 10.54 ms GPU job, 6.11/6.04 ms commit wall and 1.75 ms occlusion CPU, with zero audit signals or faults. Against gpu185 the lone-draw skip cut occlusion 0.20 ms and UBWC cut GPU job 0.39 ms; the +0.65 FPS change is still below the 1.5 FPS isolation threshold. Keep the three CPU changes and UBWC in the diagnostic command line; whether UBWC should become default awaits the GPT Astra 6.3 High direction audit requested after gpu186.

#### GPT Astra 6.3 High direction audit after gpu186 [S]

Astra replayed gpu174 and gpu183–186 and accepted the three NativeMetal CPU changes (gpu184 occlusion refusal fast path, gpu185 four-way cache clean, gpu186 lone-draw skip) as low correctness risk. Its corrections: the second `pt` value is mean pre-handoff `commitBuffer` time, not a median; the recorded touch-loop ranges for gpu183–185 were loops 8–21 (all-loop ranges 33–158, 93–175 and 62–165); and gpu185's 22 unknown misses all occurred in loop 8 (383.33 ms latch gap, classified unknown by the 16-entry tick history), so excluding loop 8 gives 41.49 FPS.

Astra's strategy finding is that CPU savings are real (commit wall −14.5% vs gpu174) but insufficient for sustained 60 FPS: gpu186's normalized motion GPU work exceeded 16.67 ms in all 14 measured loops, Widgets alone takes 18.85 ms of compositor GPU work before kernel jobs, and Home misses also involve submission timing/pipeline overlap. It showed a modeled sensitivity of 43.50 FPS if every missed fence is recovered within 2 ms and 49.29 FPS within 5 ms. Recommended path: keep the CPU savings, 745 MHz, native resolution and mandatory copyback; leave DDR scaling off and **UBWC opt-in** because the A610 compute pre-scan rejects every UBWC-layout resource in compute-containing batches while the allocation predicate can allow a private render target that is shader-readable and later sampled by compute. Next experiment: profile the surviving full-screen compositor draws on the current bundle at 745 MHz with UBWC off using `gta4l-nm-pass-prof=2 gta4l-nm-pp-fast=1 gta4l-nm-draw-prof=1` (gpu187), then target the largest proven redundant draw or intermediate; useful intermediate milestones are 45 and 50 FPS. Suggested test hardening: explicit zero-read/partial-cover/side-effect tests for gpu184, unaligned/fragmented four-way clean fixtures for gpu185, and a single-draw-skip counter for gpu186 telemetry.

#### gpu187, full-screen compositor draw profile [H]

The boot used board source `0ee2281` (same kernel input `90bac53d`, patched `d89af3e9`), bundle a3d67 (CDHash `cce2a025`, NativeMetal patch `b8e2892b`), and gpu174's command line with UBWC off plus the pass and draw profilers (`gta4l-nm-pass-prof=2 gta4l-nm-pp-fast=1 gta4l-nm-draw-prof=1 gta4l-nm-nooc=1 gta4l-nm-directlog=1`; payload `15f6f916`, BOOT `9f3e89d0`, 1,002 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `374298bd` to `7caab8c9`. The SM-T505N left TWRP at 2 s, reached Apple USB at 193 s and returned to TWRP at 767 s. Generation 420 slot 0 had 3,888 blocks, 4,771,357 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `ce455a3e340f6e99`, decoded log prefix `c3afaa2f05393bdc`).

HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0 ...`), `NativeHidInput` started at 86.72 s and `IOHIDEventDriver` attached before the touch loops; loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=548`, 54.8 °C), GPU fault, VM fault, rejection, recovery or timeout. All 5,808 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit closed with `black returns=0` and `fa=0/0/0` from loop 6 through loop 21.

The pass profiler shows backboardd's 1200×2000 SYSMEM pass group `896c` (about 28 draws, full scissor, 10 framebuffer-fetch draws) as the dominant work: the final report is 1,702 ms over 344 passes (4.95 ms mean), the preceding report 1,520 ms over 307 passes; captured passes include a 10.7 ms and a 9.3 ms 28-draw pass. Its two first full-screen draws account for 8.6 ms of that 9.3 ms pass: draw 0 is an opaque full-screen draw at 2.2 ms (`pb0 e0 1/0/0 1/0/0 mf f80`) and draw 1 is a full-screen premultiplied-alpha blend at 6.4 ms (`pb1 e1 1/5/0 1/5/0 mf f80`); the remaining 26 draws together take about 0.7 ms. Both draws cover the full target and are geometry-proven, so neither is redundant: draw 0 clears/backgrounds and draw 1 blends over it. There are also two single-draw 1200×2000 captures at 8.7 ms and 6.6 ms (`pd T8.7 n1` and `pd T6.6 n1`, `pb0 e1 1/5/0 1/5/0 mf f80`); their headers `g3`/`g7` are capture generations, not gestures, and both batches contain 483×803 two-pass chains, so attributing them to Search is unproven. The `pl` batch totals agree with the group sums (for example `pl n11 T23.4` and `pl n18 T11.4`), and `pp c1`/`pp c2` attribute nearly all timed work to the sysmem passes (`s1.6` of `tot9.5`, class `?` unregistered).

**Reading.** The profile rules out two tempting shortcuts: draw 0 and draw 1 are both required for the compositor's output, and forcing draw 1 opaque would change the image. The GPU cost is dominated by the 2.4 Mpx full-panel pass (9.6 MB at four bytes per pixel) plus full-panel blending rather than occlusion candidates: 80%+ of the pass's time is in the two required full-panel draws, while the 26 widget/UI draws cost little. Before choosing a renderer change, gpu188 runs a default-off `gta4l-nm-work=1` work census and fence-correlation diagnostic on the gpu185 command line (UBWC off, 745 MHz) to see which workload classes and copyback gaps correlate with missed refresh fences; gpu189 is the identical control without `gta4l-nm-work=1` to measure the diagnostic's overhead.

Replay of gpu187's pacing is not applicable: the draw profiler serialises profiled passes (`gta4l-nm-draw-prof=1`) and `gta4l-nm-pp-fast=1` adds text-send frames, so the run is a profile, not a timing control.

#### gpu188, NativeMetal work census and fence correlation [H]

The boot used board source `745d2ef` (kernel input `071b317b`, patched `98bfa8f5`), bundle a3d68 (CDHash `fb38708f`, NativeMetal patch `97fe95fd`, built by the CI macos-26 runner), addon `ef9dd18b` with the pinned trust cache (`24253e98`), and gpu185's command line plus `gta4l-nm-work=1` (payload `36582156`, BOOT `50427731`, first block `f0d208c5`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `98eefafc` to `4b467294`. The SM-T505N left TWRP at 2 s, reached Apple USB at 193 s and returned to TWRP at 768 s. Generation 421 slot 1 had 3,944 blocks, 4,732,562 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `4ffe3e4b25168786`, decoded log prefix `bc4863c0f1b99f12`).

HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0 ...`), `NativeHidInput` started at 86.65 s and `IOHIDEventDriver` at 160.84 s. Loops 0–21 ran 112–162 frames each (3,088 active latches; 1,364 phase-1 motion latches). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=520`, 52.0 °C), GPU fault, VM fault or rejection; all 23 `metal gpu` samples were `vmf0/0 rej0`. All 5,496 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=128`, `flip_tiles=361`, `same_surface=7`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21.

The work census passed its acceptance gates: 1,364/1,364 phase-1 latches matched a valid Note (100%), 1,364/1,364 had a valid CP timeline slot (100%), and torn/missing/exhausted/stale/duplicate counters were all zero. The `wk` timing lines reported `c1965 f0 s0 u50/3231` at 461 s and `c4659 f0 s0 u61/3513` at 605 s (0 failed/skipped Notes; mean/max tunnel time in µs). Class misses summed to the motion stage totals in every loop (679 = 83 request + 3 queue + 568 fence + 2 armed + 23 unknown), and per-gesture class miss sums matched the gesture-loop misses (g1 150, g2 207, g3 163, g4 159).

| Class (primary work) | Frames | Misses | Miss rate | CP timeline mean | Full-panel area mean |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1: one full-panel main pass | 91 | 33 | 36.3% | 6.36 ms | 2,400 kpx |
| 2: extra full-panel pass(es) | 770 | 329 | 42.7% | 12.27 ms | 11,706 kpx |
| 4: extra full-panel and mid passes | 503 | 317 | 63.0% | 19.87 ms | 13,143 kpx |

Classes 0, 3 and 5 had no frames. These rates are skipped refreshes per 100 phase-1 latches, not probabilities of missing a refresh: a gesture's first latch has no measured interval, one interval can skip several refreshes (loop 8 has a 400 ms Widgets interval contributing 23 unknown misses to class 4), and the phase-1 latch set has 1,364 latches, 1,278 measured intervals, 558 intervals over one refresh and 679 skipped refreshes. Misses were concentrated in the heavier classes: Widgets (g1, 186 frames) had 150 misses (13 class 1, 9 class 2, 128 class 4), Back (g2, 463 frames) 207 (9/11/187), Search (g3, 356 frames) 163 (all class 2), and Home (g4, 359 frames) 159 (11 class 1, 146 class 2, 2 class 4). Copy-back correlation: the previous copy-back was still pending in software at every swap (1,364, the `gta4l-fb-flip-back-wait=2` design) and its hardware fence had not been reached at 845/1,364 swaps (62%). Of the 607 frames with a valid CP gap from the previous copy-back end to the producer start (605 adjacent fences, 2 with an intervening fence), the 0–100/101–500/>500 µs gap buckets had 144/23/440 frames with 129/20/379 misses; 141 frames (all adjacent-fence) had the producer Note sent before the previous copy-back was observed settled, with 127 misses. The comparison population matters: all 607 valid forward-gap frames had 528 skips (0.870 per frame), the 141 settlement-blocked frames 127 (0.901) and the remaining 466 valid-gap frames 401 (0.861); the 757 frames without a valid forward gap had 151 (0.199). The gap calculation requires the copy-back fence to precede the producer fence, so reverse ordering and failed observations are excluded together, and the settlement timestamp is an IRQ/vsync observation.

The gpu188 campaign also caught a census classification bug: the emitter's destination-read predicate only matched destination factors 6–9, so the compositor's premultiplied-alpha blend (`ONE / ONE_MINUS_SRC_ALPHA`, destination factor 5) was counted as opaque and `blendMean` logged 0 for every class. The primary class labels (pass counts) and full-panel area sums are unaffected. The patch now classifies any blend with a nonzero destination factor or a MIN/MAX op as blended, with a host test for the premultiplied blend case.

#### gpu189, identical control without the work census [H]

The control boot used the same board source `745d2ef`, kernel `98bfa8f5`, bundle a3d68 and addon `ef9dd18b`, with gpu185's command line without `gta4l-nm-work=1` (payload `d86022f3`, BOOT `dde283c6`, first block `79cc8500`, 996 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `4b467294` to `502e4419`. The SM-T505N left TWRP at 2 s, reached Apple USB at 194 s and returned to TWRP at 769 s. Generation 422 slot 0 had 3,854 blocks, 4,709,050 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `95192301910d63f2`, decoded log prefix `b8959f5902e0b562`).

HIMAX reached stage 11, `NativeHidInput` started at 86.66 s and `IOHIDEventDriver` at 160.42 s. Loops 0–21 ran 68–169 frames each (3,136 active latches). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=535`, 53.5 °C), GPU fault, VM fault or rejection; all 23 `metal gpu` samples were `vmf0/0 rej0`. All 5,575 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=101`, `flip_tiles=271`, `same_surface=2`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21. The log contains zero `touch work` lines and two `wk c0 f0 s0 u0/0` reports, confirming zero Note calls (diagnostic off).

| Loops 8–21 | gpu174 | gpu189 control | gpu188 census |
| --- | ---: | ---: | ---: |
| Swipe rate | 41.25 FPS | 41.67 FPS | 41.37 FPS |
| One-refresh share | 58.96% | 60.33% | 60.94% |
| Flip gap over 34 ms | 5.80% | 5.82% | 6.21% |
| Flip gap p95 | 34.71 ms | 34.32 ms | 35.12 ms |
| Compositor GPU job | 10.90 ms | 11.45 ms | 11.25 ms |
| Motion WS job | 14.46 ms | 14.83 ms | 14.51 ms |
| Input p95 | 240.29 ms | 235.87 ms | 240.44 ms |
| Missed refreshes on GPU fence | 392 | 376 | 362 |
| Missed request / unknown refreshes | 30 / 0 | 22 / 0 | 41 / 23 |
| Commit wall / pre-handoff mean | 7.14 / 7.07 ms | 6.36 / 6.28 ms | 6.74 / 6.67 ms |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu189/log.log" --test "745:$LOGS/gpu188/log.log"
```

**Reading.** The default-off work census costs no measurable frame rate: gpu188 measured 41.37 FPS against gpu189's 41.67 FPS (−0.30 FPS, below the 1.5 FPS isolation threshold), with −0.20 ms GPU job, −0.32 ms motion WS job, +0.61 pp one-refresh, and a Note tunnel cost of 50–61 µs mean (3.2–3.5 ms max) across 1,965–4,659 calls with zero failures or skips. The two boots' request/unknown miss mix and Home tiny-redraw shares (35.7% vs 42.9%) differ, so the remaining with/without difference is workload noise. Both runs were slightly slower than gpu185/gpu186 on GPU job and motion WS despite being within noise of gpu174, so keep the CPU savings and 745 MHz defaults. The census shows the compositor is dominated by multi-full-panel-pass frames: classes 2 and 4 account for 93.3% of phase-1 frames and their CP timeline means (12.27 and 19.87 ms) track their miss rates (42.7% and 63.0%), while single-full-panel class 1 averages 6.36 ms and 36.3% misses; Search and Home misses are almost all class 2 (extra full-panel pass), Widgets and Back misses are almost all class 4 (extra full-panel plus mid passes). Next target the extra full-panel/mid pass work and the producer/copy-back overlap on those frames; fix and verify the blend predicate before reusing per-category blend/pair counts.

#### GPT Astra 6.3 High audit after gpu189 [S]

Astra inspected the gpu188/gpu189 code and logs, replayed all three logs, reconciled the accounting and ran the 79-check host validation test. It approved gpu188/gpu189 as a successful diagnostic with corrections, and recommended a read-only intermediate-pass diagnostic (gpu190) before any rendering change.

**Corrections recorded:** the gpu188 class miss rates are skipped refreshes per 100 phase-1 latches, not frame-miss probabilities; the phase-1 latch set has 1,364 latches, 1,278 measured intervals, 558 intervals over one refresh and 679 skipped refreshes (loops 8–21: 963 latches, 907 intervals, 351 multi-refresh intervals, 427 skipped refreshes). The class labels are structural: a single one-draw full-panel pass already qualifies as class 2, class 3 can include a main pass alongside mid passes, and large-area counters measure target extent rather than shaded pixels or redundant work. Steady-state loops 8–21: class 1 82 latches / 26 skips / 7.05 ms mean CP; class 2 549 / 207 / 12.03 ms; class 4 332 / 194 / 19.59 ms. The copy-back comparison belongs to the 607-frame valid forward-gap population (0.901 blocked vs 0.861 remaining; 0.199 without a valid forward gap), not the 0.50 overall average. gpu189 printed two `wk c0 f0 s0 u0/0` reports (zero calls). The gpu188/gpu189 final commit-wall/pre-handoff means were 6.736/6.666 ms versus 6.355/6.283 ms, about 0.38 ms higher with the census; the 61 µs Note tunnel time covers only part of the possible overhead. The gpu187 final 896c report is 1,702 ms/344 passes (preceding 1,520 ms/307), a 10.7 ms 28-draw capture exists, and a native panel is 2.4 Mpx.

**New gpu187 finding:** the `pl` batch lists show a repeated intermediate chain of two 483×803 passes followed by a full-screen blend: g3 capture 5.21 + 2.45 + 8.69 = 16.35 ms, g7 3.01 + 2.12 + 6.62 = 11.75 ms, g10 5.37 + 3.13 + 8.26 = 16.76 ms. The two intermediate passes alone take 5.13–8.50 ms in those captures, making them concrete class-4 candidates. The profiler's `g` suffix is the capture generation, not the gesture; both expensive single-draw captures also contain mid-size passes, so Search attribution is unproven.

**Implementation notes accepted:** Note publication is best-effort because the writer reserves a row before filling it; the lookup should reject same-fence rows with conflicting sequences separately; the blend predicate should mirror the occlusion rule (source-dependent destination factors DstColor/DstAlpha/SrcAlphaSaturated also read destination); `mid_sampled` is only overlapping graphics bindless references (not proof of sampling, and compute consumers are missed); saturation should be surfaced in kernel summaries.

**Recommended gpu190:** keep rendering defaults and switches off (UBWC, DDR, GMEM, reuse, merge, store-elide, FBF rect, profilers); run the same kernel/bundle with gpu189 arguments plus `gta4l-nm-work=1` and extend the Method 18 payload (versioned) with: exact full-panel pass count separating one small pass from genuine multiple passes; mid-target dimensions, load/store actions, private/external status and producer-to-consumer relationships; full-screen blend candidates consuming intermediates with source/destination dimensions; shadow pass-reuse eligibility and rejection reasons using the existing planner rules with actual elision disabled; per-gesture/per-class latch, interval, multi-refresh, skipped-tick and producer CP time split by candidate presence; copy-back ordering (forward/reverse/intervening/invalid) and invalid-reason counters. Keep identical emitted PM4 and existing 95% coverage/reconciliation gates; require at least 2 ms per affected motion frame of demonstrably avoidable work before pursuing reuse, and repeatable ≥1.5 FPS before promoting an optimization.

#### gpu190, schema 2 intermediate-chain work census [H]

The boot used board source `49de54e` (kernel input `3e78bb32`, patched `54e3b923`), bundle a3d69 (CDHash `73caa097`, NativeMetal patch `4199375b`, CI run 52111994507), addon `17cebe5c` with the pinned trust cache (`c2c107b8`), and gpu189's command line plus `gta4l-nm-work=1` (payload `f2175461`, BOOT `1f308a7d`, first block `9116f802`, 1,012 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `502e4419` to `139ac01f`. The SM-T505N left TWRP at 2 s, reached Apple USB at 193 s and returned to TWRP at 767 s. Generation 423 slot 1 had 4,076 blocks, 4,742,886 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `9a9148943889e2eb`, decoded log prefix `9298ba4301c2a8b6`).

HIMAX reached stage 11, `NativeHidInput` started at 86.69 s and `IOHIDEventDriver` at 161.64 s. Loops 0–21 ran 105–159 active frames each; the phase-1 census recorded 1,345 latches, 1,257 measured intervals, 559 multi-refresh intervals and 653 skipped refreshes (loops 8–21: 921 latches, 865 intervals, 348 multi-refresh, 394 skips; miss stages 75 request / 0 queue / 570 fence / 8 armed / 0 unknown). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=526`, 52.6 °C), GPU fault, VM fault or rejection; all 24 `metal gpu` samples were `vmf0/0 rej0`. All 5,730 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=108`, `flip_tiles=279`, `same_surface=0`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21 (plus loop 5). `wk` reported `c2067 f0 s0 u47/568` and `c4734 f0 s0 u56/3407`; the final `pt` line was `c5352 6623/6556/67/16739`.

The census achieved 1,345/1,345 matched Notes and valid CP timelines (100%), with zero torn/missing/exhausted/stale/duplicate/conflict counters; class miss sums matched the motion stages in every loop (653) and per-gesture class sums matched (Widgets 104, Back 186, Search 176, Home 187). Classes under the schema 2 definition (1 exactly one full-panel pass, 2 multiple full passes, 4 full + mid): C1 15 latches / 4 skips / 3 intervals / 3 multi / 0.063 ms CP; C2 847 / 366 / 814 / 304 / 12.069 ms; C4 483 / 283 / 440 / 252 / 19.825 ms; C4 candidate 257 / 139 / 235 / 120 / 19.745 ms; C4 remaining 226 / 144 / 205 / 132 / 19.915 ms. Steady-state loops 8–21: C1 10/4/3/3/0.063 ms; C2 579/216/558/185/11.849 ms; C4 332/174/304/160/19.515 ms; C4 candidate 172/77/158/69/19.455 ms; C4 remaining 160/97/146/91/19.579 ms. Candidate latches appeared only in Widgets (124 latches, 81 skips, 21.188 ms CP) and Back (133, 58, 18.400 ms), none in Search or Home. Copy-back ordering: 594 forward / 751 reverse / 0 same / 0 invalid; forward adjacent/intervening 593/1; gap buckets 127/27/440 with 102/20/365 skips; 123 settlement-flagged latches had 97 skips, compared with 390/471 = 0.828 for the remaining forward latches (no compelling incremental settlement penalty; reverse 0.221). The kernel sequence classification was correct; the apparent zero `seq`/`blkadj` values were an omission in the local analysis script.

**Astra audit after gpu190 [S].** The schema 2 census has two design defects: 1,248/1,345 latches set the overflow flag (92.8%) because the 16-bit `blend_area_kpx` saturates at 65,535 kpx (all 483 C4 latches and most C2), and emitter/16-bit/8-bit overflow causes share one bit, so blend-area means are not quantitatively usable; and the decision-critical fields (mid dimensions/load-store/private-external/consumer flags, exact full-main/small distributions, shadow reuse checked/hits/misses/reject reasons, per-gesture candidate/noncandidate CP sums) reach the Note decoder but are never written to the persistent log, and the Note ring is transient. Candidate detection is an overinclusive proxy: the emitter ORs bindless mid-resource references across a pass and separately counts full-scissor blends, without proving the blend draw samples the intermediate; the compute scan rescans all commands and can attribute reads to later writes; the 16-target limit is checked before an existing-target match. The class-1 drop from gpu188 is explained by gpu188 loop 10 contributing 76 of 91 C1 latches (gpu190 has 15 C1 latches and the same ~62 µs CP). The candidate population has slightly lower producer CP than remaining C4 (19.745 vs 19.915 ms), so this run does not establish ≥2 ms/frame avoidable cost; no rendering change. Next: preserve the gpu190/gpu191 matched pair, then build a revised read-only diagnostic (schema 3) with split overflow causes, durable per-loop summaries of mid/reuse/chain fields, exact command-order two-stage chain and per-draw association, shadow-hit attribution, host fixtures for positive/unrelated/rebinding/compute-overwrite/capacity cases, and the pacing replay zero-gap fix.

#### gpu191, schema 2 control [H]

The control boot used the same board source `49de54e`, kernel `54e3b923`, bundle a3d69 and addon `17cebe5c`, with gpu189's command line without `gta4l-nm-work=1` (payload `7d97591e`, BOOT `6aa34d20`, first block `037697bd`, 996 effective argument bytes). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `139ac01f` to `513cbf52`. The SM-T505N left TWRP at 2 s, reached Apple USB at 187 s and returned to TWRP at 764 s. Generation 424 slot 0 had 3,762 blocks, 4,704,094 bytes and zero missing, torn or truncated blocks (raw log window SHA-256 prefix `95e7f442f2d98934`, decoded log prefix `63530f7d861487cb`).

HIMAX reached stage 11, `NativeHidInput` started at 86.64 s and `IOHIDEventDriver` at 159.28 s. Loops 0–21 ran 126–161 active frames each. Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=554`, 55.4 °C), GPU fault, VM fault or rejection; all 24 `metal gpu` samples were `vmf0/0 rej0`. All 5,665 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=122`, `flip_tiles=265`, `same_surface=1`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21. The log has zero `touch work` lines and two `wk c0 f0 s0 u0/0` reports; the final `pt` line was `c5286 6522/6453/68/17090`.

| Loops 8–21 | gpu191 control | gpu190 census | Δ (gpu190 − control) |
| --- | ---: | ---: | ---: |
| Swipe rate | 42.00 FPS | 41.54 FPS | −0.46 FPS |
| One-refresh share | 62.81% | 60.32% | −2.49 pp |
| Flip gap over 34 ms | 6.75% | 8.03% | +1.28 pp |
| Flip gap p95 | 34.45 ms | 35.56 ms | +1.11 ms |
| Compositor GPU job | 11.255 ms | 11.312 ms | +0.058 ms |
| Motion WS job | 14.342 ms | 14.279 ms | −0.063 ms |
| Input p95 | 235.29 ms | 237.03 ms | +1.74 ms |
| Commit wall / pre-handoff mean | 6.522 / 6.453 ms | 6.623 / 6.556 ms | +0.101 / +0.103 ms |
| Missed refreshes on GPU fence | 352 | 350 | −2 |
| Missed request / armed refreshes | 47 / 1 | 37 / 7 | −10 / +6 |

Replay (with the zero-gap gesture fix: unavailable gesture FPS/zero-job means are reported as `-` and median sample counts are printed when partial):

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu191/log.log" --test "745:$LOGS/gpu190/log.log"
```

**Reading.** The schema 2 diagnostic disturbance is −0.46 FPS, below the 1.5 FPS isolation threshold; GPU job and motion WS are within noise, commit wall is +0.10 ms, and the only missing median sample is Widgets FPS/WS in gpu190 loop 8 (zero measured gaps and zero kernel jobs, now handled without rejecting the loop). The pair preserves reliable fence/class accounting and narrows the candidate population to Widgets and Back, but it cannot prove an avoidable ≥2 ms per candidate frame or establish reuse eligibility because the durable log lacks the mid/reuse fields. Keep mandatory copyback, 745 MHz, native 1200×2000, DDR scaling off and UBWC opt-in; build the revised read-only diagnostic and repeat with a matched control before designing any optimization.


#### gpu192, schema 3 intermediate-chain and reuse work census [H]

The boot used board source `1e8d582` (kernel input `e0e1234d`, patched `98afce53`), bundle a3d70 (CDHash `db971fe1`, NativeMetal patch `7c79578d`, CI run 52120057278 macos-26 artifact) and addon `dc9f1d57` with the pinned trust cache (`1f32e3cb`), on gpu191's command line plus `gta4l-nm-work=1` (payload `87513d84`, BOOT `b8690fde`, first block `aa9fc38a`, 1,012 effective argument bytes; configured 718 B, `check_bootargs` 1,003 B with 20 B headroom). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `513cbf52` to `f7a6c885`. The SM-T505N left TWRP at 2 s, reached Apple USB at 187 s and returned to TWRP at 763 s. Generation 425 slot 1 retained 4,094 blocks, 4,712,145 bytes with zero missing, torn or truncated blocks in the retained window (it begins at sequence 69 with `start_marker=false`, so it is not a complete boot log) (raw log window SHA-256 prefix `cba167788abe42f9`, decoded log prefix `ca968c8f85075071`).

HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0`), `NativeHidInput` started at 86.68 s and `IOHIDEventDriver` at 163.08 s. Loops 0–21 ran 39–158 active frame requests each (3,058 logged active latches; 1,376 phase-1 work frames, 9–83 per loop). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=529`, 52.9 °C), GPU fault, VM fault or rejection; all 24 `metal gpu` samples were `vmf0/0 rej0`. All 5,435 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=115`, `flip_tiles=388`, `same_surface=1`, `copybacks=1278`) and `fa=0/0/0` from loop 6 through loop 21. The `wk` lines reported `c2069 f0 s0 u49/292` and `c4718 f0 s0 u60/1926` (Note calls, zero failures/skips, mean/max tunnel time in µs).

The census met its coverage and inventory gates: 1,376/1,376 phase-1 frames matched a valid Note (100%), 1,376/1,376 had a valid CP timeline slot (100%), and torn/missing/exhausted/stale/duplicate/conflict counters were all zero. Class miss sums equaled the motion stage totals in every loop (666 = 73 request + 1 queue + 583 fence + 9 armed + 0 unknown), gesture class miss sums matched the gesture-loop misses (Widgets 142, Back 197, Search 174, Home 153), and every loop emitted the durable mid/reuse/gcp lines (`gcp` CP counts sum to the matched frames in each loop). All overflow flags and independent causes (`ovfe`, `ovf16`, `ovf8`, `ovfcap`) were zero, confirming that the 32-bit blend-area sum removed the schema 2 saturation defect; the previously unusable blend-area means are now quantitative below.

| Class (all loops) | Frames | Misses | CP timeline mean | Large area mean | Blend area mean | Candidate frames (misses) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1: one full-panel main pass | 85 | 27 | 7.749 ms | 2,400 kpx | 25,910 kpx | 0 |
| 2: extra full-panel pass(es) | 811 | 340 | 12.071 ms | 11,794 kpx | 103,053 kpx | 0 |
| 4: extra full-panel and mid passes | 480 | 299 | 19.598 ms | 13,507 kpx | 94,133 kpx | 167 (74) |
| 4 candidate | 167 | 74 | 19.334 ms | — | — | 167 |
| 4 remaining | 313 | 225 | 19.739 ms | — | — | 0 |

Loops 8–21 repeat the picture: 963/963 matched and valid-CP, classes 1/2/4 have 83/560/320 frames, 26/206/174 misses, CP means 7.934/11.662/19.284 ms, blend-area means 26,534/100,856/94,029 kpx; C4 candidate frames (106) average 18.983 ms vs 19.432 ms for remaining C4 (214 frames). Candidate frames occur only in Widgets (43 frames, 11 misses, CP mean 22.326 ms vs 19.313 ms for remaining Widgets frames) and Back (124 frames, 63 misses, 18.297 vs 14.957 ms), none in Search or Home; these whole-gesture means mix lighter classes, so the same-class C4 comparison is the relevant one.

Schema 3 also produced its first durable intermediate-pass inventory: 985 mid passes and 2,522 mid-pass draws over 981 distinct mid targets (4 repeated target writes), zero unresolved targets, 985 graphics-sampled mid targets and zero compute-sampled targets; the reported maxima are independent per-dimension summaries (972×1615 maximum, most loops 487×807), and every candidate reports a retained 483×803 source consumed by a 1200×2000 full-panel blend (candidate area 400,800 kpx total; individual candidate dimensions are retained maxima, not per-target dimensions). All 985 mid targets fell in the emitter's broad external bucket (`mid_external=985`, `mid_private=0`; this bucket includes owned scanout-compatible linear allocations, so it does not prove shared ownership), with target actions including load-load, load-clear and store-store; the aggregate mid flag set (`f1cb`) contains load-load, load-clear, store-store, external, consumed-full-blend, consumed-other, sampled-gfx, chain, cand-strict and cand-ambig. Candidate counting is still a conservative command-order proxy rather than proof of sampling by a draw: the batch has 167 candidate passes, 167 strict candidate blend draws and 167 ambiguous blend draws.

Shadow pass-reuse eligibility was rejected before any check: `reuse chk=0`, `hit=0`, zero hit draws/kpx/mid/full passes, with 13,969 external-target rejects and 10,901 load-action rejects (0 body, 0 untracked rejects). No compositor pass reached a reusable state under the existing fail-closed rules. The external-target reject dominates because the emitter marks scanout-compatible targets external; that is not proof they are shared, and the planner rejection labels themselves are broad (the load bucket also covers missing descriptors, depth/stencil, MSAA, arrays, resolves and store-action failures). Copy-back ordering was 615 forward (614 adjacent, 1 intervening) / 761 reverse / 0 same / 0 invalid; the 158/21/436 gap buckets (0–100/101–500/>500 µs) had 135/15/358 misses, and the forward-gap settlement subset was 154 frames/132 misses (0.857) vs 461/376 (0.816) for the rest (software copy-back pending at 1,376 swaps, hardware incomplete at 862).

**Reading.** Schema 3 fixed the schema 2 overflow defect and made the intermediate-chain and reuse question answerable: the compositor has many external mid targets and 167 strict full-panel blend candidates, but candidate frames do not carry a ≥2 ms/frame penalty (within class 4 they average 0.405 ms *less* CP time than remaining C4 frames), and shadow pass reuse has zero eligible passes or hits under the current safe rules. This run therefore does not justify implementing pass reuse or any rendering change; keep mandatory copyback, 745 MHz default, native 1200×2000, DDR scaling off and UBWC opt-in.

#### gpu193, schema 3 control [H]

The control boot used the same board source `1e8d582`, kernel `98afce53`, bundle a3d70 and addon `dc9f1d57`, with gpu192's command line without `gta4l-nm-work=1` (payload `e35f08ec`, BOOT `84d34a76`, first block `e8f17486`, 996 effective argument bytes; configured 702 B, `check_bootargs` 987 B with 36 B headroom). All 18 gates passed, BOOT readback and protected checks matched; p69 changed from `f7a6c885` to `e77363dc`. The SM-T505N left TWRP at 2 s, reached Apple USB at 188 s and returned to TWRP at 767 s. Generation 426 slot 0 had 3,817 blocks, 4,713,026 bytes and zero missing, torn or truncated blocks in the window (raw log window SHA-256 prefix `47e261fcab4e2a2e`, decoded log prefix `017a9bf645d65aec`).

HIMAX reached stage 11, `NativeHidInput` started at 86.73 s and `IOHIDEventDriver` at 159.58 s. Loops 0–21 ran 31–160 active frame requests each (3,069 logged active latches). Loops 8–21 measured 745 MHz with no thermal cap (peak `max-dc=560`, 56.0 °C), GPU fault, VM fault or rejection; all 25 `metal gpu` samples were `vmf0/0 rej0`. All 5,483 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=96`, `flip_tiles=344`, `same_surface=2`, `copybacks=1278`) and `fa=0/0/0` from loop 7 through loop 21 (loop 6 carried six frames across the audit boundary). The log has zero `touch work` lines and two `wk c0 f0 s0 u0/0` reports, confirming zero Note calls.

| Loops 8–21 | gpu193 control | gpu192 census | Δ (gpu192 − control) |
| --- | ---: | ---: | ---: |
| Swipe rate | 40.75 FPS | 41.31 FPS | +0.57 FPS |
| One-refresh share | 60.47% | 60.16% | −0.31 pp |
| Flip gap over 34 ms | 7.30% | 7.41% | +0.11 pp |
| Flip gap p95 | 36.37 ms | 35.28 ms | −1.09 ms |
| Compositor GPU job | 11.361 ms | 11.037 ms | −0.324 ms |
| Motion WS job | 14.433 ms | 14.117 ms | −0.315 ms |
| Input p95 | 240.47 ms | 235.89 ms | −4.57 ms |
| Commit wall / pre-handoff mean | 6.364 / 6.293 ms | 6.838 / 6.748 ms | +0.474 / +0.455 ms |
| Missed refreshes on GPU fence | 367 | 362 | −5 |
| Missed request / queue / armed | 25 / 1 / 6 | 37 / 0 / 7 | +12 / −1 / +1 |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu193/log.log" --test "745:$LOGS/gpu192/log.log"
```

**Reading.** The schema 3 diagnostic disturbance is +0.57 FPS by the median-of-loop-rates metric (pooling all measured intervals gives 41.282 vs 41.447 FPS, +0.165 FPS; both below the 1.5 FPS isolation threshold), with GPU job, motion WS and input latency lower within noise and commit wall +0.47 ms higher (the reported 6.364/6.293 and 6.838/6.748 ms values are the final cumulative `pt` snapshots over 4,972/5,369 commits, not loops 8–21 means, so treat the CPU-side cost as unresolved). The control confirms the zero-Note path and clean hardware gates. The pair establishes that schema 3 reads reliably and that neither pass reuse nor the observed 483×803 blend candidates show an avoidable ≥2 ms/frame cost; keep the rendering defaults unchanged.


#### Schema 3 host fixtures and corrections [H]

Post-run NativeMetal host fixtures now cover the Astra gpu190 fixture requests: a positive 483×803 two-stage mid chain consumed by a full-panel strict blend (mid/candidate/chain flags, counts, dimensions and area), an unrelated graphics bindless read before a full-panel blend (no candidate and unread target), same-slot bindless rebinding from the mid target to an unrelated texture before the blend (no strict candidate or consumption), compute reads before a write, between two writes and after the second write (only the two post-write generations count; the overwritten-unread bit is clear), and the 16-target capacity rule (17th unique target sets the capacity overflow cause and one unresolved target; an 18th pass rewriting an existing target adds no unresolved target and sets overwritten-unread). A metal-plan shadow hit test also checks that a skipped 512×512 mid pass plus a 1200×1000 full pass report two skipped draws, 1,462 skipped kpx, one skipped mid pass and one skipped full pass without changing the plan.

The fixtures exposed two schema 3 emitter attribution defects: rebinding a bindless slot did not clear the old mid target from pending references (false strict candidate), and overwritten-unread was set before generation-ordered compute attribution (false overwritten-unread for a compute-read intermediate). The emitter now tracks mid references per graphics bindless slot 0..7 so a same-slot rebind replaces its pending/active set, and decides overwritten-unread in finalize after the compute-generations scan. Also fixed a g++ `-Werror` enum conditional cast (`static_cast<uint16_t>(NM_FMT_NONE)`) in the census. The host suites pass: `pm4_a740_test` (g++ `-Werror` plus clang++ ASan/UBSan, including the new fixtures), metal-plan 92 (added mid/full shadow-hit attribution), native-metal-v2-ffi 64, backend-xnu-adreno 23, harness-host work census, clang `-Werror` pm4 syntax and the device GPU suite. The regenerated NativeMetal patch is `3443bc10` and applies cleanly to pin `7b8620c`.

The gpu192 hardware bundle remains the earlier a3d70 (patch `7c79578d`, built from `1e8d582`). Its timing, fence, class, zero-overflow, external-target/reuse-rejection and zero-compute findings are unaffected; the pre-fix strict candidate total of 167 may still include same-slot-rebind false positives, so any future candidate-promotion decision must use a CI bundle with this correction. This commit does not change rendering defaults or kernel behavior.


#### GPT Astra 6.3 High audit after gpu192/gpu193 and b9ab027 [S]

Astra independently replayed both logs, recomputed the census totals, inspected the kernel and NativeMetal implementations, reviewed `b9ab027` (patch `3443bc10`), reran the clang++ ASan/UBSan binary and compiled additional host probes outside the tree.

**Verified arithmetic and measurements.** Pacing reproduces the saved output exactly; the median-of-loop-rates gain is +0.565 FPS (pooling all intervals gives 41.282 vs 41.447 FPS, +0.165 FPS), neither significant. All 18 gates, hashes, HID attachment, 745 MHz/no-cap, exact-fence flips and bounded audit agree; the remote CI run was not independently checked. Class totals and weighted means agree: C1 85 latches/27 skips/7.749 ms (20/78 intervals over one refresh), C2 811/340/12.071 ms (280/773), C4 480/299/19.598 ms (263/439), C4 candidate 167/74/19.334 ms (71/147), C4 remaining 313/225/19.739 ms (192/292). All 1,376 phase-1 latches matched; 666 skips reconcile per loop/gesture; 1,290 intervals, 563 over one refresh. The within-C4 −0.405 ms comparison is correct but the candidate subset has different gesture/workload composition, so it cannot establish marginal pass cost or savings. C1 is dominated by loop 16 (78 of 85 samples, no mid passes). Copyback forward 508/615 = 0.826 and reverse 158/761 = 0.208 are correct; the settlement split (0.857 vs 0.816, and 0.826 vs 0.816 overall) does not measure blocking duration or recoverable GPU work.

**Corrections required (recorded for future interpretation):**
- The external-target bucket is broad: the emitter treats `NM_VIS_SCANOUT_COMPATIBLE` as external, but the backend sets that capability on ordinary owned uncompressed linear allocations. A host probe confirmed an owned scanout-compatible target reports `ex=1 pr=0`; the 985 count is real but does not prove shared/scanout surfaces.
- Class labels are structural: "full" means area ≥1,000,000 px and can be a single small-draw pass; C4 only requires a large pass plus a mid pass, not multiple large passes; blend area sums scissor bounds, not rasterized pixels or measured traffic. Mid/candidate dimensions and candidate source/destination dimensions are independent retained maxima, not per-target dimensions; the 981 targets are summed per-batch identities.
- The 167 strict and 167 ambiguous draws are separate totals and not the same frame set; per-loop counts establish at least 15 strict-only and 15 ambiguous-only frames. `cand_draws` duplicates the strict count; 400,800 kpx area is correct.
- Reuse rejection labels are broad (`load` includes missing descriptors, attachment count, depth/stencil, MSAA, arrays, resolves and store action; `external` includes unavailable backing and failed ownership checks). The planner executes before occlusion while the emitter census is post-occlusion, so the inventories cannot be directly equated; nevertheless the planner shows 24,870 pre-check rejections, zero checks and zero hits (hit rate undefined).
- The 3,063/3,077 figures are active frame requests; logged active latches are 3,058/3,069. Generation 425's retained window starts at sequence 69 with `start_marker=false` (clean retained window, not complete boot log). Effective argument headroom is 10/26 bytes against the 1,022-byte limit.
- The gpu193 control has only 13 valid Widgets samples (loop 9 has zero gaps). Reported commit wall values are final cumulative `pt` snapshots, not loops 8–21 means.
- gpu187's two expensive draws take 2,207 + 6,397 = 8,604 µs of 9,275 µs (92.8%); decoded vertices cover x=32–1184 and y=32–1984 (about 93.7% of the panel), so they are required but not proven full-pixel coverage. The final 896c mean 1,702/344 = 4.948 ms and the three intermediate-chain batch sequences (16.352, 11.748, 16.758 ms) are correct, but serialized capture timings do not establish missed-refresh frequency.

**Review of b9ab027 / schema 3 fixes.** Both fixes address their specific original defects, but are insufficient to promote candidates or treat the census as proof of resource consumption. Additional host probes found:
- Mid binding replaced before draw: `sg=1 flags=102a strict=0 ambig=0` — strict fixed, sampled count still false because graphics sampling is recorded at bind time and only dirty slots feed the next draw.
- Opaque draw reads mid, slot rebound to unrelated texture before blend: `sg=1 flags=912a ambig=1` — sticky historical reference remains ambiguous.
- Strict blend followed by another blend using unchanged binding: `strict=1 ambig=0` — persistent binding disappears from subsequent association.
- Opaque consumer followed by target rewrite: `flags=62a` — false overwritten-unread because `was_unread` ignores graphics reads not in the two consumption flags.
- Compute reads between and after writes: `sc=2 flags=a2a` — sampled-compute and unread both set because final unread consults target flags without the latest generation's compute read.
Bindless relocation overlap is still a reference proxy; compute read-write relocations are skipped and cross-batch consumption is invisible. Shadow hit packing has a future issue: 1,462 skipped kpx cannot fit the Note's 8-bit field in 4-kpx units (max 1,020 kpx), so a real full-panel hit saturates it; add an end-to-end packing test before relying on nonzero hit areas.

**Decision.** Rule out pass reuse and additional caching for this workload now. There is no measured reusable work, no ≥2 ms saving and no basis for relaxing ownership/invalidation safeguards; gpu163's reuse/merge/store-elision combination gained only 0.04 FPS. Keep rendering defaults unchanged.

**Recommended next step: gpu194, a default-off `gta4l-nm-work=2` fence-correlated compositor pass profile with geometry and texture attribution.** Keep gpu193's command line plus `gta4l-nm-work=2` (mode 2 in NativeMetal + board kernel, new CI bundle and matching kernel, versioned record; keep 745 MHz, native resolution, occlusion, batch=6, fb-wide=2, mandatory damage-limited copyback, 22 loops; leave UBWC/DDR/GMEM/reuse/merge/store-elision/FBF/profilers off). Reuse the asynchronous profiling ring and sample a deterministic rotating subset of compositor submissions (baseline batch-only, large opaque+blend pair, single large blend, mid-chain, remaining passes), keeping an untimed population and explicitly measuring probe perturbation. Record proven transformed geometry coverage/clipped bounds, blend state, shader identity, source/target dimensions, format/layout, sampling/filtering, registry ownership and load/store actions with an explicit unknown category; join reaped results to the original producer fence and recovery epoch through a bounded delayed-results table without requiring results before latch; retain gesture, class, interval, missed stages, CP duration, previous copyback duration/order, producer-ready timing and arm lateness; emit durable per-loop sums/counts by gesture and pattern with timed/untimed/unmatched/drop counters and separate time for the two required draws, flushes, intermediate production and unrelated work. Gates: 18/18 build gates, 745 MHz no cap/fault/recovery/timeout/fallback/visual failure, ≥95% valid attribution with zero unexplained discrepancy/saturation, enough samples per gesture/pattern, matched-workload CP comparison and rejection of causal claims if probe perturbs workload; require ≥2 ms demonstrably avoidable GPU work and repeatable ≥1.5 FPS A/B with visual equivalence (black-frame counters alone are insufficient) before any rendering change.

Why this comes first: the control exceeds the 16.67 ms GPU budget in all 14 steady loops (normalized GPU work 17.147–20.742 ms per compositor submission). Pooled control gesture estimates (WS GPU + kernel work per WS job): Widgets 20.596 + 4.513 = 25.109 ms, Back 15.014 + 3.398 = 18.412 ms, Search 15.342 + 4.850 = 20.192 ms, Home 10.197 + 3.198 = 13.396 ms (phase-boundary crossings possible). Widgets already exceeds the refresh budget before kernel work. UBWC still needs a separate mixed-compute compatibility fixture and is not promotion-qualified (gpu178 ≈ −0.69 ms WS, −0.63 FPS); GMEM remains off (gpu104 VSC-binned 34.5–50.1 ms vs ~22 ms SYSMEM, 46 faults); copyback scheduling cannot resolve the serial GPU workload alone; CPU commit work already outpaced FPS gains. Full-panel composition has the largest direct cost and the clearest unresolved savings question; a plausible direction is reducing redundant intermediate color traffic in verified opaque+premultiplied-blend sequences while preserving format, rounding, coverage and destination semantics, but feasibility is unproven.

#### gpu194 implementation: default-off `gta4l-nm-work=2` fence-correlated pass profile [S]

The gpu194 source change adds the default-off `gta4l-nm-work=2` mode while keeping schema 3 census Notes and all rendering defaults unchanged (745 MHz, native 1200×2000, mandatory damage-limited copyback, occlusion on, UBWC/DDR/GMEM/reuse/merge/store-elision/FBF rect/profilers off). It is built on the existing asynchronous pass-profile ring and deterministic submission sampling, not a new render path. `NmPm4PassProfileExt` grew from 192 to 272 bytes with sampled texture dimensions/format/layout/ownership metadata and the pass target attr; the emitter fills them from the resolved resource descriptors (unresolved stays 0/explicit unknown). Host and device ABI size checks assert 272 bytes.

**Sampling and schema 4.** Every 8th real render-server submission (`sub_idx % 8 == 0`) is armed when a profile ring slot is free. Rotation `(sub_idx / 8) % 8` is: 0 batch-only baseline (`sel_mask=0`, all pass timestamps untimed), 1 full per-draw detail (`PROF_DCAP_MASK`, ≥262,144 px SYSMEM passes; slowest full-panel pass with captured draws), 2 all passes timed, 3–7 the existing effect-class selection rotation. The sampled pass profile is reaped asynchronously after its GPU fence completes and published as a 30-word `GWP4` Method 18 kind 1 Note keyed by the original producer fence; non-sampled submissions remain an untimed population and schema 3 `GWK3` census Notes remain enabled for post-hoc pattern attribution (0 remaining, 1 full-panel pair, 2 single full-panel blend, 3 mid chain). The `GWP4` layout records sample sequence/mode/class, pattern, total/timed passes, batch/pass/full/mid/tail/slow durations, target dimensions/format/load-store flags/layout/ownership class, slowest-pass scissor/MRT/draws, the first two draws' timings/blend factors/proven clipped vertex bounds, first sampled texture dimensions/format/layout/ownership/view attr, first sampler word (mags/min filters decoded), 16-bit shader hash, texture count/overflow and a 16-bit FNV checksum over words 0–28. Proven geometry requires a direct draw (`vcount` 3..6) with captured attribute 0 in float2/3/4, finite vertices, and either pixel-space coordinates inside the target or NDC with a positive viewport; unproven/indirect/oversized draws return no bounds and set no geom flag. Bounds are vertex bounding-box bounds clipped to the target, not a claim that every pixel in the box is shaded.

**Kernel join and durable logs.** `GTA4L_WORK2_WORDS` is 30 in the same 512-row Method 18 ring; the schema 3 lookup skips `GWP4` rows (no false torn/conflict), and the work 2 scanner skips finished `GWK3` rows, retries partially written rows with a bounded torn fallback, and resets sequence guards on recovery-epoch or pid changes. Latches are kept in a bounded 128-entry table keyed by original producer fence with oldest-latch eviction (sampled submissions are only 1/8, so unsampled latches must not crowd out sampled ones) and a 32-entry delayed-sample table when a Note arrives before its latch; results never block latch or presentation. Per loop it emits `touch work2 loop` (seen/matched/late/detail/geom/target/tex/sampler/timing-bad/census-overflow/pattern-mismatch/blend totals, drops/torn/dup/stale/expiry/pending/mode counts), `touch work2 mode`, `touch work2 gest`, `touch work2 cp`, `touch work2 pat` (pattern timing and bbox/target-area sums) and `touch work2 meta` (target/source metadata, blend and shader summaries); notes arriving after their loop are recorded in `touch work2 late`. Profile mode adds timestamp and `CP_WAIT_FOR_IDLE` PM4 and changes no rendered output; the schema 3 census alone leaves emitted PM4 unchanged.

**Host verification (gpu194 source).** `scripts/test-gta4l-gpu-work.c` now has 188 checks, covering schema 4 decode/checksum/guards, `GWP4` ring coexistence with schema 3 (same-fence row skipped without torn/conflict), bbox helpers, and per-word corruption; `scripts/test-gta4l-gpu.py` statically pins the schema 4 magics, mode 2 strings and logging; the Rust FFI unit test covers mode 2 packing, timestamps, geometry, pattern and unproven indirect/oversized draws. `pm4_a740_test` (g++ `-Werror` and clang++ ASan/UBSan) passes with new assertions that sampled texture dimensions/attr and target attr travel with the profile extension. The full NativeMetal cargo workspace tests pass; the gpu194 kernel builds cleanly (input kernel `90c382b6`), and the regenerated NativeMetal patch `03af7d31` applies cleanly to pin `7b8620c`. Hardware gpu194 mode 2 and its matched control are pending; no probe-perturbation, sample-count or save-justification claim is made until those runs.

#### gpu194 pilot, first `gta4l-nm-work=2` run [H]

The first schema 4 boot used board source `6f4bc27` and a bundle built from `96aabc9` (NativeMetal patch `03af7d31`, built on the local macOS host because the hosted CI run failed after 15 minutes), kernel input `f2e59f57` / patched `babc0a9d`, bundle CDHash `51a75d60`, addon `3ab8941e`, payload `746fcd18`, BOOT `e5d9d8ba` and 22 loops. All 18 gates passed; HIMAX reached stage 11, the run stayed at 745 MHz with no cap/fault/recovery/timeout and `fa=0/0/0` loop 6–21. The device left TWRP at 3 s, enumerated USB at 189 s and returned at 766 s; generation 427 slot 1 had 4,094 blocks, 4,735,135 bytes and zero missing/torn blocks.

The pilot read 647 `GWP4` notes but matched only 150 to phase-1 latches (no expected-latch denominator): the delayed-sample table filled with notes from non-phase-1 submissions and dropped new samples when the current latch's note arrived (`dropS` ended at 342, `expS` at 123), and detail selection often chose a single-draw pass (20 detail samples; geometry proven for 19 draw 0 and 7 draw 1). Pattern samples were p0/p1/p2/p3 = 30/120/0/0 and sampler was always unknown. Raw pacing was 41.85 FPS vs gpu193 40.75 (+1.10 FPS, pilot only), but the missing attribution made the run unsuitable for gates. Follow-up commits `6f4bc27` and `098a965` evicted the oldest unmatched delayed sample, preferred evicting unsampled latches, shared the schema 3 Note sequence with `GWP4` so expected sampled latches can be counted, sampled every 2nd submission with a 12-slot async ring, selected the slowest full-panel pass with at least two captured draws for detail mode, scanned its captured draws for prefetch sampler metadata, and split detail target area (`dk`).

#### gpu196, corrected schema 4 pass profile [H]

The corrected boot used board source `098a965`, kernel input `92845a23` / patched `b18cdff1`, bundle CDHash `55d9ba08` (patch `7e1b20ae`, addon `d7871112`, trust `7503f99a`), payload `cf56d7d6`, BOOT `2a5f8821`, and gpu193's command line with 30 loops plus `gta4l-nm-work=2` (configured 718 B, live-panel `check_bootargs` replay 1,003 B with worst-case preflight budget 1,012 B and 20 B headroom; 745 MHz, native 1200×2000, occlusion on, mandatory copyback, batch=6, fb-wide=2, UBWC/DDR/GMEM/reuse/merge/store-elision/FBF rect/profilers off). All 18 gates passed, BOOT readback and protected checks matched, and p69 changed to `d7b08ff3`. The SM-T505N left TWRP at 2 s, enumerated Apple USB at 189 s and returned at 1,014 s (30 loops); generation 428 slot 0 retained 4,094 blocks, 4,441,275 bytes with zero missing, torn or truncated blocks (raw window prefix `2c01e19749f7`, decoded log prefix `1de51286449f`). The retained window begins at sequence 1069 with `start_marker=false`, so the early HIMAX stage-11/NativeHidInput/IOHIDEventDriver lines are not in it; HIMAX poll lines (`hid=1/0/6/0`) and 30 completed touch loops are present.

Loops 0–29 ran at 745 MHz (loops 8–29 measured 744.994–745.006 MHz), with no thermal cap (peak `max-dc=532`, 53.2 °C), GPU fault, VM fault, rejection, recovery or timeout. All 7,663 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0` and `fails=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=303`, `flip_frames=133`, `same_surface=1`, `copybacks=1278`) and `fa=0/0/0` in every loop 6–29. The `wk` lines reported `c2992 f0 s0 u57/444`, `c7116 f0 s0 u63/3240` and `c11290 f0 s0 u64/3274` (zero failures/skips; mean/max Note tunnel time 57–64 µs / 3.24–3.27 ms).

Schema 3 matched 2,016/2,016 phase-1 latches with valid CP timelines on the 30 loops, with 964 skipped refreshes reconciled by class and gesture in every loop. Schema 4 accounting closed every loop: `3581 seen = 1007 matched + 2542 evicted + 32 pending` and `2016 latches = 1007 matched + 847 evicted + 34 expired + 128 pending`. Expected sampled phase-1 latches were 1,007, matched 1,007 (100%), `seqm=0`, with zero `dropL`/`dropS`/`torn`/`dup`/`stale`/`evictE`/`expS`; the 2,542 evicted delayed entries (`evictS`) are unmatched non-phase-1 Notes whose individual origin is unavailable, the 34 expired latches (`expL`) are consistent with unsampled latches, and expected-latch evictions were zero. Modes were m0/m1/m2/m3 = 126/128/129/624 matched samples; 128 detail samples had geometry proven for 127 draw 0 and 72 draw 1, with zero timing-bad, overflow, pattern-mismatch or sequence-mismatch, and explicit unknown sampler (`samp=0`). Target and texture metadata were populated for 416 of 1,007 samples (41.3%); baseline mode 0 and class-selection samples with no timed pass carry explicit unknown metadata.

Patterns from the fence-matched schema 3 census: p0 remaining 408 frames / 204 samples (CP all / sampled / unsampled mean 5.756 / 5.831 / 5.682 ms), p1 full-panel pair 1,589 / 793 (16.982 / 16.966 / 16.998 ms), p2 single full-panel blend 19 / 10 (0.065 / 0.066 / 0.064 ms), p3 mid-chain 0 / 0.

**Interpretation limits.** The detail pass chooser prefers a large pass with two captured draws but does not identify the census opaque/blend pair: a p1 label can originate elsewhere in the submission, and only 41/102 p1 second draws recorded premultiplied blending (19 p0 second draws also recorded premultiplied blending). The 102 p1 detail samples average 2.871 ms for draw 0 and 0.398 ms for draw 1 by dividing by all detail samples; missing second draws and invalid draw timestamps become zero, and `tbad` checks batch timing only, so the low d1 mean cannot establish the cost of the required full-panel blend. Geometry is an attribute-0 coordinate heuristic, not shaded coverage: known-only p1 bounding-box means are 1,511 kpx (101 samples) for draw 0 and 171 kpx (65 samples) for draw 1 (the 1,496 / 109 figures include unknowns as zero), against a mean detail target area of 2,393 kpx. Target and first-texture metadata cover 416/1,007 samples (41.3%); texture attribution is a pass-level bindless reference proxy, and sampler zero conflates absent prefetch, unresolved descriptors, failed reads and zero-valued words. Pattern p2 denotes a large target and blend draw without proven panel coverage and has no detail samples; p3 loses classification priority to p1 despite 1,567 mid passes and 241 candidate frames in the 30 loops. Effect rotation is not validated: shader registration requires the separate pass-profiler argument (absent here), mask selection advances before being overridden and advances again for m3, and the 624 m3 joins do not establish effect-class coverage. Mode 2 emits timestamp PM4 including `CP_WAIT_FOR_IDLE`, so profiling does not leave emitted PM4 unchanged. No ≥2 ms/frame avoidable-work claim is supported by this run and no rendering change is made.

#### gpu197, matched schema 4 control [H]

The matched control used the same board source `098a965`, kernel input `92845a23` / patched `b18cdff1`, bundle CDHash `55d9ba08`, addon `d7871112` and trust `7503f99a`, with gpu196's command line without `gta4l-nm-work=2` (configured 702 B, live-panel `check_bootargs` replay 987 B with worst-case preflight budget 996 B and 36 B headroom; payload `2c3e5651`, BOOT `67b1befb`). All 18 gates passed, BOOT readback and protected checks matched, and p69 changed to `12561993`. The device left TWRP at 2 s, enumerated USB at 191 s and returned at 1,016 s. Generation 429 slot 1 retained 4,094 blocks, 4,669,938 bytes with zero missing, torn or truncated blocks (raw prefix `9803874fcd36`, decoded prefix `d6276d458afc`); the retained window begins at sequence 350 with `start_marker=false`.

HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0`), `NativeHidInput` started at 86.68 s and `IOHIDEventDriver` at 159.72 s. Loops 0–29 ran at 745 MHz (loops 8–29 measured 745 MHz), with no thermal cap (peak `max-dc=544`, 54.4 °C), GPU fault, VM fault or rejection; all 7,622 flips used exact fences and `fa=0/0/0` held for loops 6–29. The log has zero `touch work` and zero `touch work2` lines and five `wk c0 f0 s0 u0/0` reports (three direct and two kernel-client reports).

**Recovery gate failure.** The raw log records an Adreno hang at 584.081 s on fence 9164 between the loop 18 and 19 summaries (`[adreno recovery] hang #1`, `GTA4L-GPU g6 restart #1 completed=9164`). Restart completed with `replay=0 guilty=0`, SMMU `fsr=0`, and ZAP resume returned `-3145801`. The preceding copyback fence 9163 had already retired; the recovery handler kept GPU presentation enabled (`present: GPU recovery after copy-back fence=9163 had retired; not this job's, presentation stays on`) and incremented `fr=1`, invalidating damage history. `metal present recovered=0` therefore does not establish a recovery-free run, and the bounded black-frame audit ended at 404.713 s before the hang, so visual equivalence across recovery is unverified. gpu197 fails the no-recovery gate.

| Loops 8–21 | gpu197 control | gpu196 mode 2 | Δ (gpu196 − control) |
| --- | ---: | ---: | ---: |
| Swipe FPS | 41.566 | 40.825 | −0.741 FPS |
| One-refresh share | 60.307% | 59.091% | −1.217 pp |
| Flip gap over 34 ms | 6.549% | 7.195% | +0.645 pp |
| Flip gap p95 | 36.004 ms | 36.255 ms | +0.251 ms |
| Compositor GPU job | 11.090 ms | 11.278 ms | +0.188 ms |
| Motion WS job | 14.318 ms | 14.753 ms | +0.435 ms |
| Motion kernel job | 4.054 ms | 3.984 ms | −0.071 ms |
| CP per WS job | 18.141 ms | 18.564 ms | +0.423 ms |
| Input p95 | 239.560 ms | 234.252 ms | −5.309 ms |
| Commit wall / pre-handoff (final `pt`) | 6.403 / 6.332 ms | 6.823 / 6.751 ms | +0.420 / +0.419 ms |
| Missed refreshes on GPU fence | 362 | 387 | +25 |
| Missed request / queue / armed | 37 / 1 / 8 | 54 / 0 / 2 | +17 / −1 / −6 |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu197/log.log" --test "745:$LOGS/gpu196/log.log"
```

**Reading.** The gpu197 control fails the no-recovery gate because of the fence-9164 hang, and the bounded visual audit predates the hang; its pre-recovery loops 8–18 measured 41.798 FPS versus gpu196 40.825 (−0.973 FPS). The full loops 8–21 difference is therefore descriptive only: −0.741 FPS, +0.19 ms GPU job, +0.44 ms motion WS, +0.42 ms CP/WS and +0.42 ms cumulative commit wall, with input latency −5.3 ms; probe overhead remains unresolved and a clean repeat is required. gpu196 confirms 1,007/1,007 expected sampled phase-1 fence joins with valid schema-3 CP accounting, but draw-pair identity, transformed coverage, sampler resolution and effect-class coverage remain incomplete. No ≥2 ms/frame avoidable GPU work or repeatable ≥1.5 FPS visual-equivalent improvement is established. Keep rendering defaults unchanged and leave `gta4l-nm-work=2` default off.

#### GPT Astra 6.3 High audit after gpu194/gpu196/gpu197 [S]

Astra inspected the raw logs and code and replayed the pacing arithmetic. It verified all 18/18 preflight gates, readback/protected checks, identical addon `d7871112` and kernel `b18cdff1`, patch `7e1b20ae`, and the supplied pacing numbers, but found the gpu197 recovery described above, so gpu197 fails the no-recovery gate. Its corrections: gpu194 ended with cumulative `dropS=342` and `expS=123`, and its 150/647 ratio used seen Notes without an expected-latch denominator; gpu196's live-panel replay is 1,003 B and gpu197's 987 B, with worst-case preflight budgets 1,012 B and 996 B; generation 428 begins at sequence 1069 and lacks early stage-11/HID startup lines (HIMAX polling and completed gestures are present); gpu197 has five `wk c0` reports. The gpu196 accounting reconciles every loop (`3581 seen = 1007 matched + 2542 evicted + 32 pending`, `2016 latches = 1007 matched + 847 evicted + 34 expired + 128 pending`), with 964 skipped refreshes reconciled by class and gesture and exact pattern CP means for p0/p1/p2 (p3 zero). Astra also confirmed the detail-pair, draw-timing, geometry-coverage, metadata, sampler/p2/p3 and effect-rotation limitations recorded above, and corrected the claim that profiling leaves emitted PM4 unchanged because mode 2 emits timestamp and `CP_WAIT_FOR_IDLE` packets.

**Recommended next step:** repeat the uninstrumented gpu197 control as gpu198 on the same image and workload, with a host replay gate that independently rejects Adreno hang/restart records, foreign recoveries, timeouts, faults and fallback; investigate fence ownership and recovery timing if the hang repeats. Then build a default-off profiler revision with exact pass/draw ordinals, separate second-draw and timestamp-valid counters, proven transformed bounds, per-draw resource and sampler resolution, corrected shader registration/rotation, joint gesture × pattern × mode timing and missed-stage summaries, explicit truncation counters, and join invalidation across recovery epochs. Keep native 1200×2000, 745 MHz default (950 opt-in), mandatory damage-limited copyback, DDR scaling off, UBWC opt-in, occlusion on and the gpu183 GENI SPI fix. Require 18/18 gates, recovery-free 745 MHz runs, ≥95% valid attribution for quantitative claims, reconciled accounting, adequate per-cell samples and repeated matched controls before any rendering change.

#### gpu198, clean repeat of the uninstrumented control [H]

A repeat boot of the same gpu197 image (BOOT `67b1befb`, kernel `92845a23` / patched `b18cdff1`, bundle CDHash `55d9ba08`, addon `d7871112`, trust `7503f99a`, no `gta4l-nm-work=2`; p69 remained `12561993`) ran the same 30-loop workload without reflashing. It left TWRP at 3 s, enumerated USB at 189 s and returned at 1,015 s. Generation 430 slot 0 retained 4,094 blocks, 4,659,166 bytes with zero missing, torn or truncated blocks (raw prefix `af9dc5241455`, decoded prefix `28da75472ba5`); the retained window begins at sequence 372 with `start_marker=false`.

HIMAX reached stage 11 (`ready reset=0 irq=0 poll=1`, `exit st=11 err=0 id=002e1083 hid=1/0/0`), `NativeHidInput` started at 86.67 s and `IOHIDEventDriver` at 159.59 s. Loops 0–29 ran at 745 MHz (loops 8–29 measured 744.998–745.004 MHz), with no thermal cap (peak `max-dc=554`, 55.4 °C), recovery, GPU fault, VM fault or rejection: the new pacing replay recovery gate (hang/restart, foreign recovery, timeout, fault, fallback) returned zero violations. All 7,750 flips used exact fences with `back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0`, `fails=0`, `drains=0` and `fr=0`; the bounded audit covered 1,280 frames (`black returns=0`, `tiles=296`, `flip_frames=124`, `same_surface=5`, `copybacks=1278`) and `fa=0/0/0` held in loops 6–29. The log has zero `touch work`/`work2` lines and five `wk c0 f0 s0 u0/0` reports (three direct and two kernel-client); final cumulative `pt` was `c7595 6360/6289/71/16353`.

| Loops 8–21 | gpu198 clean control | gpu196 mode 2 | Δ (gpu196 − control) |
| --- | ---: | ---: | ---: |
| Swipe FPS | 42.247 | 40.825 | −1.422 FPS |
| One-refresh share | 63.308% | 59.091% | −4.217 pp |
| Flip gap over 34 ms | 6.236% | 7.195% | +0.959 pp |
| Flip gap p95 | 34.828 ms | 36.255 ms | +1.427 ms |
| Compositor GPU job | 11.050 ms | 11.278 ms | +0.229 ms |
| Motion WS job | 14.482 ms | 14.753 ms | +0.271 ms |
| Motion kernel job | 3.979 ms | 3.984 ms | +0.004 ms |
| CP per WS job | 18.268 ms | 18.564 ms | +0.296 ms |
| Input p95 | 238.948 ms | 234.252 ms | −4.696 ms |
| Commit wall / pre-handoff (final `pt`) | 6.360 / 6.289 ms | 6.823 / 6.751 ms | +0.463 / +0.462 ms |
| Missed refreshes on GPU fence | 369 | 387 | +18 |
| Missed request / queue / armed | 20 / 0 / 4 | 54 / 0 / 2 | +34 / 0 / −2 |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu198/log.log" --test "745:$LOGS/gpu196/log.log"
```

**Reading.** The same gpu197 image with gpu197's command line completed cleanly on repeat, so the fence-9164 hang did not reproduce in this workload; gpu197 still fails its own run's no-recovery gate, while gpu198 provides a recovery-free matched control. The recovery-free pair measures a descriptive gpu196 cost of −1.422 FPS (just under the 1.5 FPS threshold), +0.23 ms GPU job, +0.27 ms motion WS, +0.30 ms CP/WS, +0.46 ms cumulative commit wall and −4.22 pp one-refresh, so probe perturbation is small but near the threshold and should not be treated as zero; the two controls differ by 0.68 FPS (41.566 vs 42.247), so another clean control before a quantitative probe-cost claim is warranted. No ≥2 ms/frame avoidable GPU work or repeatable ≥1.5 FPS rendering improvement is established. Keep rendering defaults unchanged, leave `gta4l-nm-work=2` default off, and proceed with the profiler revision rather than a rendering change.

#### gpu199, schema 5 work profile revision [H]

The gpu199 revision used board source `b36ce34`, kernel input `69ce5bb3` / patched `95ab243b`, bundle CDHash `1c9dc719` (NativeMetal patch `f6b1aad7`, addon `af6ea2b3`, trust `73c73b91`), payload `b63e9ac6`, BOOT `0a98f68e`, and the gpu196 30-loop command line plus `gta4l-nm-work=2` (configured 718 B, live-panel `check_bootargs` 1,003 B, worst-case preflight budget 1,012 B, 20 B headroom). All 18 preflight gates passed; BOOT readback and protected checks matched; p69 changed from `12561993` to `d7dd0ad5`. The SM-T505N left TWRP at 3 s, enumerated Apple USB at 192 s and returned at 1,015 s. Generation 431 slot 1 retained 4,094 blocks, 3,935,960 bytes with zero missing, torn or truncated blocks (raw prefix `26158400c982`, decoded prefix `50595b72c734`); the retained window starts at sequence 1353 with `start_marker=false`, so early HIMAX stage-11/NativeHidInput/IOHIDEventDriver lines are not retained; 117 HIMAX poll lines and 30 completed touch loops are present.

Loops 0–29 ran at 745 MHz (loops 8–29 measured 745 MHz), with no thermal cap (peak `max-dc=548`, 54.8 °C), recovery, GPU fault, VM fault or rejection (new pacing recovery gate: zero violations). All 7,467 flips used exact fences (`back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0`, `fails=0`, `drains=0`); the bounded audit covered 1,280 frames (`black returns=0`, `tiles=360`, `flip_frames=155`, `same_surface=2`, `copybacks=1278`) and `fa=0/0/0` in loops 7–29 (loop 6 had a nonzero audit sample). The `wk` lines were `c2647 f0 s0 u60/1187`, `c6651 f0 s0 u64/1187` and `c10626 f0 s0 u66/1276` (five reports: three direct, two kernel-client); final cumulative `pt` was `c7411 6938/6867/70/16287`.

Schema 3 matched 2,002/2,002 phase-1 latches with valid CP timelines; motion missed stages totaled 101 request / 2 queue / 841 fence / 7 armed / 0 unknown (951). Schema 5 work2 accounting: 997 expected sampled latches, 997 matched (100%), `seqm=0`, detail=126, zero `dropL`/`dropS`/`torn`/`dup`/`stale`/`evictE`/`expS`/`truncE`/`truncD`; cumulative `evictL=845`, `evictS=2462`, `expL=32`, `inv=0`; modes m0/m1/m2/m3=122/126/126/623. All 126 detail samples had a second draw present and valid d0/d1 timestamps (`d1p=126`, `d0v=126`, `d1v=126`), geometry proven for 125 draw 0 and 79 draw 1; sampler attribution resolved explicitly as absent prefetch for all 126 detail samples (`sabs=126`, `sunr=0`, `szero=0`, `dtex=0`) rather than a conflated zero; target/texture metadata covered 526/997 samples (52.7%) with explicit unknown for the rest. Effect-class selection counts were c1 none=208, c2 unknown=86, c3 copy=91, c4 clear=94, c5 down=90, c6 blur=92, c10 comp=84, c15 all=252, showing one selection advance per mode-3 sample with mode-2 shader registration active. Joint gesture×pattern×mode lines (251 `gp` records) missed-stage totals reconciled exactly with the motion totals (101/2/841/7/0 = 951).

Patterns with mid-chain priority: p0 remaining 374 frames / 188 samples (CP all / sampled mean 5.711 / 5.654 ms), p1 pair 1,302 / 641 (15.794 / 15.660 ms), p2 single full-panel blend 16 / 9 (0.067 / 0.070 ms), p3 mid-chain 310 / 159 (21.390 / 21.441 ms). Detail counts p0/p1/p2/p3 = 22/79/2/23; p3 detail draw 0 covered the full 2,400 kpx target on 23/23 proven samples. No ≥2 ms/frame avoidable GPU work or rendering change is established; geometry is still attribute-0 bounds (p1 known-only mean 1,144 kpx draw 0 / 217 kpx draw 1, p3 draw 0 2,400 kpx), sampler remains unknown because captured draws carry no prefetch descriptors, and source ownership remains pass-level.

#### gpu200, matched schema 5 control [H]

The matched control used the same board source `b36ce34`, kernel `69ce5bb3` / `95ab243b`, bundle `1c9dc719` (patch `f6b1aad7`, addon `af6ea2b3`, trust `73c73b91`), without `gta4l-nm-work=2` (configured 702 B, live-panel replay 987 B, worst-case preflight budget 996 B, 36 B headroom; payload `b360b663`, BOOT `a40a8b4a`). All 18 gates passed, BOOT readback and protected checks matched, and p69 changed from `d7dd0ad5` to `ae7f986e`. The device left TWRP at 2 s, enumerated USB at 189 s and returned at 1,013 s. Generation 432 slot 0 retained 4,094 blocks, 4,708,342 bytes with zero missing/torn (raw prefix `66b5ff58b701`, decoded prefix `841d524ef101`; start seq330, `start_marker=false`).

HIMAX reached stage 11 (`ready reset=0 irq=0 poll=1`, `exit st=11 err=0 id=002e1083 hid=1/0/0`), `NativeHidInput` started at 86.73 s and `IOHIDEventDriver` at 160.20 s. Loops 0–29 ran at 745 MHz (loops 8–29 measured 745 MHz), with no thermal cap (peak `max-dc=560`, 56.0 °C), recovery, fault or rejection (recovery gate zero violations); 7,595 flips used exact fences and `fa=0/0/0` held for loops 6–29. The log has zero `touch work`/`work2` lines and five `wk c0 f0 s0 u0/0` reports; final `pt` was `c7587 6420/6350/70/16814`.

| Loops 8–21 | gpu200 clean control | gpu199 mode 2 | Δ (gpu199 − control) |
| --- | ---: | ---: | ---: |
| Swipe FPS | 41.699 | 40.725 | −0.975 FPS |
| One-refresh share | 61.905% | 57.464% | −4.440 pp |
| Flip gap over 34 ms | 7.830% | 7.143% | −0.687 pp |
| Flip gap p95 | 35.251 ms | 36.212 ms | +0.961 ms |
| Compositor GPU job | 11.111 ms | 11.046 ms | −0.064 ms |
| Motion WS job | 14.043 ms | 14.495 ms | +0.453 ms |
| Motion kernel job | 3.933 ms | 3.913 ms | −0.020 ms |
| CP per WS job | 17.859 ms | 18.322 ms | +0.463 ms |
| Input p95 | 237.714 ms | 243.975 ms | +6.260 ms |
| Commit wall / pre-handoff (final `pt`) | 6.420 / 6.350 ms | 6.938 / 6.867 ms | +0.518 / +0.517 ms |
| Missed refreshes on GPU fence | 358 | 396 | +38 |
| Missed request / queue / armed | 47 / 0 / 5 | 36 / 1 / 4 | −11 / +1 / −1 |

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu200/log.log" --test "745:$LOGS/gpu199/log.log"
```

**Reading.** Both boots pass the recovery gate and hardware checks. Schema 5 fixes the gpu196 accounting/metadata caveats: all detail samples have second draws and valid timestamps, truncation and sampler resolution states are explicit, effect-class rotation is populated across registered classes, pattern 3 is separable, and joint gesture×pattern×mode missed stages reconcile exactly. The clean pair still shows no ≥2 ms/frame avoidable-work case; gpu200 also shows the earlier gpu198/gpu199 control spread (41.699 vs 42.247 FPS), so the probe cost is approximately −1.0 FPS (below the 1.5 FPS threshold) with modest timing displacement (+0.46 ms motion WS/CP, +0.52 ms commit wall). Keep rendering defaults unchanged, leave `gta4l-nm-work=2` default off, and treat the remaining sampler/per-draw pixel-coverage limitation as a profiler limitation rather than evidence for a renderer change.

#### gpu201, schema 6 partial-occlusion measurement [H]

The gpu201 revision used board source `238f1da`, kernel input `0c5cdef8` / patched `312d5468`, bundle CDHash `fa3902c8` (NativeMetal patch `ce410dce`, addon `53591030`, trust `06eed655`), payload `d464805d`, BOOT `1752645f`, and gpu196's command line with `gta4l-touch-loops=85` plus `gta4l-nm-work=2` (configured 719 B, worst-case with the longest panel token and every default 1,013 B, limit 1,022 B, headroom 9 B). It extends `metal-plan`'s backward occlusion analysis in diagnostic-only mode: no rendering command changes, removal decisions and all existing occlusion safety exclusions are preserved, and the partial-occlusion analysis runs only when a mode-1 work2 detail trace is requested. `gta4l-nm-work=2` is now GWP6 schema 6, packing per-surviving-draw conservative region bounds, the union of later proven opaque cover rectangles before any destination-reading draw, the smallest safe remaining scissor, covered/save pixel sums, pixel-proportional per-draw GPU-time-weighted strict/optimistic bounds, the top candidate draw ordinal/flags/time, and explicit match/truncation/timestamp/overflow quality flags. Schema 5 bbox/texture/sampler/blend fields are dropped. Host validation: `metal-plan` 94 tests (new partial-occlusion strip/interior/destination-read/unproven/union tests), `native-metal-v2-ffi` 65 tests (GWP6 packer/quality tests), C work header 189 checks, GPU host suite and 11 pacing tests pass (pacing replay now accepts explicit inclusive `--base-window`/`--test-window` ranges; commit `4cba8fd`). All 18 preflight gates passed for both images; BOOT readback and protected checks matched; p69 changed `ae7f986e` -> `dd7444fb` for gpu201 and `dd7444fb` -> `d6316d5a` for gpu202.

Clean gpu201 boots (three boots, same image, no reflash between them):

- Boot 1 left TWRP at 2 s, enumerated Apple USB at 192 s and returned at 1,664 s. Generation 433 slot 1 retained 4,094 blocks, 1,827,205 bytes with zero missing/torn (raw prefix `a7192acf212c`, decoded prefix `62318e18a534`; start seq7097, `start_marker=false`; loops 50-84 retained because the end-of-run screenshots rolled the earlier loops out of the log window; 113 HIMAX poll lines present, early HID startup lines not retained). Loops ran at 745 MHz with no cap/fault/recovery/rejection (recovery gate zero violations), peak `max-dc=529` (52.9 C), 21,300 exact flips, `fa=0/0/0` on all 35 retained post-loop lines, final `pt` `c21293 6850/6780/70/15640`, `wk` zero failures/skips. Schema 6: 35 loops, exp=matched=1,179 (100%), detail=150/150 valid (`occb=0`, no truncation/drops/torn/dup/stale/inv/late/seqm), patterns p0/p1/p2/p3 detail 25/112/1/12.
- Repeat boot `gpu201rep` left at 2 s, enumerated USB at 192 s and returned at 1,667 s. Generation 434 slot 0 retained 4,094 blocks, 1,846,218 bytes (raw `f0461ea76ff3`, decoded `26cd0598ca37`; start seq6973, `start_marker=false`; loops 50-84). 745 MHz, peak `max-dc=582` (58.2 C), zero recovery-gate violations, 21,186 exact flips, `fa=0/0/0` on all 35 retained loops, final `pt` `c21179 6783/6712/70/15790`; schema 6 detail 147/147 valid.
- Repeat boot `gpu201rep2` (excluded) left at 2 s, enumerated USB at 190 s and returned at 1,665 s. Generation 435 slot 1 retained 4,094 blocks, 1,879,644 bytes (raw `20c2806b8723`, decoded `9ff452165000`; start seq6221; loops 42-84). An Adreno hang occurred at 976.542 s on fence 23434 (ZAP resume `-3145801`, restart #1) while presentation stayed on; the recovery gate reports violations, so this boot is excluded.
- Repeat boot `gpu201rep3` left at 2 s, enumerated USB at 187 s and returned at 1,667 s. Generation 436 slot 0 retained 4,094 blocks, 1,844,629 bytes (raw `81e688c1c4c5`, decoded `922ff08bf0ea`; start seq7087; loops 50-84). 745 MHz, peak `max-dc=579` (57.9 C), zero recovery-gate violations, 21,202 exact flips, `fa=0/0/0` on all 35 retained loops, final `pt` `c21194 6712/6641/70/15796`; schema 6 detail 147/147 valid.

Across the three clean gpu201 boots (105 loops total): exp=matched=3,554 (100%), detail=444/444 valid (`occb=0`, `olog=444/0`), zero truncation, drops, torn, duplicate, stale, epoch invalidation, late or sequence-mismatch lines, and every detail sample had a second draw with valid d0/d1 timestamps. Pattern detail counts p0/p1/p2/p3 = 98/292/7/47; average surviving draws/geometry-proven p0 16.21/9.02, p1 20.17/9.93, p2 9.00/5.86, p3 16.17/8.06. Combined p1 detail first-two-draw timings are 2.286/0.260 ms (667,422/292 and 75,785/292 µs). **Partial-occlusion result: zero strict and zero optimistic scissor-save candidates in all 444 detail samples (`nc=no=sk=so=ws=wo=0` everywhere), zero union-full draws, zero overflow/timestamp/alignment/fallback/pass-eligibility failures, and a workload-weighted optimistic bound of 0.000 ms/frame** (frame shares p0/p1/p2/p3 = 20.9/62.8/1.4/15.0%). One p1 Home sample (loop 59, fence 29488, missed=3, g4) had `cv=1` with 1,859 kpx covered across two geometry-proven survivors, but `sk=so=ws=wo=0`: the cover is interior, so the smallest safe remaining scissor does not shrink. Every other sample had no overlap at all; all 444 samples carry `no_cand` and 443 carry `unproven`. Decision-critical p1 valid samples per gesture are g1=43, g2=103, g3=112, g4=34 (all >=30).

Matched control gpu202 used the same board source `238f1da`, kernel `0c5cdef8`/`312d5468`, bundle `fa3902c8` and addon `53591030` without `gta4l-nm-work=2` (configured 702 B, worst-case 996 B, headroom 26 B; payload `80dc4f82`, BOOT `6959f155`). All 18 gates passed; BOOT readback and protected checks matched. It left TWRP at 2 s, enumerated Apple USB at 194 s and returned at 1,017 s. HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0`), `NativeHidInput` started at 86.71 s and `IOHIDEventDriver` at 160.38 s. Generation 437 slot 1 retained 4,094 blocks, 4,672,369 bytes with zero missing/torn (raw `7a550a400919`, decoded `880d1c56746e`; start seq426, `start_marker=false`). All 30 loops completed at 745 MHz (peak `max-dc=601`, 60.1 C) with zero work/work2 lines, five `wk c0 f0 s0 u0/0` reports (three direct and two kernel-client), 7,775 exact flips, `fa=0/0/0` on loops 6-29 and final `pt` `c7564 6383/6310/73/16445`. However, the control boot hit an Adreno hang at 681.848 s on fence 13598 (ZAP resume `-3145801`, restart #1; presentation stayed on), so it fails the recovery gate and is not a clean matched control. Descriptive pre-recovery comparison over matched 14-loop windows (gpu202 loops 10-23 vs gpu201 loops 50-63): 41.226 vs 40.436 FPS (−0.790 FPS), one-refresh 59.998 vs 58.596% (−1.402 pp), GPU job 11.174 vs 10.837 ms, motion WS 14.712 vs 14.318 ms, motion kernel 3.942 vs 3.841 ms, CP/WS 18.380 vs 17.964 ms, missed GPU fences 400 vs 356; this is descriptive only, not a clean probe-cost measurement.

**Reading.** The partial-occlusion hypothesis is falsified: with all existing occlusion safety rules preserved, surviving p1 draws have no overlapping later proven opaque covers (one interior-covered sample leaves the rectangular scissor unchanged), so the optimistic avoidable GPU bound is 0.000 ms/frame, far below the >=2 ms/frame requirement. Do not implement scissor reduction, pass reuse or any rendering change from this result; keep rendering defaults unchanged and `gta4l-nm-work=2` default off. Two Adreno hangs during these long instrumented/control boots (gpu201rep2 and gpu202, same ZAP resume failure and harmless presentation continuation) also make repeated long diagnostic boots unattractive; the next step should be a single concrete renderer or scheduling experiment with one normal 30-loop test/control pair rather than further profiler repeats.

#### gpu203, default-off render-pass boundary overlap [S]

The gpu203 revision adds the default-off `gta4l-nm-overlap=1` boot argument on top of the NativeMetal ObjC segment machinery (`NativeMetal/gta4l-a610-gen6.patch` `d7ed4645`, applies cleanly to pin `7b8620c`). At the start of a render encoder, when a prior render pass has already encoded GPU commands and the unsealed batch has no pending shadow-reservation entries or direct-access records, the frontend calls `_sealCurrentBatchSegmentWithOverlap:YES`: the completed pass becomes a prefix `NMV2CmdSegment` and a fresh batch remains as the tail (final pass and later work). The existing ordered commit loop submits prefix segments in order before the tail, allowing prefix GPU work to start while tail Rust preparation/emission/cache-clean/submission runs. Overlap-only segments do not block inline submit or coalescing leaders; any segment carrying shadow or direct state would synchronize synchronously in the existing loop, so boundaries with pending shadow/direct state are refused and left unsplit. Tail presentation, shadow/direct/UBO/event handling and failure cleanup stay on the existing segment/tail paths. A compact `ov` line (with `gta4l-nm-timing`) reports cumulative split frames, ineligible frames, refused boundaries, extra submissions, average prefix and tail commit microseconds, average tail preparation window microseconds, and split frames with prefix in flight at tail start/ready. Rendering defaults and kernel behavior are unchanged; the argument is opt-in.

Host validation: the new ObjC++ runtime test `test_overlap_render_pass_segments_and_fallback` covers single-pass ineligible fallback, two-pass split vs overlap-off control, three-pass two-prefix splits, pending-shadow refusal with synchronous completion, two-CB FIFO presentation with tail present, and invalid second-pass descriptor failure with no prefix submission. It and the existing shadow-async, scheduled-present/FIFO and failed-event tests pass in a release host-mock build; the local full host suite still has an unrelated pre-existing specialized-function cache assertion failure and debug host-mock stack overflow in `prepare_batch_impl`. The kernel input `35a02990` (with commit `63692c4`'s Adreno740 hang-guard patch `c22aa121`) was rebuilt for the pair and patched to `8f3117d0`; NativeMetal patch `d7ed4645` built bundle CDHash `65b981ab`, addon `9845736d` and trust `d497bda2`. All 18 preflight gates passed for both images; BOOT readback and protected checks matched; p69 changed `d6316d5a` -> `1b828281` (gpu203 test) and `1b828281` -> `a74267b1` (gpu203ctl control).

gpu203 test used the gpu202 30-loop command line plus `gta4l-nm-overlap=1` (gta4l-nm-work=2 and pass profiling absent; configured 721 B, worst-case with the longest panel token and every default 1,015 B, limit 1,022 B, headroom 7 B; payload `8f430b4c`, BOOT `ac732d0a`). It left TWRP at 2 s, enumerated Apple USB at 194 s and returned at 1,018 s. Generation 438 slot 0 retained 4,094 blocks, 4,668,133 bytes with zero missing, torn or truncated blocks (raw window prefix `2097605655c1`, decoded log prefix `9593c9b61504`; start seq422, `start_marker=false`). HIMAX reached stage 11 (`ready reset=0 irq=0 poll=1`, `exit st=11 err=0 id=002e1083`; exit hid field 0/0/0, polls hid=1/0/6/0), `NativeHidInput` started at 86.71 s and `IOHIDEventDriver` at 163.14 s. All 30 loops ran at 745 MHz (loops 8-29 measured 745 MHz), peak `max-dc=510` (51.0 C), zero recovery-gate violations, 7,676 exact flips (`back_reuse=0`, `gpu_timeouts=0`, `latch_timeouts=0`, `fails=0`, `drains=0`, `fr=0`), bounded audit 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=116`, `flip_tiles=413`, `same_surface=1`, `copybacks=1278`), `fa=0/0/0` in loops 6-29, zero work/work2/pp lines, four `wk c0 f0 s0 u0/0` reports (two direct and two kernel-client), final `pt` `c7545 6755/6684/71/16497 x7545/6475/627/0/0`. The `ov` lines were `f160 i2275 r2210 x162 p1339 t7096 w7271 n160 s160` at 475.7 s, `f413 i5086 r4943 x415 p1229 t7157 w7330 n413 s413` at 635.8 s and `f627 i6925 r6561 x901 p1006 t7164 w7332 n627 s627` at 814.4 s. Cumulative eligibility was 627 split frames out of 7,552 render-pass frames (8.3%); 6,561 of the 6,925 ineligible frames (94.8%) were refused for pending shadow/direct state. Extra submissions totaled 901 (1.44 per split frame), average prefix commit 1,006 us, average tail commit 7,164 us and tail prep window 7,332 us; every split frame had the prefix in flight at both tail start and tail ready (`n=s=627`), so the overlap was fully exposed when eligible.

gpu203ctl matched control used the same board source, kernel `35a02990`/`8f3117d0`, bundle `65b981ab`, addon `9845736d` and 30-loop command line without `gta4l-nm-overlap=1` (configured 702 B, worst-case 996 B, headroom 26 B; payload `4f41ac4d`, BOOT `c77efa61`). All 18 gates passed; BOOT readback and protected checks matched. It left TWRP at 2 s, enumerated Apple USB at 193 s and returned at 1,014 s. HIMAX reached stage 11 (`exit st=11 err=0 id=002e1083 hid=1/0/0`), `NativeHidInput` started at 86.98 s and `IOHIDEventDriver` at 161.22 s. Generation 439 slot 1 retained 4,094 blocks, 4,666,652 bytes with zero missing/torn (raw window prefix `f5241c2ee17c`, decoded log prefix `fb77e97ce0b3`; start seq364, `start_marker=false`). All 30 loops ran at 745 MHz, peak `max-dc=526` (52.6 C), zero recovery-gate violations, 7,759 exact flips (`back_reuse=0`, all timeouts/fails zero, `drains=0`, `fr=0`), bounded audit 1,280 frames (`black returns=0`, `tiles=0`, `peak=0`, `flip_frames=106`, `flip_tiles=327`, `same_surface=1`, `copybacks=1278`), `fa=0/0/0` in loops 6-29, zero work/work2/pp lines, five `wk c0 f0 s0 u0/0` reports (three direct and two kernel-client), final `pt` `c7754 6539/6470/69/16182 x7754/6703/0/0/0`.

| Loops 8–21 | gpu203ctl control | gpu203 overlap | Δ (overlap − control) |
| --- | ---: | ---: | ---: |
| Swipe FPS | 41.306 | 42.001 | +0.695 FPS |
| One-refresh share | 60.294% | 61.652% | +1.357 pp |
| Flip gap over 34 ms | 7.143% | 6.513% | −0.630 pp |
| Flip gap p95 | 35.706 ms | 34.601 ms | −1.105 ms |
| Compositor GPU job | 10.758 ms | 9.579 ms | −1.178 ms |
| Motion WS job | 14.138 ms | 12.495 ms | −1.643 ms |
| Motion kernel job | 3.948 ms | 3.808 ms | −0.140 ms |
| CP per WS job | 17.867 ms | 15.840 ms | −2.027 ms |
| Input p95 | 243.252 ms | 244.006 ms | +0.754 ms |
| Commit wall / pre-handoff (final `pt`) | 6.539 / 6.470 ms | 6.755 / 6.684 ms | +0.216 / +0.214 ms |
| Missed refreshes on GPU fence | 388 | 367 | −21 |
| Fence misses per measured interval | 0.4101 | 0.4051 | −0.0050 |
| Missed request / queue / armed | 30 / 1 / 6 | 25 / 0 / 4 | −5 / −1 / −2 |

Loops 8–29 consistency: 41.807 vs 41.538 FPS (+0.269), one-refresh 61.538% vs 60.738% (+0.801 pp), flip gap >34 ms 7.195% vs 7.093% (+0.102 pp), p95 35.319 vs 35.563 ms (−0.244 ms), GPU job 9.618 vs 10.916 ms (−1.298 ms), motion WS 12.598 vs 14.138 ms (−1.540 ms), motion kernel 3.849 vs 3.891 ms (−0.042 ms), CP per WS job 15.879 vs 17.867 ms (−1.988 ms), input p95 239.948 vs 240.767 ms (−0.819 ms), missed GPU fence 576 vs 606 (−30; 0.4003 vs 0.4092 per interval), missed request/queue/armed 55/0/4 vs 44/1/7. In the primary window the Widgets gesture's WS job fell 19.546 -> 12.651 ms (−6.895 ms) while its kernel job rose 4.492 -> 4.602 ms; Back WS fell 14.654 -> 12.852 ms, while Search and Home WS were nearly unchanged (−0.122 and −0.111 ms).

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu203ctl/log.log" --test "745:$LOGS/gpu203/log.log" --base-window 8:29 --test-window 8:29
```

**Reading and gate decision.** Both boots pass all 18 gates, stay at 745 MHz with no thermal cap/recovery/fault/timeout/fallback, keep exact fences and visual-audit equivalence, and both are clean with the new hang-guard kernel (no hang/restart in either 30-loop run; the previous gpu202 control hung at 681.8 s). Fence misses per interval fell and input p95 did not regress (within ±1 ms). The overlap is real on eligible frames: the `ov` counters show all 627 split frames had the prefix still in flight at tail ready, and the heavy Widgets WS job fell by 6.9 ms. However the experiment fails the promotion gates: only 8.3% of render-pass frames were eligible because 94.8% of ineligible frames were refused for pending shadow/direct batch state; the FPS gain is +0.695 in the primary window and +0.269 in loops 8–29, both below the required ≥1.5 FPS; the workload-weighted net critical-path reduction is marginal (CP per WS job −2.027 ms primary but −1.988 ms consistency, and only 0.40 ms/frame interval saved by the primary FPS delta); and each extra prefix submission costs about 1.006 ms of commit CPU, raising final commit wall by 0.22 ms despite the overlap (901 extra submissions for 627 split frames). Keep `gta4l-nm-overlap=1` default off and make no rendering-default change. Any future retry must first raise safe eligibility (for example, asynchronous read-only shadow reservation release or direct-lease retirement in prefix segments) and reduce per-boundary submission overhead; do not enable overlap by default from this result. The 60 FPS objective remains unresolved.

**Astra audit after gpu203 (high effort).** Astra reproduced the recorded arithmetic and hardware checks and agreed with rejection, correcting the interpretation: pacing divides accumulated compositor/kernel GPU time by compositor **jobs**, and overlap intentionally increases that job count. Recomputing from per-gesture `ws_sum`/`kern_sum`, loops 8–21 control vs overlap had measured intervals 946 vs 906, compositor jobs 1,027 vs 1,096, jobs/interval 1.086 vs 1.210, median CP/job 17.867 vs 15.840 ms, pooled CP/interval 19.491 vs 19.352 ms (**−0.139 ms**, not −2.027 ms/frame), pooled compositor time per active latch 10.896 vs 11.181 ms, and pooled swipe FPS 41.400 vs 41.751. Widgets 8–21 had intervals 130 vs 92, jobs 146 vs 172, median job 19.546 vs 12.651 ms, pooled compositor time/interval 21.858 vs 23.884 ms and pooled FPS 34.211 vs 33.659: the −6.895 ms Widgets job delta establishes no frame-time saving. Holding control gesture interval weights and applying each arm's misses/interval gives 41.400 vs 41.369 FPS (**−0.031**) in loops 8–21 and 41.543 vs 41.328 (**−0.215**) in 8–29, so gesture mix accounts for the pooled FPS gain. Omitted results: median first response rose 14.662 ms primary / 11.523 ms extended; Widgets median first response rose 320.380 -> 381.702 ms; test loop 8 had zero Widgets intervals (13/14 valid Widgets FPS samples); flip-gap percentiles are presentation-request spacing through `presentPace`, while actual latch-gap p95 medians were ~33.722 vs 33.540 ms. `ov` limits: `f`/`i`/`r` count command buffers; `r` marks an unsplit buffer that hit at least one unsafe boundary, not total refused boundaries or recoverable share; `n=s=627` only means the last prefix fence had not been observed retired at both samples, and fence state uses software retirement/shared status so a queued prefix qualifies — concurrent GPU execution throughout the 7.332 ms window is unproven. `p=1006` is elapsed time inside the prefix commit call, excluding surrounding preparation; it is neither incremental CPU time nor proof splitting caused the full 0.216 ms commit-wall rise. Both preflight manifests record HEAD `63692c4`, while `475804a` records the identical verified patch; preserve both facts. The bounded visual audit passed, but pixel equivalence and hang-guard effectiveness remain unestablished by two clean boots (no hang occurred to exercise it).

Astra ranked a **default-off vectorized compute copyback (`gta4l-fb-cs=1`, gpu204)** ahead of another overlap attempt: target `flipBackSubmit` in `package/Gta4lGpuNative.cpp`, copy aligned linear BGRA8 with coalesced 128-bit loads/stores in a fixed A610 compute shader, reuse the existing damage rectangle, pitches, imported surfaces, ring, fence, retirement and recovery paths, preserve padding and bytes outside the rectangle, and retain the wide A2D path for unsupported geometry, aliasing, small rectangles or unavailable compute resources while preserving producer visibility/cache flush/consumer invalidation. A full-panel copy moves 19.2 MB; 2 ms requires 9.6 GB/s effective throughput with unchanged DDR. Host qualification would cover compute PM4 fixtures, differential shader addressing across dimensions/strides/clips/guard regions, import lifetime/failure/timeout/recovery/exact-fence/fallback, compact backend/bytes/CP/refusal counters, and pacing replay job counts/per-interval work/pooled FPS/fixed gesture weights/first-response. The pair would use identical rebuilt kernel/bundle and gpu203ctl arguments plus only `gta4l-fb-cs=1` (fits 26 B control headroom), 30 loops, windows 8–21 and 8–29, bounded byte-equivalence with guard regions, and require ≥2 ms workload-weighted GPU saving and ≥1.5 FPS surviving gesture normalization and the extended window with no first-response/input/commit regression. Further overlap is deferred: eligibility expansion adds shadow-reservation/direct-lease/aliasing/failure complexity without evidence of per-frame gain, and host tests still lack injected failure after a successful prefix submission, a real prefix-to-tail read dependency, and asynchronous prefix retirement under aliasing. Astra also checked gpu187's three 28-draw captures: all show matching first-two-draw positions and constant first-draw vertex color ~(55,69,85,255), supporting later investigation of exact constant-background blend fusion (ranked behind copyback). Even eliminating all kernel copyback would leave some Widgets workloads above 16.67 ms; **60 FPS remains unresolved**.

#### gpu204, default-off A610 compute copyback [S][H]

The gpu204 revision adds the default-off `gta4l-fb-cs=1` compute copyback. `package/Gta4lGpuCs.h` carries a fixed 64-dword A610 IR3 compute shader (64x1x1 workgroup, four constant vec4s, coalesced 128-bit `ldg.a`/`stg.a`, dispatch grid `(ceil(width_vecs/64), height, 1)`) and builds the A610 compute batch (cache barrier, static init, compute pipeline state, shader preload, constants, `SP_CS_NDRANGE`, `CP_EXEC_CS`, WFI, always-on-counter stamps). `gta4l_cs_eligible` limits the path to 1:1 linear copies of at least 16 KiB with row widths divisible by 4 pixels, 16-byte-aligned bases and non-overlapping padded source/destination spans. `flipBackSubmit` uploads the shader once into a dedicated 4 KiB BO at `kPresentCsIova` and uses the existing scoped-import submission, fence, retirement and recovery path; unsupported geometry, small cuts, overlap or shader/BO/job failure fall back to the wide A2D copy. `metal cs` logs compute jobs, A2D fallbacks and last reason, bytes and compute CP `jobs/mean/max us`; `metal flip async back_cp` logs the combined copy-back CP time.

Host validation: `python3 scripts/test-gta4l-gpu.py --require` passes the PM4 word, eligibility/refusal, fallback and CPU differential-addressing tests (nine geometries with guard bytes), including explicit numeric A6XX PM4 opcode checks added with the fix below; the kernel built with `-Werror`. The first hardware boot of gpu204 (commit `deba1cd`) hung fence 11 on its first compute copyback at about 301 s: `CP_PROTECT_STATUS=0x600000` (`CP_HALTED|ACCESS_VIOLATION`), `CP_HW_FAULT=0`, SMMU `fsr=0`, `CP_STATUS_1=0x8100430e`, `CP_IB1_BASE=0x100100000`, `CP_IB1_REM_SIZE=0`; the recovery turned GPU presentation off. Root cause: `GTA4L_PRESENT_CP_EXEC_CS` was defined as `33` (`0x21`, `CP_REG_RMW`) instead of `51` (`0x33`, `CP_EXEC_CS`), so the compute batch issued a 4-word register RMW at register 0 and tripped CP protection before any dispatch. Commit `e7c4315` corrects the opcode to `51` and pins all A6XX opcode values in `scripts/test-gta4l-gpu-present.c`. Both preflights record HEAD `deba1cd`; `e7c4315` records the identical verified source change. Kernel input `36d266ae` rebuilt and patched to `6ac4f14e`; bundle CDHash `65b981ab`, addon `9845736d`, trust `d497bda2`. All 18 gates passed for both images; BOOT-only flash readback, protected partitions, EFS/sec_efs/recovery and vroots matched (test BOOT `704ace5e`, payload `1c9f4d50`, p69 `f0d76e6b` -> `21ab8b9b`; control BOOT `9eb07ad9`, payload `2162c2fd`, p69 `21ab8b9b` -> `06faa7c2`).

Matched pair: `gpu204fix` (test) and `gpu204fixctl` (control) used the same kernel/bundle and 30-loop command line, with only `gta4l-fb-cs=1` added (test configured 716 B, worst-case panel/default 1,010 B, headroom 12 B; control 702/996 B, headroom 26 B). Both boots ran all 30 loops at 745 MHz with no thermal cap, recovery, fault, VM fault or timeout; HIMAX reached stage 11, `NativeHidInput` started at 86.72/86.75 s and `IOHIDEventDriver` started at 160.46/160.90 s; `fa=0/0/0` in loops 6-29; damage sum `checks=0 bad=0`. Test log generation 441 slot 1 retained 4,094 blocks, 4,669,058 bytes with zero missing/torn (raw prefix `a02e1afd9c23`, decoded prefix `f34e2ed19862`; start seq 378, `start_marker=false`); control generation 442 slot 0 retained 4,094 blocks, 4,655,190 bytes (raw `6df5ebb4ff9f`, decoded `2ac93ddca442`; start seq 392, `start_marker=false`). Test left TWRP at 2 s, enumerated Apple USB at 187 s and returned at 1,017 s; control 2/187/1,012 s.

Whole-boot counters: test compute jobs `7025`, fallbacks `233` (`why=3`, geometry), copied bytes `44,388,016,832`, compute CP `cp=7025/2433/5164us`; 27 `metal cs` lines; `metal present frames=7259 backs=7258 recovered=0 timeouts=0 dead=0`; 7,259 exact flips, `back_cp=7257/2356/5164us`; `metal gpu r0=14533/14533 vmf0/0`; peak `max-dc=513` (51.3 C). Control had no `metal cs` line; `metal present frames=7404 backs=7403 recovered=0 timeouts=0 dead=0`; 7,404 exact flips, `back_cp=7402/2843/7407us`; `metal gpu r0=14822/14822 vmf0/0`; peak `max-dc=538` (53.8 C). The compute path thus saved about 0.49 ms per copyback job whole-boot (0.40-0.44 ms in the measured active windows). The bounded 1,280-frame frame audit had zero black returns/tiles/peak in both arms (`gpu204fix` `flip_frames=104 flip_tiles=277 same_surface=3 copybacks=1278`; control `flip_frames=137 flip_tiles=467 same_surface=8 copybacks=1278`); the requested bounded byte-equivalence with guard regions is covered on the host by the CPU differential-addressing model, not by a hardware byte-for-byte copy-back readback.

| Loops 8-21 | gpu204fixctl control | gpu204fix compute | Delta |
| --- | ---: | ---: | ---: |
| Swipe FPS (median of loops) | 40.635 | 41.564 | +0.929 FPS |
| Pooled swipe FPS | 40.804 | 40.374 | −0.429 FPS |
| Gesture-normalized FPS (control interval weights) | 40.804 | 40.452 | −0.352 FPS |
| One-refresh share | 58.730% | 60.772% | +2.042 pp |
| Compositor GPU job (median) | 11.044 ms | 11.064 ms | +0.020 ms |
| Motion WS job (median) | 14.739 ms | 14.582 ms | −0.157 ms |
| Motion kernel job (median) | 3.926 ms | 3.205 ms | −0.721 ms |
| CP per WS job (median) | 18.457 ms | 17.665 ms | −0.792 ms |
| Copy-back jobs (active) | 2,154 | 2,116 | −38 |
| Copy-back ms/job | 2.823 | 2.419 | −0.404 ms |
| Copy-back ms/interval | 6.408 | 5.427 | −0.980 ms |
| CP ms/interval | 20.322 | 19.147 | −1.175 ms |
| Input p95 (median) | 240.334 ms | 243.421 ms | +3.087 ms |
| First response (median) | 189.392 ms | 184.918 ms | −4.473 ms |
| Home first response (median) | 127.144 ms | 115.684 ms | −11.459 ms |
| Missed refreshes (all stages) | 422 | 437 | +15 |
| Missed req/queue/fence/armed | 18/0/402/2 | 79/0/353/5 | +61/0/−49/+3 |

| Loops 8-29 | gpu204fixctl control | gpu204fix compute | Delta |
| --- | ---: | ---: | ---: |
| Swipe FPS (median of loops) | 40.645 | 41.684 | +1.039 FPS |
| Pooled swipe FPS | 40.916 | 40.882 | −0.034 FPS |
| Gesture-normalized FPS (control interval weights) | 40.916 | 40.955 | +0.039 FPS |
| One-refresh share | 58.730% | 60.938% | +2.207 pp |
| Compositor GPU job (median) | 11.154 ms | 11.103 ms | −0.051 ms |
| Motion WS job (median) | 14.793 ms | 14.590 ms | −0.203 ms |
| Motion kernel job (median) | 3.890 ms | 3.215 ms | −0.675 ms |
| CP per WS job (median) | 18.536 ms | 17.665 ms | −0.871 ms |
| Copy-back jobs (active) | 3,370 | 3,350 | −20 |
| Copy-back ms/job | 2.831 | 2.387 | −0.444 ms |
| Copy-back ms/interval | 6.445 | 5.351 | −1.094 ms |
| CP ms/interval | 20.374 | 19.234 | −1.140 ms |
| Input p95 (median) | 238.923 ms | 243.421 ms | +4.498 ms |
| First response (median) | 191.313 ms | 186.412 ms | −4.900 ms |
| Home first response (median) | 126.439 ms | 116.702 ms | −9.737 ms |
| Missed refreshes (all stages) | 653 | 665 | +12 |
| Missed req/queue/fence/armed | 32/0/619/2 | 90/0/563/12 | +58/0/−56/+10 |

The final `pt` commit wall/pre-handoff was `c7334 6389/6321/68/16333` in the control and `c7242 5679/5612/67/17362` in the test (about 0.71 ms lower in the test, not attributed to a single change). The Widgets gesture had more measured intervals in the test (123 vs 158 primary, 186 vs 234 extended) and its pooled FPS rose (34.326 vs 37.619 primary; 34.444 vs 37.742 extended) while pooled Home FPS fell (43.907 vs 40.000; 43.717 vs 41.081), which is why the pooled and fixed-gesture-weight FPS disagree.

**Accounting correction (Astra audit).** The table's `Copy-back ms/interval` rows divide copyback work including settle and retirement windows by motion-only presentation gaps, so 0.980/1.094 ms are not motion-frame savings. Using active latches gives about 0.397/0.446 ms saved per latch, consistent with the 0.404/0.444 ms per-job result; the kernel `back_cp` accounting (`package/Gta4lGpuNative.cpp`) confirms the window mismatch. Holding actual control interval counts fixed gives fixed-control-interval-weight FPS deltas of −0.313/+0.088 (the table's gesture-normalized values weight gesture FPS by control refresh ticks); both leave the rejection unchanged. gpu204's 59/79 primary request misses were concentrated in loops 8–9 (including 233 and 183 ms gaps); excluding those loops symmetrically gives +0.980 pooled FPS over loops 10–21 and +0.857 over 10–29, still below 1.5 FPS. `why=3` is only the last fallback reason and does not prove all 233 fallbacks were geometry-related; hardware byte equivalence remains unproven.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu204fixctl/log.log" --test "745:$LOGS/gpu204fix/log.log" --base-window 8:29 --test-window 8:29
```

**Gate decision.** The compute copyback is functionally sound on this pair: 7,025 compute jobs completed, fallback counters stayed on geometry (`why=3`), no fault or recovery occurred, and bounded frame auditing stayed clean. It is rejected on the promotion gates. The workload-weighted GPU saving is only 0.404–0.444 ms per copy-back job (about 0.397/0.446 ms per active latch; the table's −0.980/−1.094 ms/interval rows are not motion-frame savings), far below the required ≥2 ms. The median-of-loop swipe rate gained +0.929/+1.039 FPS, below the required ≥1.5 FPS; pooled FPS was −0.429/−0.034 and fixed-gesture-weight FPS was −0.352/+0.039, so the gain does not survive gesture normalization or the extended window. Input p95 regressed by +3.1/+4.5 ms, while first response improved and the final commit wall was lower; missed refreshes rose slightly (+15/+12). Keep `gta4l-fb-cs=1` default off with no rendering-default change. 60 FPS remains unresolved even with copy-back at this cost. Next: qualify the A610 UBWC mixed-compute constraint on the host (the frontend pre-scan currently rejects UBWC layout resources in compute batches while shader-readable private render targets can be compute-sampled), then test the opt-in `gta4l-gpu-mhz=950 gta4l-nm-ubwc=1` stack on the best validated baseline.

**UBWC mixed-compute host qualification.** The A610 compute pre-scan now accepts `NM_LAYOUT_UBWC_4` resources only while `nm_a610_ubwc1_enabled()` is set (patch `62775a3b`), keeping the refusal when UBWC1 is off. A610 UBWC 1.0 private render targets exclude `ShaderWrite` (`nm_v2_a610_ubwc_private_rt`), so they cannot be storage images, while sampled bindless descriptors already carry `FLAG` and `TILE_ALL` (the Mesa-derived descriptor goldens in `test_a610_ubwc1_layout_and_descriptors`); compute sampling of a shader-readable private render target therefore no longer refuses an otherwise valid compute-containing batch. `pm4_a740_test` now asserts the `a610_cs_res` refusal (`ci=3`, layout op) with UBWC1 disabled and successful single-segment `NM_IB_SEG_CONTAINS_COMPUTE` emission with UBWC1 enabled (clang++ ASan/UBSan clean); the pinned NativeMetal patch applies cleanly to `7b8620c`. Hardware validation of this change is paired with the opt-in `gta4l-gpu-mhz=950 gta4l-nm-ubwc=1` stack below.

#### gpu205, opt-in 950 MHz + UBWC stack [S][H]

The gpu205 pair tested `gta4l-gpu-mhz=950 gta4l-nm-ubwc=1` on the gpu204 control command line, with `gta4l-nm-pt2=1` removed from both arms to fit the boot-line budget (test configured 721 B, worst-case panel/default 1,015 B, headroom 7 B; control 687/981 B, headroom 41 B). Kernel input `36d266ae`/patched `6ac4f14e`; NativeMetal patch `62775a3b` built in CI on macos-15-intel (the macos-26 matrix job was cancelled) and packaged as bundle CDHash `07e9e29d`, addon `968343dd`, trust `c6c2e459` after receipt check; the host qualification above covers the UBWC compute pre-scan change. Both images passed all 18 preflight gates; BOOT-only flash readback and protected/EFS/vroot checks matched (test BOOT `57731883`, payload `b271ce9e`, p69 `06faa7c2` -> `1b42f765`; control BOOT `fdcb0c6b`, payload `ac1b2f8e`, p69 `1b42f765` -> `4883c00d`).

Test `gpu205` left TWRP at 2 s, enumerated Apple USB at 188 s and returned at 1,019 s. Generation 443 slot 1 retained 4,094 blocks, 4,681,884 bytes with zero missing/torn (raw `78a5584088d3`, decoded `fadc21badb8b`; start seq 419, `start_marker=false`). HIMAX reached stage 11, `NativeHidInput` started at 86.75 s and `IOHIDEventDriver` at 162.12 s. All loops 8-29 ran at 950 MHz (`gfx3d` 949,994-950,006, `msel=950`, `mv=0`), peak `max-dc=523` (52.3 C), `caps=0 bad=0`, zero recovery/fault/VM fault/timeout, 7,383 exact flips (`back_cp 7381/2884/7073us`), UBWC active (`ubwc1 n33 96x175 f80`) with no A610 compute/UBWC refusal, `fa=0/0/0` in loops 6-29, bounded audit 1,280 frames with zero black returns (`flip_frames=119 flip_tiles=217 same_surface=5 copybacks=1278`), damage `checks=0 bad=0`. Final `pt` `c7384 5981/5905/75/16329`.

Control `gpu205ctl2` is the clean repeat of the same flashed control image; the first `gpu205ctl` boot (generation 444) is excluded because a single invalid-reading thermal cap (`gpu=invalid`, `gfx3d 465 MHz`, `caps=2 bad=2`) happened at 881 s after loop 29 and released one second later, outside all measured loops. `gpu205ctl2` left TWRP at 2 s, enumerated USB at 192 s and returned at 1,016 s. Generation 445 slot 1 retained 4,094 blocks, 4,673,486 bytes with zero missing/torn (raw `a1a96749f7c4`, decoded `1741baea0947`; start seq 369, `start_marker=false`). HIMAX st=11, `NativeHidInput` 86.69 s, `IOHIDEventDriver` 160.67 s; loops 8-29 at 745 MHz, peak `max-dc=554` (55.4 C), `caps=0 bad=0`, zero recovery/fault/VM fault/timeout, 7,468 exact flips (`back_cp 7466/2904/7063us`), no `ubwc1` line, `fa=0/0/0` loops 6-29, bounded audit 1,280 frames with zero black returns (`flip_frames=102 flip_tiles=292 same_surface=0 copybacks=1278`), damage `checks=0 bad=0`. Final `pt` `c7399 5997/5928/69/16392`.

| Loops 8-21 | gpu205ctl2 745 control | gpu205 950+UBWC | Delta |
| --- | ---: | ---: | ---: |
| Swipe FPS (median of loops) | 41.739 | 41.712 | −0.027 FPS |
| Pooled swipe FPS | 41.538 | 41.877 | +0.339 FPS |
| Gesture-normalized FPS (control interval weights) | 41.538 | 41.953 | +0.415 FPS |
| One-refresh share (median) | 60.977% | 61.017% | +0.040 pp |
| Flip gap >34 ms (median) | 5.982% | 4.478% | −1.505 pp |
| Compositor GPU job (median) | 10.892 ms | 9.504 ms | −1.388 ms |
| Motion WS job (median) | 14.144 ms | 12.784 ms | −1.361 ms |
| Motion kernel job (median) | 3.954 ms | 4.030 ms | +0.076 ms |
| CP per WS job (median) | 17.891 ms | 16.645 ms | −1.247 ms |
| CP ms/interval (pooled) | 19.673 | 18.187 | −1.486 ms |
| WS ms/interval (pooled) | 15.601 | 13.956 | −1.645 ms |
| Widgets WS ms/job | 20.400 | 16.903 | −3.497 ms |
| Widgets FPS (pooled; intervals 94 vs 152) | 35.031 | 39.825 | +4.794 FPS |
| Input p95 (median) | 241.349 ms | 239.599 ms | −1.750 ms |
| First response (median) | 197.667 ms | 190.257 ms | −7.410 ms |
| Home first response (median) | 127.261 ms | 122.941 ms | −4.320 ms |
| Missed refreshes (all stages) | 392 | 399 | +7 |
| Missed req/queue/fence/armed | 23/0/367/2 | 31/1/366/1 | +8/+1/−1/−1 |

| Loops 8-29 | gpu205ctl2 745 control | gpu205 950+UBWC | Delta |
| --- | ---: | ---: | ---: |
| Swipe FPS (median of loops) | 41.665 | 41.870 | +0.205 FPS |
| Pooled swipe FPS | 41.497 | 41.852 | +0.355 FPS |
| Gesture-normalized FPS (control interval weights) | 41.497 | 41.919 | +0.422 FPS |
| One-refresh share (median) | 60.938% | 61.484% | +0.546 pp |
| Flip gap >34 ms (median) | 6.155% | 5.017% | −1.139 pp |
| Compositor GPU job (median) | 10.892 ms | 9.498 ms | −1.393 ms |
| Motion WS job (median) | 14.286 ms | 12.760 ms | −1.526 ms |
| Motion kernel job (median) | 3.938 ms | 4.023 ms | +0.085 ms |
| CP per WS job (median) | 18.027 ms | 16.627 ms | −1.401 ms |
| CP ms/interval (pooled) | 19.728 | 18.157 | −1.571 ms |
| WS ms/interval (pooled) | 15.653 | 13.942 | −1.711 ms |
| Widgets WS ms/job | 20.346 | 16.862 | −3.484 ms |
| Widgets FPS (pooled; intervals 154 vs 228) | 35.676 | 39.538 | +3.862 FPS |
| Input p95 (median) | 240.922 ms | 239.599 ms | −1.323 ms |
| First response (median) | 199.560 ms | 189.961 ms | −9.599 ms |
| Home first response (median) | 131.405 ms | 118.919 ms | −12.486 ms |
| Missed refreshes (all stages) | 618 | 627 | +9 |
| Missed req/queue/fence/armed | 39/0/576/3 | 51/1/571/4 | +12/+1/−5/+1 |

The final commit-wall/pre-handoff was `c7399 5997/5928/69/16392` in the control and `c7384 5981/5905/75/16329` in the test, a small change within boot noise. The Widgets gesture had many more measured intervals in the test (94 vs 152 primary, 154 vs 228 extended), and its within-gesture improvement is genuine (pooled Widgets FPS +4.794/+3.862, WS/job −3.497/−3.484 ms), but the extra representation slightly depresses the pooled gain; fixed-control-weight normalization gives only +0.415/+0.422 FPS (holding actual control interval counts fixed gives +0.409/+0.390). Fence misses per interval improved from 0.416 to 0.397 despite the higher raw missed-refresh totals (+7/+9), and the excluded first control boot had two invalid-reading thermal caps (about 275 s and 881 s), both outside measured loops.

Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu205ctl2/log.log" --test "950:$LOGS/gpu205/log.log" --base-window 8:29 --test-window 8:29
```

**Gate decision.** Both boots are clean and the stack works on hardware: 950 MHz held all loops with no thermal cap/fault/recovery/timeout, UBWC was active (`ubwc1 n33 96x175 f80`), the compute/UBWC host fix caused no refusals, and the bounded frame audit stayed clean. The stack produces real GPU-work savings: compositor GPU job −1.39 ms, motion WS job −1.36/−1.53 ms, pooled WS ms/interval −1.65/−1.71 ms, CP/interval −1.49/−1.57 ms and Widgets WS/job −3.5 ms; one-refresh slightly improved and input p95/first-response improved. However the aggregate saving stays below the ≥2 ms promotion threshold, and the FPS gain is only +0.339/+0.355 pooled and +0.415/+0.422 gesture-normalized (median-of-loop rates −0.027/+0.205), far below the ≥1.5 FPS gate. Reject promotion: keep 745 MHz default and UBWC opt-in/default off, with no rendering-default change. The remaining ~18 FPS to 60 is not reachable through clock/UBWC toggles alone; further work needs a structural reduction in compositor GPU work/scheduling rather than another micro-optimization.

#### gpu206 host-only feasibility: constant-background + premultiplied-blend fusion [S]

No gpu206 implementation, image build, flash or hardware boot was made. The feasibility check used the existing `gpu187` detail captures, the `gpu196`/`gpu199`/`gpu201` schema 4–6 logs, and the NativeMetal planner/emitter sources. The A610 scope was exact fusion of an opaque constant-color draw with its immediately following premultiplied-alpha blend (`ONE`, `ONE_MINUS_SRC_ALPHA`, `ADD`), preserving sampling, coverage and BGRA8 UNORM blend rounding, and retaining the original commands on every refusal or compiler failure.

**Captured pair exists but is rare.** Of the 11 `gpu187` detail captures, only `g2`/`g6`/`g9` (3/11) show the adjacent pair in a 28-draw 1200×2000 SYSMEM pass: draw 0 is opaque (`pb0 e0 1/0/0 ...`), draw 1 is premultiplied blend (`pb1 e1 1/5/0 1/5/0 ...`), and both use the same indexed vertex positions and triangle indices. The decoded position rectangles are x 32–1184, y 64–1984 (`g2`) or y 32–1984 (`g6`/`g9`), i.e. 92.2–93.7% of the panel rather than proven full-pixel coverage; the full-panel scissor is set on both draws. All four indexed vertices of draw 0 carry the same half-float color `(0.2157, 0.2705, 0.3333, 1.0)`, quantizing to BGRA8 `(55, 69, 85, 255)`. Captured draw times are 2,207–3,017 µs for draw 0 and 6,032–7,111 µs for draw 1. Three captures (`g3`/`g7`/`g10`) have a 6,616–8,689 µs blend draw 0 with no opaque draw in that pass before it; `g1`/`g5` have one large opaque draw followed by small/framebuffer-fetch draws; `g4`/`g8`/`g11` are cheap-draw passes. The draw profiler serializes captures, so these times are not a timing control.

**Frequency and upper bound.** The three clean `gpu201` boots combine 3,554 sampled frames and 444 pass details:

| Pattern (frame class) | Frames (share) | Details | Draw 0 mean | Draw 1 mean |
| --- | ---: | ---: | ---: | ---: |
| p0: no full-pair pass or single full blend | 739 (20.8%) | 98 | 2.305 ms | 0.067 ms |
| p1: full-panel pair pass | 2,230 (62.7%) | 292 | 2.286 ms | 0.260 ms |
| p2: single full-panel blend | 48 (1.4%) | 7 | 0.019 ms | 0.012 ms |
| p3: mid chain | 537 (15.1%) | 47 | 4.390 ms | 0.141 ms |

The frame-weighted first-two-draw times are 2.577/0.198 ms (2.775 ms/frame combined). That is a loose upper bound, not achievable fusion saving: it assumes every frame's entire draw 0 and draw 1 plus pass setup were erased, and fusion cannot remove pass setup, the second shader's sampling or arbitrary draws.

The schema 5 `gpu199` run (997 frames, 126 details) recorded the states needed for eligibility. A premultiplied-alpha blend as the immediate second draw existed in 3/22 p0 details (13.6%), 44/79 p1 details (55.7%), 0/2 p2 details and 0/23 p3 details; p3's five blend-enabled samples were draw 0, not draw 1. Even assuming every premultiplied-draw-1 sample also had a proven constant-color background, identical geometry, exact blend rounding and zero shader cost, and erasing the complete draw 0 plus draw 1 time, the workload-weighted saving is **0.976 ms/frame** from `gpu199` timings and **0.957 ms/frame** when applying the `gpu199` blend fractions to the `gpu201` timings. Those are optimistic estimates, not mathematical upper bounds: they multiply the premultiplied fraction by the unconditional mean draw time, assuming no correlation between eligibility and cost. Crediting all first-two-draw time in every `gpu199` loop/pattern that contains at least one eligible blend gives a more conservative **1.658 ms per sampled frame**, still below the 2 ms gate before any real eligibility or shader cost.

Geometry matching cuts it further, although aggregate bounding boxes do not prove individual matches. In `gpu199` p1 details, geometry-proven draw 1 bounding boxes total 8,464 kpx across 39 samples against 89,261 kpx for draw 0 across 78 samples; because the counts differ, the 9.5% ratio is only a rough indication, and loop 28's equal aggregate sums (6,401/6,401 kpx across five details) do not prove five individual geometry matches. In the three clean `gpu201` boots, only loops 56 and 59 (10 of 292 p1 details) have mean draw 1 above 1 ms (2.98 and 1.96 ms); all other p1 detail loops average 0.10–0.25 ms. An estimated practical saving of roughly 0.1–0.3 ms/frame is plausible but unverified; p0 has no full-pair pass, p2 is negligible, and p3's immediate second draw was never premultiplied blend in the schema 5 detail samples.

**Implementation check.** `metal-plan` carries pipeline state flags (blend, framebuffer fetch, discard-related flags) and command records, but no fragment-shader semantic model or vertex-color constancy proof. Producing the fused variant would require an A610 IR3 fragment-shader variant (or equivalent shader transform) that proves the first shader writes the constant color, reproduces hardware premultiplied BGRA8 blend rounding exactly, preserves texture sampling, separates the shader cache entry, and restores/falls back on PM4 state and refusal. Neither the optimistic 0.976/0.957 ms estimate nor the conservative 1.658 ms loop/pattern credit clears the 2 ms gate, so this work is not justified.

**Decision.** Stop gpu206 at feasibility: do not add `gta4l-nm-pair=1`, build a bundle/image, or run another device pair. Keep 745 MHz default, UBWC opt-in/default off, `gta4l-fb-cs` default off, overlap off, occlusion on, native 1200×2000 and mandatory damage-limited copyback. The analysis script and output are outside the tree (`analyze_gpu206_feasibility.py` SHA-256 `921ce507e1740746…`, output `gpu206-feasibility.txt` SHA-256 `72f9c8e8cc9a49ff…`).

#### GPU optimization round close-out [S]

Astra's post-gpu206 review found no remaining host-feasible change with credible evidence for both ≥2 ms workload-weighted GPU savings and ≥1.5 FPS while preserving native 1200×2000 resolution and image quality. Stop scheduling device experiments for this round. Retain 745 MHz default, mandatory damage-limited copyback, occlusion on, the gpu183 GENI SPI fix and the existing CPU optimizations; keep DDR scaling, compute copyback, overlap and UBWC disabled by default, with 950 MHz and UBWC preserved as experimental opt-ins.

**Validated performance and target.** Validate approximately **41.5–42 FPS** motion performance at native 1200×2000; 42.247 (gpu198) is the highest observed clean median-of-loop result. `gpu205ctl2` (loops 8–21) measures pooled FPS 41.538, pooled deadline sensitivities of 43.130 FPS if every fence deadline recovered within 2 ms and 47.848 within 5 ms; reaching 45 FPS requires eliminating 98 of 392 missed refreshes and reaching 60 requires all 392. These are sensitivities, not predicted gains. Keep **45 FPS as a stretch milestone**; sustained native 60 FPS is unrealistic for the current compositor workload and rendering architecture on A610. Widgets alone takes about 24.65 ms of GPU work per compositor submission at the default operating point (about 21.45 ms even with 950 MHz + UBWC).

Astra's candidate close-out:

| Candidate | Evidence | Decision |
| --- | --- | --- |
| 483×803 intermediate chain | 1,062 of 7,094 motion latches are p3; eliminating the captured 5.13–8.50 ms intermediate work on every p3 latch saves about 0.77–1.27 ms per latch, but reaching the target needs about 13.36 ms per p3 latch (12.57 ms per affected latch normalized to measured motion intervals), exceeding both intermediate passes; recovering all 637 p3 fence misses gives only 43.58 pooled FPS. | Stop |
| p1 full-panel pair | 4,453 latches and 2,043 of 2,800 fence misses are p1; a p1-wide optimization would need about 3 ms saved per affected latch, and no such avoidable work is identified. | Future architectural target only |
| External-target reuse | gpu192 recorded 24,870 planner pre-check rejections, zero checks and zero hits; external classification is broad but reusable contents remain unproven. | Preserve ownership safeguards |
| Full-panel sampling | High cost exists, but texture/sampler attribution is insufficient to identify a safe replacement. | No implementation |
| Expanded occlusion | 444 valid gpu201 details yielded zero strict and optimistic scissor-saving candidates; blended destination dependence prevents straightforward elimination. | Stop |
| CPU submission/overlap | gpu203 produced only +0.269 FPS extended; expanding eligibility adds lifetime, aliasing and ordering risk. | Defer |

Reopen hardware work only when a concrete architectural change has a documented eligible population and credible savings sufficient to clear both gates. The strongest future candidate would address a recurring multi-millisecond **p1** compositor operation across gestures.

**Host replay tooling.** `scripts/gta4l_gpu_pacing.py` now reports pooled FPS, fixed-weight FPS (control gesture refresh-slot weights), pooled deadline sensitivities (`if <= 2ms`/`<= 5ms`) and consistently windowed pooled GPU work (`WS`/`K`/`CP` ms per interval and per job, using exact gesture totals when present); `scripts/test-gta4l-gpu-pacing.py` has 12 passing tests. On the gpu205 pair (loops 8–21) it reproduces pooled FPS 41.538/41.877 (+0.339), fixed-weight FPS 41.538/41.953 (+0.415), pooled `<=2ms` 43.130/43.697, `<=5ms` 47.848/47.938, pooled WS/interval 15.601/13.956 (−1.645) and CP/interval 19.673/18.187 (−1.486):

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu205ctl2/log.log" --test "950:$LOGS/gpu205/log.log" --base-window 8:21 --test-window 8:21
```

This close-out changed only host replay tooling and records; no image was built, flashed or booted, and the device remains in TWRP.

#### gpu207, opt-in 70% VIG0 QSEED3 zoom feasibility [S][H]

Host commit `6f94fba` adds the default-off `gta4l-zoom=70` canvas: the legacy display publishes 840×1400 (BGRA8, 128-byte-aligned default stride 3456) while the GOP stays 1200×2000; UIKit/QuartzCore render, damage and copy-back in canvas coordinates, and the single VIG0 pipe (`0x05e05000`, QSEED3 scaler at +0xa00, version 3.0) bilinearly upscales to the panel. The host test checks `gta4l_zoom_canvas`/stride/scale refusal, golden QSEED registers (`op_mode 0xa0014401`, phase steps `0x166666`/`0x166666`, QSEED4 preload `0x02040204`, pixel-extension overrides) and byte-exact restore of all 26 saved registers; trimmed script-extraction copy tests cover canvas bounds, clipped/empty damage, padded stride and guard bytes. Only `gta4l-zoom=0|100` (native) and 70 on a 1200×2000 panel are admitted; unsupported values log and keep native. `scripts/test-gta4l-gpu.py --require` passes 12 tests, and `scripts/test-gta4l-boot-args.py --require` pins the opt-in marker absent from defaults. Kernel input `b4501882` rebuilt and patched to `2c6cd8d6`; existing NativeMetal bundle CDHash `07e9e29d`, addon `968343dd` and trust `c6c2e459` were reused unchanged.

Both `gpu207` and `gpu207ctl` preflights passed all 18 gates (HEAD `6f94fba`); BOOT-only flash readback, tail, protected partitions, EFS, sec_efs, RECOVERY, manifest and both vroots matched (test BOOT `16f468b0`, payload `e813e4ee`, args 701/995/27 B; control BOOT `6b68871e`, payload `b2ffbbd8`, args 687/981/41 B; p69 `06faa7c2`→`1500ed63` test, `1500ed63`→`7dd9874c` control). Test left TWRP at 2 s, enumerated Apple USB at 193 s and returned at 1,016 s; control 3/188/1,017 s. Log generations 446 slot 0 (4,094 blocks, 4,722,439 B) and 447 slot 1 (4,094 blocks, 4,712,037 B) had zero missing/torn blocks.

Both arms had zero recovery/fault/VM-fault/timeout/flip-off/fallback/thermal-cap records, all 30 loops ran at 745 MHz (loops ≥8), peak `max-dc` 492/529 (49.2/52.9 C), HIMAX stage 11 (`NativeHidInput` 86.69/86.70 s, `IOHIDEventDriver` 160.07/169.05 s), bounded 1,280-frame audit with zero black returns and damage `checks=0 bad=0` (the diagnostic damage check was not enabled). Test published the 840×1400 client canvas and logged `present flip on ... zoom=1`, `present zoom 840x1400->1200x2000 op=a0014401 step=00166666/00166666 preload=02040204 src=05780348 dst=07d004b0 alpha=1`; control logged `zoom=0`. Test had 8,285 async flips; control 7,327. Screenshots tags 100/110/170/172/174/176 were clean nonblack canvas content; physical QSEED panel appearance remains unverified from logs.

**Copy-back coverage caveat.** The zoom arm executed only 2,315 copy-backs over 8,285 flips (27.9%): UIKit rotates 840×1400 surfaces with 3456- and 3584-byte rows, and `copyBackWanted` required equal strides. Four initial `copy-back skipped 840x1400 stride 3456/3584` records appeared before `copy-back on, 840x1400 stride 3584 (gpu)`; the damage ledger accumulated mostly full copies (`full=5,890, cut=2,301` at 8,192 swaps), while control ran 7,325 copy-backs over 7,327 flips with `cut=7,164, full=3`. This confound made gpu207 a feasibility probe rather than the final pair.

| Loops 8–21 | gpu207ctl 745 control | gpu207 zoom70 | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.045 | 52.494 | +11.449 |
| Fixed-weight / gesture-normalized FPS | 41.045 | 52.485 / 52.485 | +11.440 |
| GPU job (median) | 10.944 ms | 6.990 ms | −3.954 ms |
| Pooled WS / CP per job | 14.607 / 18.372 ms | 8.348 / 8.918 ms | −6.259 / −9.453 ms |
| Pooled WS / CP per interval | 16.039 / 20.173 ms | 8.926 / 9.537 ms | −7.113 / −10.637 ms |
| One-refresh share (median) | 59.839% | 87.134% | +27.295 pp |
| Input p95 (median) | 234.755 ms | 239.151 ms | +4.396 ms |
| First / Home first (median) | 198.413 / 129.657 ms | 191.729 / 118.862 ms | −6.685 / −10.796 ms |

| Loops 8–29 | gpu207ctl 745 control | gpu207 zoom70 | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.263 | 52.449 | +11.186 |
| Fixed-weight / gesture-normalized FPS | 41.263 | 52.426 / 52.426 | +11.163 |
| GPU job (median) | 10.951 ms | 6.996 ms | −3.955 ms |
| Pooled WS / CP per job | 14.572 / 18.317 ms | 8.365 / 8.937 ms | −6.207 / −9.379 ms |
| Pooled WS / CP per interval | 15.962 / 20.064 ms | 8.955 / 9.568 ms | −7.007 / −10.496 ms |
| One-refresh share (median) | 60.000% | 87.134% | +27.134 pp |
| Input p95 (median) | 238.096 ms | 240.514 ms | +2.418 ms |
| First / Home first (median) | 195.160 / 127.468 ms | 194.532 / 117.257 ms | −0.627 / −10.211 ms |

**Astra audit and interim decision.** GPT Astra 6.3 High replayed both logs and verified 18/18 gates, stable clocks/thermals, exact fences and zero black-frame returns, but required holding promotion for a mixed-stride re-pair: copy-back covered only 27.9% of zoom flips, `checks=0` means damage correctness was not exercised, and input p95 worsened in 16/22 loops despite input p50 dropping about 9 ms. It also found the pacing Home-dismissal proxy hardcoded at 1,200 kilopixels (above the entire 1176-kpx zoom canvas); commit `cfedfa3` scales the threshold with `--base-canvas`/`--test-canvas` (`840x1400` → 588 kpx) and recovers all Home observations (`home large` 131.082→118.862 ms in 8–21 and 129.657→117.257 ms in 8–29). Treat gpu207 as hardware feasibility evidence only; do not promote from it.

#### gpu208, mixed-stride copy-back and corrected 70% zoom pair [S][H]

Commit `8c44f79` removes the equal-stride copy-back restriction: it passes the previous surface's stride through `gta4l_gpu_flip_async`, validates and maps destination surfaces with their own length, uses separate `src_pitch`/`dst_pitch` in the A2D and compute copy jobs, and honors destination stride in CPU copy-back, cache flush, damage-check comparison and fast NcBack paths. Host mixed-stride damage-rectangle and NcBack tests cover 3456-source/3584-destination bytes and untouched padding/guard regions; 13 GPU host tests pass (including pacing). Kernel input `6071b9bc` rebuilt and patched to `1ce6bd70`; the same bundle/addon/trust were reused. Both `gpu208` and `gpu208ctl` preflights passed 18/18 (HEAD `cfedfa3`); BOOT-only flash/readback and protected/EFS/vroot checks matched (test BOOT `e2d242a5`, payload `1fcf590c`, args 701/995/27 B; control BOOT `af0922d8`, payload `a86b64dd`, args 687/981/41 B; p69 `7dd9874c`→`1f6706fd` test, `1f6706fd`→`621f07b0` control). Test boot left TWRP at 2 s, Apple USB at 192 s and returned at 1,016 s; control 2/192/1,016 s. Log generations 448 slot 0 (4,094 blocks, 4,658,309 B) and 449 slot 1 (4,094 blocks, 4,707,729 B) had zero missing/torn.

Both arms had zero recovery/fault/VM-fault/timeout/flip-off/fallback/thermal-cap records, all 30 loops at 745 MHz (loops ≥8), peak `max-dc` 520/554 (52.0/55.4 C), HIMAX stage 11, `NativeHidInput` 86.70/86.71 s and `IOHIDEventDriver` 160.37/159.61 s, bounded 1,280-frame audit zero black returns, and `fa=0/0/0` on post-loop lines. Test published 840×1400 and logged the same `present zoom ... op=a0014401`; control stayed native. Test ran 7,944 async flips / 7,943 backs (`back_cp=7942/1424/3254us`), logged `copy-back on, 840x1400 stride 3456/3584 (gpu)` and zero skips, and damage sums ended `cut=7,932, full=3, gap=1, copied_pct=50` (zero_skip=0). Control ran 7,372 flips / 7,371 backs (`back_cp=7370/2917/6989us`), copy-back stride 4864/4864, and damage `cut=7,164, full=3, gap=1, copied_pct=54`. Test final FA sum was `flip_frames=60 flip_tiles=202 same_surface=1 copybacks=1278`; control `99/236/2/1278`. Six screenshot tags (100/110/170/172/174/176) were nonblack; tag 170 PSNR vs control 19.7 dB with matching scene/orientation (zoom content differs by the intended 70% canvas). One 287 ms gap in test loop 8 produced the 17 `miss unknown` ticks; no hardware fault accompanied it.

| Loops 8–21 | gpu208ctl 745 control | gpu208 zoom70 | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.359 | 49.985 | +8.626 |
| Fixed-weight / gesture-normalized FPS | 41.359 | 50.149 / 50.149 | +8.790 |
| GPU job (median) | 11.115 ms | 7.165 ms | −3.950 ms |
| Pooled WS / CP per job | 14.559 / 18.350 ms | 8.702 / 10.526 ms | −5.858 / −7.824 ms |
| Pooled WS / CP per interval | 15.881 / 20.016 ms | 9.304 / 11.254 ms | −6.578 / −8.762 ms |
| Copy-back jobs/interval / ms/interval | 2.237 / 6.503 ms | 2.120 / 3.027 ms | −0.117 / −3.476 ms |
| One-refresh share (median) | 59.384% | 83.022% | +23.638 pp |
| Input p95 (median) | 240.959 ms | 237.725 ms | −3.234 ms |
| First / Home first (median) | 190.630 / 125.663 ms | 188.893 / 122.575 ms | −1.737 / −3.088 ms |

| Loops 8–29 | gpu208ctl 745 control | gpu208 zoom70 | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.489 | 50.263 | +8.774 |
| Fixed-weight / gesture-normalized FPS | 41.489 | 50.339 / 50.339 | +8.849 |
| GPU job (median) | 11.107 ms | 7.165 ms | −3.942 ms |
| Pooled WS / CP per job | 14.531 / 18.293 ms | 8.706 / 10.518 ms | −5.825 / −7.775 ms |
| Pooled WS / CP per interval | 15.862 / 19.969 ms | 9.328 / 11.269 ms | −6.534 / −8.700 ms |
| Copy-back jobs/interval / ms/interval | 2.231 / 6.458 ms | 2.120 / 3.019 ms | −0.111 / −3.439 ms |
| One-refresh share (median) | 59.701% | 83.025% | +23.323 pp |
| Input p95 (median) | 241.471 ms | 237.762 ms | −3.708 ms |
| First / Home first (median) | 188.424 / 125.046 ms | 190.577 / 123.423 ms | +2.153 / −1.623 ms |

**Gate decision.** The corrected mixed-stride pair passes the measured zoom-mode gates: both preflights 18/18, BOOT-only readback/protected checks unchanged, zero recovery/fault/timeout/fallback/thermal cap, all measured loops at 745 MHz, zero black frame-audit returns, copy-back on every flipped surface in canvas coordinates with damage cuts restored, QSEED register programming accepted with no fallback, pooled and fixed-weight FPS +8.6–8.8, pooled CP saving −7.8 ms/job and −8.7 ms/interval, input p95 improved (−3.2/−3.7 ms), Home/first response improved or flat, and all gestures improved. `gta4l-zoom=70` is accepted as a **provisional opt-in zoom preset**; native 1200×2000 remains the default, with 745 MHz, mandatory damage-limited copy-back, occlusion on and all prior opt-ins unchanged.

**Remaining validation and path to 60 FPS.** `gta4l-fb-damage-check=1` was not enabled in either gpu208 arm (`checks=0 bad=0` means the damage checker did not run; host guard tests and the bounded frame audit cover the bytes only indirectly). Physical panel QSEED appearance and hardware blank/sleep-wake return-to-GOP restoration still need visual/owner confirmation. Astra's post-pair audit notes 60 FPS is not reachable by scale alone: 52.45 FPS (gpu207) implies even ideal inverse-pixel scaling over a ~67% canvas reaches only ~56–58 FPS, and even eliminating all pre-arm misses in gpu207 gives 58.8 FPS. Next independent experiment: **804×1340 (67%)**, exact 3:5, width divisible by 4 for `gta4l-fb-wide=2`, default stride 3328, equal QSEED phase step `0x1570a3`, expected +0–2 FPS over the corrected 70% baseline; for a decisive headroom test use **720×1200 (60%)** instead of 64% (exact 3:5, width divisible by 16, raw stride 2880 → 2944/3072 depending on alignment handled by mixed-stride copy-back, equal QSEED phase step `0x133333`, 26.5% fewer pixels than 70%). **100% (native 1200×2000) is the quality preset/default**; 70% is only the provisional opt-in zoom preset. Pair 804×1340/720×1200 against native or 70% at 745 MHz with the same gates. For 60 FPS, instrument request→submission→GPU completion→IRQ→arm→latch against per-vsync deadlines and target Home/Search/Widgets (226/261 native misses in gpu207), then revisit 950 MHz/UBWC only after that profile. Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu208ctl/log.log" --test "745:$LOGS/gpu208/log.log" --base-window 8:21 --test-window 8:21 --base-canvas 1200x2000 --test-canvas 840x1400
```
#### gpu210, 60% Performance tier and Balanced 804×1340 canvas support [S][H]

Commits `29f8ff0` and `77c49a9` add the 60% canvas (`gta4l-zoom=60`, 720×1200, exact 3:5, width divisible by 16, 128-byte default stride 2944, QSEED3 phase step `0x133333`) and the Balanced Display Zoom path. The 22H390 payload now overrides ADT `artwork-device-subtype` to 569 and patches the `libMobileGestalt` table pair at file offsets `dyld_shared_cache_arm64.09:0x21828a0/0x21828b0` to Standard 1200×2000 and Zoomed 804×1340; the userland `IOMobileFramebuffer` setter at `dyld_shared_cache_arm64.17:0x1439138` derives height from width (`w8 = w9*5/3`, cave at `0x14347e0`/`0x14347f0`). Selector 53 reaches the overridden slot 187, records the pending canvas, and a work-loop action/vsync retry applies it through slot 344: new dimensions are normalized to a supported 3:5 canvas, VIG0/GOP is restored, cached sources/damage/default surface are reset, and the flip pipeline re-saves QSEED state for the new scale. The payload ADT was verified to contain `artwork-device-subtype=569` and all five new fixup strings; the larger prelinked display code moved the 22H390 panic cave to `0xfffffff0074d904c` (0xfb5-byte run, measured in the built kernel). Host `test-gta4l-gpu.py --require` passes 13 tests, including 60% QSEED golden registers/stride and runtime canvas/slot 187 assertions; `test-gta4l-boot-args.py --require` passes. `gpu211bal` replay passed 18/18 preflight gates (HEAD `77c49a9`, kernel input `e3bf4f29` → patched `4d1d97ad`, BOOT `e5d2c4d5`, payload `edd819dd`, configured 646 B/effective 940 B with 82 B headroom; flash readback p69 `0a7ba872`→`e5d2c4d5`, full `d5c9dc80`→`e0712e69`, protected/EFS/vroots unchanged). It was flashed BOOT-only and is not yet booted; the owner's Display Zoom → Zoomed test, runtime selector 53/QSEED switch, Balanced performance and physical panel verification remain open.

For the 60% pair, kernel input `41dd50fb` was rebuilt and patched to `23bf0e1b`; existing NativeMetal bundle `07e9e29d`, addon `968343dd` and trust `c6c2e459` were reused. Both `gpu210` and `gpu210ctl` preflights passed 18/18 gates (HEAD `9b3b2a3`, source changes landed in `29f8ff0`); BOOT-only readback and protected/EFS/vroot checks matched (test BOOT `a4f7b3ce`, payload `d866987b`, args 701/995/27 B; control BOOT `0a7ba872`, payload `af58af6c`, args 687/981/41 B; p69 image `af0922d8`→`a4f7b3ce` test and `a4f7b3ce`→`0a7ba872` control, full `621f07b0`→`25659306`→`d5c9dc80`). Test left TWRP at 2.3 s, Apple USB at 192.5 s and returned at 1,017.4 s; control 2.8/193.1/1,017.7 s. Log generations 450 slot 0 (4,094 blocks, 4,712,647 B) and 451 slot 1 (4,094 blocks, 4,668,583 B) had zero missing/torn blocks.

Both arms had zero hardware recovery-gate violations, all active loops ≥8 at 745 MHz (`msel=745`, `mv=0`), peak `max-dc` 504/551 (50.4/55.1 °C), HIMAX stage 11, `NativeHidInput` 86.66/86.69 s and `IOHIDEventDriver` 161.84/159.42 s, bounded 1,280-frame audit zero black returns, `fa=0/0/0` on post-loop lines, and 30 touch loops. Test published 720×1200 (`MobileGestaltHe sel=8 out=720,1200`), logged `present zoom 720x1200->1200x2000 op=a0014401 step=00133333/00133333 preload=02040204 src=04b002d0 dst=07d004b0 alpha=1`, `copy-back on, 720x1200 stride 2944/3072 (gpu)` with zero skipped copies, 8,652 flips / 8,651 backs (`back_cp 8650/1039/2287 us`) and damage `swaps=8448 cut=8444 full=3 none=0 gap=1 zero_skip=0 copied_pct=61 checks=0 bad=0`. Control stayed native 1200×2000, logged `zoom=0`, `back_cp 7294/2833/7023 us`, 7,296 flips / 7,295 backs and damage `swaps=7168 cut=7164 full=3 none=0 gap=1 zero_skip=0 copied_pct=44 checks=0 bad=0`. Six screenshot tags (100/110/170/172/174/176) were clean nonblack; tag 170 PSNR vs control 17.0 dB with the intended canvas scale difference. The damage checker remained disabled (`checks=0 bad=0`).

| Loops 8–21 | gpu210ctl 745 native | gpu210 60% | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.038 | 53.978 | +12.939 |
| Fixed-weight / gesture-normalized FPS | 41.038 | 54.061 / 54.061 | +13.022 |
| GPU job (median) | 11.282 ms | 5.910 ms | −5.372 ms |
| Pooled WS / CP per job | 14.322 / 18.006 ms | 6.798 / 8.059 ms | −7.524 / −9.948 ms |
| Pooled WS / CP per interval | 15.599 / 19.611 ms | 7.311 / 8.667 ms | −8.287 / −10.944 ms |
| Copy-back jobs/interval / ms/interval | 2.216 / 6.413 ms | 2.103 / 2.264 ms | −0.113 / −4.149 ms |
| One-refresh share (median) | 60.159% | 88.826% | +28.668 pp |
| Input p95 (median) | 240.422 ms | 239.696 ms | −0.726 ms |
| First / Home first (median) | 193.236 / 118.565 ms | 180.683 / 128.147 ms | −12.552 / +9.582 ms |

| Loops 8–29 | gpu210ctl 745 native | gpu210 60% | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.091 | 54.000 | +12.909 |
| Fixed-weight / gesture-normalized FPS | 41.091 | 54.094 / 54.094 | +13.003 |
| GPU job (median) | 11.282 ms | 5.954 ms | −5.328 ms |
| Pooled WS / CP per job | 14.371 / 18.063 ms | 6.791 / 8.054 ms | −7.580 / −10.009 ms |
| Pooled WS / CP per interval | 15.657 / 19.680 ms | 7.301 / 8.659 ms | −8.356 / −11.020 ms |
| Copy-back jobs/interval / ms/interval | 2.246 / 6.428 ms | 2.108 / 2.284 ms | −0.138 / −4.144 ms |
| One-refresh share (median) | 60.462% | 88.826% | +28.365 pp |
| Input p95 (median) | 240.422 ms | 239.696 ms | −0.726 ms |
| First / Home first (median) | 194.767 / 118.565 ms | 180.832 / 128.147 ms | −13.934 / +9.582 ms |

All four gestures improved (loops 8–21: Widgets 36.837→51.864, Back 43.913→59.419, Search 38.895→49.638, Home 42.303→53.429 FPS; loops 8–29 Home 42.486→53.528, Search 38.895→49.735, Back 44.049→59.444, Widgets 36.514→51.707). Pooled deadline sensitivities were 42.979/47.344 native versus 55.789/58.372 at 60% (loops 8–21) and 43.153/47.195 versus 55.916/58.238 (loops 8–29). **Gate decision:** the pair clears the measured gates (≥2 ms workload-weighted saving, ≥1.5 FPS pooled and gesture-normalized in both windows, input p95 improved, no recovery/fault/timeout/fallback/thermal cap) and is recorded as the **Performance 60%** boot-arg tier with the Home first-response median caveat (+9.6 ms while Home FPS +11.1–11.0); physical panel QSEED appearance, hardware blank/sleep-wake GOP restore, runtime `gta4l-fb-damage-check=1` and Balanced Zoomed validation remain open. 60 FPS is still open at 54 FPS; the next work is deadline/scheduling profiling of request→submission→GPU completion→IRQ→arm→latch around Home/Search/Widgets. Replay:

```sh
python3 scripts/gta4l_gpu_pacing.py --base "745:$LOGS/gpu210ctl/log.log" --test "745:$LOGS/gpu210/log.log" --base-window 8:21 --test-window 8:21 --base-canvas 1200x2000 --test-canvas 720x1200
```


#### gpu212, 804×1340 Balanced target through the kernel argument [S][H]

`gpu212` tested the Balanced 66.77% target at 804×1340 through the kernel argument `gta4l-zoom=67` on source HEAD `b1397dc` (kernel input `e3bf4f29` → patched `4d1d97ad`; BOOT `1b229df8`, payload `f0bf9a73`, 18/18 preflight gates, args 701/995/27 B). BOOT-only flash readback matched p69 image `e5d2c4d5`→`1b229df8` (full `e0712e69`→`7cc85c0d`), with protected/EFS/vroots unchanged; the tablet returned to TWRP at 1,016.5 s (left 1.8 s, Apple USB 193.0 s). Log generation 452 slot 0 (4,094 blocks, 4,719,285 B) had zero missing/torn blocks. Both `gpu212` and the prior `gpu210ctl` baseline (same 30-loop args/command line, kernel 41dd50fb vs current e3bf4f29 differing only in the Display Zoom slot-187/reset additions) ran all 30 loops at 745 MHz with zero hardware recovery-gate violations, peak 52.9 °C versus 55.1 °C, `fa=0/0/0` from loop 6, bounded 1,280-frame audit with zero black returns, and HIMAX stage 11. Test published 804×1340 (`present zoom 804x1340->1200x2000 op=a0014401 step=001570a3/001570a3 preload=02040204`, `copy-back on, 804x1340 stride 3328/3328 (gpu)`, zero skipped copies, damage at 8,192 swaps `cut=8188 full=3 none=0 gap=1 copied_pct=49 checks=0 bad=0`, 8,372 flips / 8,371 backs, `back_cp 8370/1290/2998 us`); six screenshot tags were nonblack (t170 PSNR 19.0 dB vs native). Control native damage was `cut=7164 full=3 copied_pct=44`, 7,296 flips.

| Loops 8–21 | gpu210ctl native | gpu212 804×1340 | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.038 | 52.517 | +11.479 |
| Fixed-weight / gesture-normalized FPS | 41.038 | 52.397 / 52.397 | +11.358 |
| GPU job (median) | 11.282 ms | 6.418 ms | −4.863 ms |
| Pooled WS / CP per job | 14.322 / 18.006 ms | 7.695 / 9.319 ms | −6.628 / −8.687 ms |
| Pooled WS / CP per interval | 15.599 / 19.611 ms | 8.243 / 9.983 ms | −7.356 / −9.628 ms |
| Copy-back jobs/interval / ms/interval | 2.216 / 6.413 ms | 2.127 / 2.777 ms | −0.089 / −3.636 ms |
| One-refresh share (median) | 60.159% | 86.662% | +26.504 pp |
| Input p95 (median) | 240.422 ms | 238.973 ms | −1.448 ms |
| First / Home first (median) | 193.236 / 118.565 ms | 195.322 / 120.347 ms | +2.086 / +1.782 ms |

| Loops 8–29 | gpu210ctl native | gpu212 804×1340 | Delta |
| --- | ---: | ---: | ---: |
| Pooled FPS | 41.091 | 51.226 | +10.135 |
| Fixed-weight / gesture-normalized FPS | 41.091 | 51.135 / 51.135 | +10.045 |
| GPU job (median) | 11.282 ms | 6.459 ms | −4.823 ms |
| Pooled WS / CP per job | 14.371 / 18.063 ms | 7.690 / 9.303 ms | −6.681 / −8.760 ms |
| Input p95 (median) | 240.422 ms | 239.404 ms | −1.018 ms |

All four gestures improved in both windows (loops 8–21: Widgets 36.837→46.154, Back 43.913→57.635, Search 38.895→51.597, Home 42.303→50.847 FPS; loops 8–29: Widgets 36.514→45.467, Back 44.049→55.924, Search 38.895→50.664, Home 42.486→49.353). Loops 25–26 in the test had a transient slowdown (loop 25 only 19 gesture intervals; loop 26 p95 42 ms), which lowered the 8–29 average from the stable 8–21 result. This confirms 804×1340 through the boot argument at 51–53 FPS; the MobileGestalt/Settings Zoomed UI selection and runtime canvas switch of `gpu211bal` remain pending owner validation (the Balanced UI image was restored to BOOT and left in TWRP after this test).


#### QSEED3 implementation audit: bilinear filter code correction [S]

The QSEED3 path has been active in hardware for all zoom tiers (gpu207/208/210/212) since commit `6f94fba`; the GPT Astra/Gemini Neon High review prompted a source audit against upstream Linux `dpu_plane.c`, `dpu_hw_sspp.h`, `dpu_hw_util.c` and `dpu_hw_sspp.c`. One real register discrepancy was found: `gta4l_zoom_op_mode` set `y_rgb_filter_cfg = 1` (`0xa0014401` / alpha-off `0x80014001`), which is `enum dpu_hw_filter_yuv` `DPU_SCALE_2D_CIR`, while Linux `_dpu_plane_setup_scaler3` sets `DPU_SCALE_BIL = 3` (`0xa0034401` / `0x80034001`) in bits [17:16]. The fix is host-tested (`test-gta4l-display-zoom.c`, 13 GPU host tests pass) and updates the golden register values; existing hardware images still carry the old op-mode word and need one confirmation run with the corrected word.

The other review points were checked against the source and hardware logs: `SSPP_SRC_OP_MODE` (+0x38) is not modified by the zoom register list and reads `0x80006000` on hardware (PE_OVERRIDE bit 31 already set, plus FLIP LR/UD), so it stays set; the pixel-extension registers already write `REQ_PIXELS = (src_h << 16) | src_w` at `0x108/0x118/0x128` with LR/TB zero, matching Linux; phase-init `0x90..0x9c` zero matches the v3.0 path; `SRC_YSTRIDE0` comes from the actual surface stride; and source format/op-mode bits stay untouched. QSEED3Lite's 33-entry separable LUT plus Detail Enhancer is not enabled in Linux's default `lut_flag=0` path and remains an optional quality experiment after the filter fix is visually checked. No device boot or flash was performed for this source-only correction; the tablet remains in TWRP with the previously flashed Balanced UI image.

#### gpu213–gpu215: saved Zoomed scaling, suspend transition fixes and owner verification [S][H]

`gpu213` booted the corrected QSEED3 filter word (`op=a0034401`) with Zoomed saved in Data, but the saved Zoomed frame still entered the CPU nearest-neighbour path (`first frame copied 1200x2000 from 804x1340`, `sameCanvas=false` excluded the asynchronous flip path). The runtime selector-53 canvas change (`applyPendingCanvas`) also black-screened when switching between Standard and Zoomed, and the blank/power paths were not safe across the transition.

Commit `fix gpu213–gpu215` (uncommitted work before this record) changes:
- Legacy display swap validation routes a saved MobileGestalt Zoomed source (`804x1340`, `840x1400` or `720x1200`) presented to a `1200x2000` destination through the same VIG0 QSEED3 asynchronous flip path as a boot-argument zoom canvas (`gta4lScaledCanvasSwap`), keeping copy-back/damage/audit in source-canvas coordinates; selector 53 is logged only (no runtime canvas mutation), and stream geometry changes reset cached sources/damage safely.
- `gta4lCopyRect` treats a null rectangle as the full frame (the CPU fallback previously dereferenced `rect[2]` at address 8).
- Blank/sleep swaps call `gta4l_gpu_flip_suspend`, which points the pipe at the GOP framebuffer for the blank frame while keeping the current VIG0 zoom state and keeping the flip path armed; real scale changes restore an explicit native 1200×2000 template with QSEED disabled (`flipZoomWrite(true)`) instead of replaying unverified boot scaler registers.
- The GOP identity map in the flip page table covers at least 16 MiB (the 1200×2000 frame is 9.6 MiB) so transient scaler/pixel-extension prefetch stays mapped.
- `scripts/test-gta4l-gpu.py` adds the null-rect full-frame copy test and static assertions for the suspend/explicit-native/16 MiB changes; all 13 GPU host tests and the 18-boot-arg test pass.

`gpu214` confirmed real VIG0 QSEED3 scaling at boot with Zoomed saved (`present zoom 804x1340->1200x2000 op=a0034401 step=001570a3/001570a3 preload=02040204 src=053c0324 dst=07d004b0 alpha=1`, 378 async flips, copy-back on 804×1340 stride 3328/3328 GPU). Display off/on then hit a stale SMMU fault (`present flip off: stage=3 latched=1 frames=378 fsr=00000002 far=5cf00000 zoom_restored=1`), turned the flip path off, and the same swap's CPU fallback called `gta4lCopyRect` with a null rectangle, panicking at `pc 0xfffffff007b42004 lr 0xfffffff007b419e0 far=8` (`gta4lCopyRect+0x2c` from `kickOnce+0x1180`); the panic screen worked and the tablet auto-recovered to TWRP.

`gpu215` built over the uncommitted fixes (kernel input `e853d831` → patched `7a43cbdc`, payload `408798fb`, BOOT `60a7f815`, configured 646 B/effective 931 B with 92 B headroom; panic cave `0xfffffff0074d904c`, 0xfb5-byte zero run), passed 18/18 preflight gates and was flashed BOOT-only with matching readback (p69 full `dcfcc06d`, protected/EFS/vroots/RECOVERY unchanged, staging removed). The owner confirmed display off/on and Standard↔Zoomed switching work; log generation 456 slot 0 (1,790 blocks, 657,300 B, 0 missing/torn) shows:
- boot Zoomed `present zoom 804x1340->1200x2000 op=a0034401 step=001570a3/001570a3`, 121 flips before blank, two `present flip suspend frames=121` records and no SMMU fault or panic;
- selector-53 request `1200x2000` → `canvas geometry 804x1340 -> 1200x2000` → `present flip scale 1200x2000->1200x2000 zoom=0` (native, QSEED disabled);
- selector-53 request `804x1340` → `canvas geometry 1200x2000 -> 804x1340` → `present flip scale 804x1340->1200x2000 zoom=1` and `present zoom ... op=a0034401` re-armed;
- final `metal flip t=30 frames=1717 ... timeouts=0 shown=2 on=1 off=0/0 fsr=00000000 far=00000000`, `exact=1717/0 fails=0`, zero flip-off/fallback/fault records; R1 reset returned to TWRP at 506.6 s.

Scaled-canvas swaps currently copy back the full source canvas (`damageCut` stayed off for `scaledCanvas`, `back_cp=1713/2065/6442us`), so the damage-rectangle path only cuts same-canvas swaps until scaled-coordinate damage is verified.

**Sharpness audit (GPT Astra 6.3 High).** The QSEED3 bilinear configuration matches mainline Linux (phase steps, zero phase init, preload, pixel extension, alpha filter, LUT disabled); there is no missing sharpness setting, and the softness is inherent to 1.4925× bilinear interpolation from 44.89% of native pixels. QSEED3Lite provides separable 33-entry LUTs (`QSEED3LITE_COEF_LUT_CTRL 0x4c`, `DIR_FILTER_WEIGHT 0x60`, RGB window `+0x100..0x180`, filter 2 `0xa0024401`) and a Detail Enhancer (`0x04` bit 8 enable, `0x24/0x28/0x2c/0x30/0x34/0x38/0x3c` thresholds/mapping curves), but neither mainline Linux nor the Samsung SM6115 downstream driver supplies calibrated coefficient tables or curves (Qualcomm userspace does), so no safe nonzero recipe exists and DE stays disabled. Recommended next test was moving the Balanced Zoomed profile from 804×1340 to 840×1400 (the existing 70% canvas, +9.16% pixels, linear sampling density +4.48%) by changing the MobileGestalt Zoomed entry to 420×700 points at 2×; the owner rejected 70% and wants to stay on 66.77% (804×1340).

Found ROCKNIX's SM6115 (Snapdragon 662) Linux patches (PR 3377, tested on Mangmi Air X/RP5): `0205`/`0208` enable the QSEED detail enhancer with vendor defaults (`de.enable=1`, sharpen_level1/2=12, clip=4, limit=3, thr_quiet=0, thr_dieout=1023, thr_low=40, thr_high=512, prec_shift=4, blend=15, adjust_a={102,0,-8}, adjust_b={0,16,32}, adjust_c={0,0,-2}; dir_en=false, dir_weight=32; no 0x64 LPF blend below DPU 9.0), and `0210` loads a 33-entry separable Catmull-Rom LUT for upscales (ratio≤112; `y_rgb_filter_cfg=DPU_SCALE_1D_SEP`, `lut_flag=0x31`, Y bank at +0x100 and UV at +0x300, index 0 of the 10×33 table). GPT Astra High verified all 33 Catmull-Rom words (t=i/64, coefficients sum to 256), confirmed the QSEED4 v0x3000 layout (dir weight VIG0 +0xa60=0x20, LUT banks +0xb00/+0xd00, LUT swap +0xa4c=1, separable filter op mode `0xa0024401`, DE bit 8 clear for the first test) and decoded the DE vendor defaults (`0xa24=0x000c000c`, `0xa28=0x00f48600`, `0xa2c=0x03ff0000`, `0xa30=0x02000028`, `0xa34=0x3f800066`, `0xa38=0x02004000`, `0xa3c=0x3fe00000`; skip +0xa64 below DPU 9.0). It recommended Catmull-Rom alone first, then DE at reduced 6/6 sharpening, then 12/12 if needed.

#### gpu216–gpu217: Catmull-Rom separable LUT and Detail Enhancer at 804×1340 [S][H]

Commit `b621d0d` switches the zoom scaler to `DPU_SCALE_1D_SEP` with the 33-entry Catmull-Rom separable LUT at VIG0 +0xb00/+0xd00, directional weight 0x20, LUT swap +0xa4c=1 and op mode 0xa0024401; the saved/programmed register set expands from 26 to 34 with the seven DE registers and directional weight (DE bit 8 clear). Host tests pass (884 zoom checks, 13 GPU tests, boot-args); kernel input cfc6265a → patched cce5791a, payload c4858893, BOOT b932c40e, 18/18 preflight gates (configured 646 B/effective 931 B). Flashed BOOT-only with readback (p69 full f3cda5f5, protected/EFS/vroots/RECOVERY unchanged, staging removed). Owner feedback on gpu219: still blurry, but less sharp/over-processed than gpu218; the owner then stopped sharpness tuning. The device was left running gpu219 (not in TWRP), so no gpu219 log/FPS or pre/post a4c readback was pulled. Sharpness work closes at fixed 804×1340 with the Keys cubic C=0.75 separable LUT plus gentle edge-only DE (level1=0, level2=8, limit=2, vendor thresholds/curves); native 1200×2000 remains the quality default/reference and 840×1400/900×1500/calibrated DE remain unused options if revisited. `gpu216` built (kernel input d8b5896e → patched 1589b672, payload 586a845c, BOOT d1479042, 18/18 gates, configured 646 B/effective 931 B) and was flashed BOOT-only with readback (p69 full 21d1ec8c, protected/EFS/vroots/RECOVERY unchanged). Log generation 457 slot 1 (1,728 blocks, 604,373 B, 0 missing/torn) confirmed the new path ran: `present zoom 804x1340->1200x2000 op=a0024401 filter=2 de=0 step=001570a3/001570a3 preload=02040204 src=053c0324 dst=07d004b0 alpha=1`, 1,199 flips, zero faults/timeouts/fallbacks (`fsr=00000000 far=00000000`, `off=0/0`), R1 return to TWRP at 518 s. The owner still reported the output blurry and felt it was slightly laggier (switching and off/on were not tested on this run).

`gpu217` enables the Detail Enhancer bit in the zoom op mode (`0xa0024501`) with the decoded ROCKNIX SM6115 defaults and reduced sharpen levels 6/6 (`0xa24=0x00060006`; `a28=0x00f48600`, `a2c=0x03ff0000`, `a30=0x02000028`, `a34=0x3f800066`, `a38=0x02004000`, `a3c=0x3fe00000`, no +0xa64), per Astra's staged recommendation. Built 18/18 (kernel input 62560316 → patched 34d28f1d, payload 9d15267b, BOOT 84978856) and flashed BOOT-only with readback (p69 full 1d0bfa8b, protected/EFS/vroots/RECOVERY unchanged). Owner test: still blurry but no longer laggier (switching/off-on not tested); log generation 458 slot 0 (1,968 blocks, 717,768 B, 0 missing/torn) confirmed `present zoom ... op=a0024501 filter=2 de=1`, 3,289 flips, zero faults/timeouts/fallbacks, `fsr=00000000 far=00000000`, R1 return to TWRP at 605 s.

**Dual consult (GPT Astra High and Gemini Neon High), fixed 804×1340.** Astra recommended testing full vendor DE 12/12 (`a24=0x000c000c`) as the perceptible next step, with a post-latch VIG0 readback, then Keys cubic `a=-0.625` (midpoint `0xec9494ec`, overshoot ~9.4% vs Catmull-Rom 7.4%) if still soft; it verified the gpu217 log and programming order. Gemini Neon flagged a potential silent no-op: `QSEED3_RGB2Y_COEFF` (`VIG0+0xa08`) is never written by mainline/Samsung and DE on RGB may compute luma from it (so read `0xa08`), and recommended `QSEED3_MISR` (`+0xa70/+0xa74/+0xa78`) on static content to prove bilinear, separable LUT and DE produce different output; it also recommended asymmetric DE `level1=12, level2=24` (`a24=0x0018000c`) with `thr_quiet=8`, `thr_low=28` (`a2c=0x03ff0008`, `a30=0x0200001c`), keeping `limit=3/clip=4/blend=15/prec_shift=4` and curves unchanged, then tuning limit/levels up or down and trying Keys `C=0.75` plus optional `dir_en` later.

`gpu218` implements the readback plus the asymmetric DE 12/24 setting at fixed 804×1340: Catmull-Rom LUT written as 33 Y words then 33 UV words then swap then op mode last, `a24=0x0018000c`, `a28=0x00f48600`, `a2c=0x03ff0008`, `a30=0x0200001c`, `op_mode=0xa0024501`. After each successful latch (and again after resume/scale change) it logs `present zoom check ver=.. a04=.. a08=.. a24=.. a3c=.. a4c=.. a60=.. b00=.. b40=.. b80=.. d00=..` for hardware register verification. Host tests pass (884 zoom checks, 13 GPU tests, boot-args); kernel input 74a37d62 → patched 6808c635, payload 795751ef, BOOT 91040393, 18/18 preflight gates (configured 646 B/effective 931 B). Flashed BOOT-only with readback (p69 full c5a9acb3, protected/EFS/vroots/RECOVERY unchanged, staging removed). Log generation 459 slot 1 (1,855 blocks, 670,046 B, 0 missing/torn) verified the readback after latch: `present zoom check ver=00003000 a04=20024501 a08=0013b736 a24=0018000c a28=00f48600 a2c=03ff0008 a30=0200001c a34=3f800066 a38=02004000 a3c=3fe00000 a4c=00000000 a60=00000020 b00=00000000 b40=eede3afa b80=f09090f0 d00=00000000`. So `0xa08` RGB2Y is non-zero (0x0013b736), all DE registers and LUT words landed, LUT swap cleared on first check (after Standard→Zoomed the readback showed `a4c=80000000` with LUT/DE intact). Display off/on logged suspend+re-check; Standard↔Zoomed switching rebuilt native (zoom=0) and zoomed (zoom=1, QSEED/DE re-programmed) paths with zero faults/timeouts/fallbacks. Owner feedback: no halos/ringing, but still looks blurry and too sharp (standard in-between requests deferred switching/off-on to this run, which worked: Standard and Zoomed re-created the native and QSEED/DE states with zero faults/timeouts/fallbacks).

**Second dual consult after the gpu218 readback.** Astra High attributed the 'too sharp' look to DE 12/24 + lowered `thr_low=28` on a relatively soft C=0.5 base and recommended Keys cubic C=0.625 with DE off (`op=0xa0024401`, `a24=0`, vendor thresholds, expected `b40=eae03ef8`, `b80=ec9494ec`), noting the `a04` bit31 readback gap is normal (QSEED4/QSEED3Lite RAZ/WI) and the `a08=0x0013b736` readback is standard Rec.709 RGB→Y weights. Gemini Neon noted the same root cause and recommended Keys cubic C=0.75 (mid `e89898e8`) with edge-only whisper DE: `op=0xa0024501`, `a24=0x00080000` (`level1=0`, `level2=8`), `a28=0x00f48400` (`limit=2`, `blend=15`, `clip=4`, `prec_shift=4`), vendor `thr_quiet=0`/`thr_dieout=1023` (`a2c=0x03ff0000`), `thr_low=40`/`thr_high=512` (`a30=0x02000028`), curves and `a60=0x20` unchanged, `dir_en` off; it also called C=0.625 too close to C=0.5 for a separate boot and read `a4c[31]` as the active LUT bank status.

`gpu219` takes Gemini's stronger interpolation upgrade with the harsher parts of gpu218 removed (C=0.75 LUT, DE level 0/8, limit 2, vendor thresholds) and adds a pre-swap `present zoom pre a4c=%08x` log so the bank toggles 0↔1 across reloads can be checked; expected `b40=e5e143f7`, `b80=e89898e8`. Host tests pass (884 zoom checks, 13 GPU tests, boot-args).
