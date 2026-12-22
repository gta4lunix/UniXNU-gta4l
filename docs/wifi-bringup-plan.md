# gta4l WCN3990 Wi-Fi Bring-Up Audit and Plan

Status: docs-first audit and architecture plan (`[S]` source/DT/binary verified, `[C]` derived conclusion, `[H]` prior hardware observation, `[U]` unresolved pending probe) implemented through W5 on `ipados-18.7.12-22H390` (hardware-verified) and statically backported to `ipados-17.7.11-21H461` (no 17 device testing). One kernel image must support both SM-T505N (`gta4l`) and SM-T500 (`gta4lwifi`) with zero firmware redistribution.

Cross-references: [wifi-w0-audit.md](wifi-w0-audit.md), [ios-26-hot-wifi-reference.md](ios-26-hot-wifi-reference.md), [rpm-power-interface.md](rpm-power-interface.md), [memory-map.md](memory-map.md), [hardware.md](hardware.md), [t500-audit.md](t500-audit.md), [archlinux-gta4l-evidence.md](archlinux-gta4l-evidence.md), [flashing.md](flashing.md), [ipados-18.7.12-migration-plan.md](ipados-18.7.12-migration-plan.md).

---

## 1. Pinned References & Provenance

No third-party GPL code is imported into the BSD-licensed kernel/package sources. Linux and third-party trees below serve strictly for hardware constants, wire formats, and behavioral verification.

| Reference | Revision / Pin | Role in This Plan |
| --- | --- | --- |
| Stock `gta4l` DT & GPT (`merged.dts`, `live.dts`, `gta4l-gpt.bin`, SM-T500 `gpt.txt`) | Captured on-device DTBO/GPT dumps `[S]` | Ground truth for SM6115 addresses, IRQs, SMMU streams, reserved RAM, RPM regulators, and GPT partitions (`SM-T505N` + `SM-T500`) `[S]` |
| `limonabisi/linux-gta4l` & `limonabisi/archlinux-on-gta4l` | `gta4l-7.2-clean` (`65019bffbcb96e497606da579731c984b4d053d0`) / `main` `[S]` | Working Linux WCN3990 stack on SM-T500 (`sm6115.dtsi`, `sm6115-samsung-gta4l.dts`, `qcom_q6v5_pas.c`, `ath10k/{snoc,hw,qmi}.c`, `rpmpd.c`, `clk-smd-rpm.c`) `[S]` |
| `chiba233/Trogdor-ipadOS` (`Coachz`) | `main` (`dc4041a8c0d3f411eb39ae9a38971764322c4bbd`), BSD-2-Clause `[S]` | Primary XNU/iPadOS WCN3990 kernel-resident reference (`docs/plans/wifi.md`, `pending/wifi/*`, `CoachzWifiNet.cpp`) `[S]` |
| Upstream `UniXNU` (`sheng`, `Ath12kWifi`, `QcomBaseband`) | Local checkout (`docs/porting/network.md`, `docs/drivers/ath12k-wifi.md`, `drivers/QcomBaseband/`) `[S]` | Clean `nw_abi.h` / `WifiNet.cpp` separation, `IONetworkingFamily` patterns, and userspace `wpa_supplicant` 2.12 authentication model `[S]` |
| `nithinyadavamaraboina-online/IOS-26-Hot` | `master` (`d249939b9c36380afaee1a76cf167aeee8347475`), `phone/wifi/` + `0123-flame-en0-apple80211-wifid-over-wland.patch` `[S]` | **Behavioral WLFW/bring-up checklist only** — explicitly rejected as a code or runtime dependency due to severe security flaws (`§4`) `[S]` |

---

## 2. Executive Summary & Architectural Decision

Four facts dictate the `gta4l` Wi-Fi architecture:

1. **WCN3990 over SNOC, not PCIe/MHI (`[S]`/`[C]`):**
   SM6115 uses an integrated **WCN3990** connected over Qualcomm's SNOC (`qcom,icnss@c800000` in stock `merged.dts`, `qcom,wcn3990-wifi` in mainline `sm6115.dtsi`), where the WLAN firmware runs inside the **Modem DSP (MPSS)** and the AP communicates with it via SMEM/GLINK/QRTR/QMI plus 12 MMIO Copy Engines (`[S]`). Upstream `UniXNU/Ath12kWifi` targets PCIe/MHI (`WCN7850`/`QCA6390`) and cannot drive WCN3990 (`[C]`). We should build a **kernel-resident WCN3990 SNOC radio/control driver** modeled on `Trogdor-ipadOS` (`Coachz`), cleanly separated behind a `nw_wifi_*`-style boundary (`UniXNU/Ath12kWifi`) from `Gta4lWifiNet.cpp` and paired with userspace **`wpa_supplicant` 2.12** for WPA2/WPA3-SAE (`[C]`).

2. **SM6115 MPSS boot uses TrustZone PAS (`pas-id = 4`), simpler than SC7180 `Coachz` (`[S]`/`[C]`):**
   Both stock `merged.dts` (`qcom,pil-tz-generic`, `qcom,pas-id = <0x04>`) and mainline `qcom_q6v5_pas.c` (`qcom,sm6115-mpss-pas` -> `sc8180x_mpss_resource`, `modem.mdt`) use standard TrustZone PAS (`pas_init_image`, `pas_mem_setup`, `pas_auth_and_reset`) rather than SC7180's self-authenticating MBA flow (`[S]`). Furthermore, `wlan_msa_region@51900000` carries `qcom,msa-fixed-perm`, so no `hyp_assign` is issued for the MSA region (`[S]`).

3. **Power and SMMU diverge sharply from both SM8150 (`IOS-26-Hot`) and SC7180 (`Coachz`) (`[S]`/`[C]`):**
   - **Power:** SM6115 uses **RPM over GLINK** (`rpm_requests` on `rpm_msg_ram` `0x045f0000`, GIC SPI `194`, `apcs_glb` ch `0`), not RPMh/`cmd-db`/AOP-QMP (`[S]`).
   - **SMMU:** Both `IOS-26-Hot` (`CB_SCTLR` `M=0`) and `Coachz` run WLAN/modem with SMMU bypass (`[S]`). On `gta4l`, the WLAN driver must program a **real `qsmmu-v500` stage-1 context bank** for SID `0x1a0` mapping only a bounded WLAN DMA pool at 32-bit IOVA `0xa0000000+` (`[C]`).

4. **Memory-map trap & zero-redistribution firmware path (`[S]`/`[C]`):**
   All stock MPSS/SMEM/MSA reservations lie below `0x80000000`, leaving DarwinBoot's `0x80000000..0x100000000` window untouched (`[S]`). However, mainline `sm6115.dtsi` places `rmtfs_mem` at `0x89b01000` (`2 MiB`), which does **not** exist in stock `live.dts` and would collide with XNU RAM if copied blindly (`[S]`/`[C]`). Meanwhile, both `SM-T505N` and `SM-T500` carry identical GPT partition names for `modem`, `apnhlos`, `fsg`, `fsc`, `modemst1`, `modemst2`, and `super` (`vendor`), enabling on-boot read-only firmware extraction (following `package/Gta4lTouchVendor.c`) with strictly RAM-only `rmtfs` writes (`[S]`/`[C]`).

---

## 3. SM6115 / `gta4l` Hardware Contract

### 3.1 WLAN Core, Copy Engines & Interrupts

| Item | Value (`merged.dts` / `sm6115.dtsi` / `ath10k/hw.c`) | Notes |
| --- | --- | --- |
| Compatible | Stock `qcom,icnss` (`qcom,icnss@C800000`); mainline `qcom,wcn3990-wifi` (`wifi@c800000`) `[S]` | Integrated WCN3990 SNOC |
| Register window | `membase = 0x0c800000`, size `0x800000` (8 MiB) `[S]` | Also `smmu_iova_ipa = 0xb0000000`, size `0x10000` in stock DT `[S]` |
| `wcn3990_regs` offsets | `ce0..ce11` at `+0x240000..+0x24b000` (stride `0x1000`); `ce_wrapper` `+0x24c000`; `soc_chip_id` `+0x00f0` `[S]` | `ctrl1 = +0x0018`, `src_ring` bit 16/17, `dst_ring` bit 18 `[S]` |
| Interrupts | 12 GIC SPIs `358..369` (`0x166..0x171`), `IRQ_TYPE_LEVEL_HIGH` (`0x04`) `[S]` | Polled CE is acceptable for W4 early bring-up; wire SPIs for low latency/power `[C]` |

### 3.2 Modem DSP (MPSS) & Reserved Physical Memory

All stock regions sit below `0x80000000`, avoiding overlap with DarwinBoot's `0x80000000` allocation (`docs/memory-map.md`) (`[S]`):

| Region / Node | Physical Base | Size | Stock Properties & Contract |
| --- | --- | --- | --- |
| `pil_modem` (`qcom,mss@6080000`) | MMIO `0x06080000` | `0x10000` (mainline) / `0x100` (stock) | `qcom,sm6115-mpss-pas`, `pas-id = 4`, `firmware-name = "modem"` (`modem.mdt`), `crash_reason_smem = 421`, `ssctl_id = 0x12`, watchdog GIC SPI `307` (`0x133`, edge rising) `[S]` |
| `pil_modem_mem` (`modem_region@4ab00000`) | `0x4ab00000` | `0x6900000` (105 MiB) | `no-map`; target PA for TZ PAS `mem_setup` (`0x4ab00000..0x51400000`) `[S]` |
| `wlan_msa_mem` (`wlan_msa_region@51900000`) | `0x51900000` | `0x100000` (1 MiB) | `no-map`; `qcom,msa-fixed-perm` set in both stock (`qcom,wlan-msa-fixed-region`) and mainline DT — skip `hyp_assign` for MSA `[S]` |
| `smem_mem` (`smem_region@46000000`) | `0x46000000` | `0x200000` (2 MiB) | `no-map`; SMEM v12 `$TOC`; hardware spinlock `tcsr_mutex 3` under `0x00340000+0x20000` (never read forbidden TCSR `0x003d3000`) `[S]` |
| `rmtfs` shared buffer | **Do NOT use `0x89b01000`** | `0x200000` (2 MiB) | Mainline `sm6115.dtsi` places `rmtfs_mem` at `0x89b01000` inside XNU's `0x80000000` window; stock `live.dts` omits it `[S]`. Allocate a 2 MiB aligned buffer in a free region below `0x80000000` (or wired contiguous kernel memory excluded from cache conflicts) and `hyp_assign` to `VMID_MSS_MSA` (`qcom,client-id = 1`) `[C]` |

### 3.3 Apps SMMU (`qsmmu-v500`)

| Field | Stock `merged.dts` / `sm6115.dtsi` Value | Requirement |
| --- | --- | --- |
| SMMU base | `apps-smmu@0x0c600000` (`0x80000`), `tcu-base 0x0c782000` (`0x20`), `anoc_1_tbu 0x0c785000` (`0..0x400`) `[S]` | Read `ID0`/`ID1` and all SMRs/S2CRs before writing any register `[C]` |
| WLAN stream ID | `iommus = <&apps_smmu 0x1a0 0x1>` (SID `0x1a0`, mask `0x1`) `[S]` | Reserve one unused SMR + one unused stage-1 Context Bank for `0x1a0/0x1` `[C]` |
| DMA / IOVA window | Stock `qcom,iommu-dma-addr-pool = <0xa0000000 0x10000000>`, `qcom,iommu-geometry = <0xa0000000 0x10010000>` `[S]` | Map a bounded kernel DMA pool (4–8 MiB) into 32-bit IOVA `0xa0000000+` via AArch64 4 KiB stage-1 page tables (`CBAR` S1 translation, `SCTLR.M = 1`) `[C]` |

### 3.4 IPC Channels (`SMP2P`, `GLINK`, `QRTR`)

| Channel | Transport & Doorbell | SMEM Items / Configuration |
| --- | --- | --- |
| `smp2p-mpss` | `apcs_glb@0x0f111000` ch `14`; inbound IRQ GIC SPI `70` (edge rising) `[S]` | Inbound item `435` (`slave-kernel`: bit `0` `err-fatal`, `1` `err-ready`, `2` `proxy-unvote`/`handover`, `3` `stop-ack`, `7` `shutdown-ack`); outbound item `428` (`master-kernel`: bit `0` `force-stop`) `[S]` |
| `smp2p-wlan` | Same SMP2P host pair (`0` <-> `1`) `[S]` | Inbound entry `wlan`: bit `0` `force-fatal-error`, bit `1` `early-crash-ind` (`merged.dts`) `[S]` |
| `glink-mpss` | `apcs_glb` ch `12`; inbound IRQ GIC SPI `68` (`0x44`, edge rising); `remote-pid = 1` `[S]` | SMEM items `478` (descriptor), `479` (AP TX FIFO), `480` (AP RX FIFO); channel `IPCRTR` (`intents`: `0x800 x 5`, `0x2000 x 3`, `0x4400 x 2`), `qcom,low-latency` -> QRTR v1 node `1` `[S]` |

### 3.5 RPM-GLINK Power Interface (`rpm_requests`)

SM6115 has no RPMh/AOP; all power/clock/voltage votes go over `rpm_requests` on `rpm_msg_ram` SRAM (`0x045f0000`, size `0x7000`), `apcs_glb` channel `0`, GIC SPI `194` (edge rising), using the little-endian `{req\0, len}` + `{msg_id, flags, type, id, data_len}` + TLVs (`swen = 0x6e657773`, `uv = 0x00007675`, `ma = 0x0000616d`, `vlvl = 0x6c766c76`) format documented in [rpm-power-interface.md](rpm-power-interface.md) (`[S]`):

| Consumer | RPM Resource Type / ID / Key | Voltage / State (`merged.dts` + `linux-gta4l`) |
| --- | --- | --- |
| MPSS PAS proxy clock | `QCOM_SMD_RPM_MISC_CLK` (`0x306b6c63`), id `0`, key `QCOM_RPM_SMD_KEY_ENABLE` (`0x62616e45`) `[S]` | Mainline SM6115 `RPM_SMD_XO_CLK_SRC` maps to `bi_tcxo`; vote value `1` in active (and sleep handoff) before `pas_auth_and_reset(4)`. `CLK_BUF_A` is used by other branch clocks, not XO `[S]`/`[C]` |
| MPSS PAS proxy PD | `SM6115_VDDCX` (`RPMPD_RWCX = 0x78637772`, `id = 0`, key `KEY_LEVEL = 0x6c766c76`) `[S]` | Vote active corner (`<= RPM_SMD_LEVEL_TURBO_NO_CPR`) as PAS proxy `[C]` |
| WCN3990 `vdd-0.8-cx-mx` | `QCOM_SMD_RPM_LDOA` (`0x616f646c`), `id = 8` (PM6125 **L8**) `[S]` | Stock `0.400–0.728 V`, init `0x61a80` (400 mV), config `0x9c400` (640 mV); `ath10k_snoc` enables this in host driver (`[S]`) |
| WCN3990 `vdd-1.8-xo` | `QCOM_SMD_RPM_LDOA`, `id = 16` (PM6125 **L16**) `[S]` | Stock `1.704–1.904 V`, init `1.704 V`, target `1.800 V` (`[S]`) |
| WCN3990 `vdd-1.3-rfa` | `QCOM_SMD_RPM_LDOA`, `id = 17` (PM6125 **L17**) `[S]` | Stock `1.152–1.384 V`, init `1.152 V`, target `1.300 V` (`[S]`) |
| WCN3990 `vdd-3.3-ch0` | `QCOM_SMD_RPM_LDOA`, `id = 23` (PM6125 **L23**) `[S]` | Stock `3.200–3.400 V`, init `3.200 V`, `config 2.9–3.3 V`, marked `regulator-always-on` in stock DT `[S]` |

### 3.6 GPT Firmware & NV Partitions (`SM-T505N` & `SM-T500`)

Verified identical partition names and sizes across `device-dump/private/gta4l-dump/gta4l-gpt.bin` (`SM-T505N`) and `t500emmcgpt323/gpt.txt` (`SM-T500`):

| Partition | GPT Index | Size | Wi-Fi Role & Access Policy |
| --- | --- | --- | --- |
| `modem` | `p36` | `180.9 MiB` | Main MPSS/WCN3990 ELF segments (`modem.mdt`, `modem.b*`, potentially `bdwlan*`); **read-only** `[S]`/`[C]` |
| `apnhlos` | `p42` | `96.0 MiB` | Possible secondary firmware / BDF storage (verify in W0); **read-only** `[U]` |
| `super` -> `vendor` | `p73` | `5.3–5.4 GiB` | `/vendor/firmware` or `/vendor/firmware_mnt` BDF/JSON check in W0; **read-only** (`package/Gta4lTouchVendor.c` already reads `super` -> `vendor` dynamically) `[S]` |
| `fsg`, `fsc`, `modemst1`, `modemst2` | `p59..p62` | `13.6 + 3.2 + 4 + 4 MiB` | Modem EFS / calibration / NV backing served via `rmtfs` QMI service `14`; **read-only from eMMC, RAM-only for writes** `[S]`/`[C]` |
| `persist` | `p37` | `32.0 MiB` | May store Samsung factory WLAN MAC / calibration files (verify in W0); **read-only** `[U]` |

---

## 4. Security & Design Audit of External References

### 4.1 Why `IOS-26-Hot/phone/wifi` Is Rejected as a Dependency

Already flagged as behavioral reference only in [ios-26-hot-wifi-reference.md](ios-26-hot-wifi-reference.md), direct inspection of `IOS-26-Hot` at `d249939b9c36380afaee1a76cf167aeee8347475` confirms multiple critical security and isolation defects that prohibit depending on or porting its runtime architecture:

1. **`/dev/pmem` breaks kernel/EL1 isolation (`phone/wifi/pmem.c`):** Exposes arbitrary physical memory `pread`/`pwrite`, physical page allocation, raw TrustZone `SMC` execution (`PMEM_SMC`), and direct `PMEM_RPMH` writes to userland `[S]`. Any bug or compromise in userspace gains full physical-memory and TZ-attack control `[C]`.
2. **SMMU translation bypass (`phone/wifi/radio.c:74-112`):** Programs the WLAN SMMU context bank with `CB_SCTLR` `M = 0` (translation disabled) and allocates rings directly in unmanaged physical RAM `0xE0000000` `[S]`. Any compromise of WLAN firmware or an over-the-air frame parser bug gives the radio unrestricted physical DMA over XNU kernel text and data `[C]`.
3. **Vulnerable custom WPA2 handshake (`phone/wifi/radio.c:1740-1850`):**
   - On EAPOL-Key Message 1 and Message 3, `w_rx_eapol()` overwrites `s_replay = replay` unconditionally (`radio.c:1806, 1828`) without enforcing strictly increasing replay counters `[S]`.
   - Replays PTK installation on repeated Message 3 without tracking already-installed state — the classic **KRACK (key reinstallation)** flaw enabling nonce reuse / packet decryption `[S]`/`[C]`.
   - No PMF (`802.11w`) or WPA3-SAE (despite `sae` string detection in beacon parsing), parses untrusted 802.11 management/EAPOL frames in root userspace, and reads plaintext credentials from `/var/local/wlan.conf` `[S]`.
4. **Hardcoded identity, wrong SoC, unclear provenance:** Hardcodes a spoofed fixed MAC address (`radio.c:30`), SM8150 RPMh/PA constants, and adapts Linux `ath10k` logic under unclear MIT/GPL boundary (`ios-26-hot-wifi-reference.md`) `[S]`.

**What we reuse conceptually:** Only the WLFW QMI message ID sequence (`0x20..0x38`) and bring-up ordering (`pas -> smp2p -> glink/qrtr -> rmtfs -> wlfw -> CE -> HTC -> WMI_READY -> passive scan`) (`[S]`/`[C]`).

### 4.2 Reference Comparison & Target `gta4l` Architecture

| Layer | `IOS-26-Hot` (`SM8150`) `[S]` | `Trogdor-ipadOS` (`Coachz`, `SC7180`) `[S]` | `UniXNU/Ath12kWifi` (`sheng`, `WCN7850`) `[S]` | **Target `gta4l` (`SM6115`, `WCN3990`)** `[C]` |
| --- | --- | --- | --- | --- |
| Radio execution | Root userland daemon (`wland`) over `/dev/pmem` | Kernel-resident (`coachz_wifi.c`) | Kernel-resident (`ath12k` + `mac80211`) | **Kernel-resident** (`Gta4lWifi*.c`), zero `/dev/pmem` |
| MPSS startup | TZ PAS (`pas-id 4`) via `/dev/pmem` SMC | MBA self-auth (`qcom_q6v5_mss`) via kernel SMC | None (PCIe endpoint card) | **Kernel TZ PAS (`pas-id 4`)** (`qcom_q6v5_pas` sequence) |
| Power / rails | Userland RPMh VRM + ARC + QMP | Kernel AOSS QMP + RPMh | Kernel RPMh (6 rails) | **Kernel RPM-GLINK** (`rpm_requests`: XO, VDDCX, L8/L16/L17/L23) |
| SMMU | **Disabled (`M=0`)** | **Bypassed** (`Coachz` assumption) | Stage-1 PCIe SMMU context | **Real `qsmmu-v500` Stage-1 CB** on SID `0x1a0` -> bounded DMA pool |
| Firmware source | `/var/local/fw/modem/...` files | Read from UFS/eMMC + `CZBBFW01` | VFS `/private/var/ngpu/firmware/...` | **On-boot read-only GPT (`modem`/`apnhlos`/`super`)**, pinned SHA-256s; `rmtfs` EFS writes RAM-only |
| WPA2/WPA3 auth | Broken custom EAPOL in `radio.c` | Custom in-kernel WPA2 | **Userspace `wpa_supplicant` 2.12** | **Open join first (W5a), then `wpa_supplicant` 2.12 (W5b)** |
| OS network shim | `/dev/wlan` -> kernel `redwood_*` | `CoachzWifiNet.cpp` (`nw_wifi_*`, `en0`, BPF) | `WifiNet.cpp` (`nw_abi.h`, `en0`) | **`Gta4lWifiNet.cpp` (`nw_wifi_*` boundary, `22H390` IO80211 ABI)** |

---

## 5. iPadOS 18.7.12 (`22H390`) OS Integration Requirements

Inspection of `src/UniXNU/out/ipsw/22H390/kernelcache.decompressed` confirms the exact networking bundles and classes built into the target iOS 18 kernel (`[S]`):

- **Prelink bundles present in `22H390`:** `com.apple.iokit.IONetworkingFamily` and `com.apple.iokit.IOSkywalkFamily` exist in the `22H390` kernelcache, whereas `IO80211Family` is compiled into the `IO80211Controller` / `IO80211Interface` / `SIO80211APIUserClient` / `AppleBCMWLAN*` kernelcache region (`[S]`).
- **`board.toml` prelink change (deferred until W5):** Add `"com.apple.iokit.IONetworkingFamily"` to `[os_overrides."ipados-18.7.12-22H390".kernel.prelink].roots` (after checking `BOOT` 96 MiB image budget and DarwinBoot `owned_memory_size` headroom) (`[C]`).
- **ADT requirements (W5):**
  - Export `/arm-io/wlan` (compatible/properties needed for `22H390` `com.apple.wifid` launch matching) (`[C]`).
  - Populate `/chosen/mac-address-wifi0` in memory at boot (Coachz proved `wifid` exits immediately if `PRIVATE_MAC_ADDRESS_VALUE` / MAC address is empty `[S]`). Derive deterministically per device (or read read-only from `persist`/chip ID) without ever storing real device MACs in Git (`[C]`).
- **`Gta4lWifiNet.cpp` (`nw_wifi_*` boundary):**
  - Expose `en0` via `IOEthernetController` / `IONetworkController` + `IO80211Controller` matching properties (`IO80211InterfaceRole = "Infrastructure"`), implement `SIOCGA80211` (`0xc02869c9`) / `SIOCSA80211` (`0x802869c8`), call `bpf_attach` and tap RX/TX frames (required for XNU `ipconfigd` DHCP before an IP is assigned, per `Coachz` `[S]`), and emit 184-byte event-39 LQM/RSSI messages (`[S]`/`[C]`).
  - **Mandatory `22H390` ABI check (in W0/W5):** Verify exact `22H390` `IO80211.framework` structs (`scan_result`, `assoc_request` `592` B vs `656` B, `assoc_result`, `link_event`) against the `22H390` dyld shared cache (`[C]`). `Ath12kWifi` already noted layout drift between legacy 592-byte and newer 656-byte association requests (`[S]`).
- **Userspace `wpa_supplicant` 2.12 (W5b):** Follow `Ath12kWifi`'s model (`/usr/libexec/unixnu-wpa_supplicant` launched via a staged Data-backed overlay + trust cache) so 4-way handshake, GTK rekey, PMF, and WPA3-SAE are handled by audited userspace code rather than custom kernel crypto (`[S]`/`[C]`).

---

## 6. Phased Implementation Plan (`gta4l-wifi=0..5`)

Keep every stage behind an explicit boot-arg gate (`gta4l-wifi=0` default until W5 is clean) so daily USB/HID/display images cannot regress (`[C]`). Put pure-C protocol logic in host-testable `*Core.c` modules (matching `Gta4lUsbCore.c` / `Gta4lBatteryCore.c` / `Gta4lEmmcBlockCore.c`) (`[C]`).

Implemented in W0 (host-only):
- `package/Gta4lWifiCore.{h,c}`: SMEM v12, SMP2P, RPM-GLINK, GLINK, QRTR, QMI/WLFW state machines, `qsmmu-v500` stage-1 page-table builder, SHA-256 and pinned firmware verification (zero kernel headers; host-tested with ASan/UBSan).
- `scripts/test-gta4l-wifi-core.c` and `scripts/test-gta4l-wifi.py`: byte-level wire tests, malformed-input checks, deterministic fuzzing, SMMU page-table assertions, pin manifest and audit gate.
- `scripts/inventory-gta4l-wifi-firmware.py` and `docs/wifi-w0-audit.md`: read-only firmware inventory helper and W0 findings.

Implemented in W1 (host-verified, 18-only diagnostic):
- `package/Gta4lWifiCore.{h,c}` adds SCM/PAS SMCCC call encoders (`IS_CALL_AVAIL` fast call and `pas_supported` standard call), GLINK descriptor parsing, and a read-only SMMU ID0/ID1/SMR/S2CR/CB scan that identifies the first unused SMR and context bank and reports any pre-existing SID `0x1a0` match.
- `package/Gta4lWifiMpss.c` (`scripts/build-gta4l-wifi.py`, `libGta4lWifi.a`, `gta4l-wifi-probe.patch`, `gta4l-wifi=1`) maps SMEM `0x46000000+0x200000` and apps SMMU `0x0c600000+0x80000`, parses only the global and APPS-MODEM partitions, logs SMP2P item 435 and GLINK items 478..480, scans SMMU registers, and queries TZ availability/PAS support. It performs zero MMIO stores, no RPM/SMMU writes, no MPSS load and no reset, and is default-off (absent from the 18 defaults and the 17 command line).
- `scripts/test-gta4l-wifi.py` covers the new core helpers and static read-only/wiring gates; `scripts/test-gta4l-{apps,pairing,reset,usb}.py` accept the W1 patch after the USB patch in both 18 series and (with the 17-context Wi-Fi patches) in the 17 series.

Implemented in W2 (host-verified, 18-only diagnostic):
- `package/Gta4lWifiCore.{h,c}` adds GPT/FAT16+FAT32 read-only parsing, MDT ELF32 parsing and segment placement, RPM-GLINK TOC/GLINK/response handling, SMEM uncached allocation, SMP2P outbound item 428, PAS SMCCC encoders, double-buffer SHA-256-pinned modem segment loading and all 28 SM-T505N modem pins.
- `package/Gta4lEmmcBlock.cpp` exports a read-only `gta4l_emmc_wifi_ready()` / `gta4l_emmc_wifi_read(firstSector, sectors, dst)` firmware reader used only by the W2 path; no write export exists.
- `package/Gta4lWifiMpss.c` (`gta4l-wifi=2`) maps SMEM and the 105 MiB `0x4ab00000..0x51400000` modem window, issues RPM-GLINK XO/CX/LDOA votes, initializes SMP2P outbound item 428, loads all 29 ELF segments (25 file-backed verified against pinned SHA-256, 4 BSS-only zeroed), cleans the D-cache and calls TZ PAS `init_image(4)`, `mem_setup(4, 0x4ab00000, 0x6900000)` and `auth_and_reset(4)`, then polls SMP2P inbound item 435 for MPSS ready.

Implemented in W3 (host-verified and hardware-verified on SM-T505N with the 18 diagnostic `gta4l-wifi=3` image):
- `package/Gta4lWifiCore.{h,c}` adds SCM memory assignment, GLINK-native transport with channel-ID validation, ordered control-reply retry and bounded polling, QRTR v1 framing, the `rmtfs` service and WLFW QMI request/response helpers. FAT path handling allows 12 components and a 128-byte path so the modem's `modem_pr/mcfg/configs` tree opens (`modem` FAT pin hashes are in [wifi-w0-audit.md](wifi-w0-audit.md)).
- `package/Gta4lWifiMpss.c` (`gta4l-wifi=3`) preloads read-only EFS, BDF and the 8 pinned `modem_pr/mcfg/configs` files, owns a persistent firmware block I/O and a 2 MiB contiguous `rmtfs` RAM window assigned to HLOS+MSS with cache maintenance, serves GLINK/QRTR/`rmtfs`/service-locator/TFTP (pinned WLAN files plus bounded `/readwrite` scratch with `unlink|0` handling) while running the WLFW `IND_REGISTER` through `WLAN_MODE` mission sequence with monotonic deadlines, and keeps serving after mission completion.
- `scripts/test-gta4l-wifi.py` runs the ASan/UBSan core and adapter suites (`scripts/test-gta4l-wifi-core.c`, `scripts/test-gta4l-wifi-adapter.c`) covering wire codecs, SMMU page tables and configuration, FIFO queue order, trace caps, backpressure retry, false-success rejection, timeouts, service lifetime, rmtfs/QRTR/service-locator, TFTP/mcfg handling and W4 CE/HTC/WMI/HTT events; the host preflight gates pass on rebuilt images.

Implemented in W4 (host-verified and hardware-verified on SM-T505N with the 18 diagnostic `gta4l-wifi=4` image):
- `package/Gta4lWifiCore.{h,c}` adds the Linux-matched `qsmmu-v500` stage-1 context-bank configuration (36-bit IAS/OAS from ID2, TCR `0x0080351c`, TCR2 `0x00038011`, 4 KiB L1/L2/L3 tables, PTE nG/AP_UNPRIV/AF/Inner-Shareable/XNs, MAIR `0xf404ff44`), the 12-CE host/target tables, 64-bit CE descriptor builder, HTC service map/headers/codecs, WMI-TLV service-ready/ready/init/pdev/regdomain/channel/vdev/scan and scan/chan-info/mgmt-rx event parsers, and HTT version/rx-ring/frag-bank/aggr builders (`gta4l_wifi_*`).
- `package/Gta4lWifiMpss.c` (`gta4l-wifi=4`) allocates an 8 MiB contiguous WLAN DMA pool, maps only that pool at IOVA `0xa0000000+` through one unused stage-1 CB and one unused `SMR`/`S2CR` matching SID `0x1a0/0x1`, never enables `SCTLR.M = 0` bypass, restores the borrowed SMMU registers and frees the tables/pool on completion or failure, and polls CE0..CE11 on the existing W3 worker. It runs HTC READY/connect (`HTT`, `WMI`)/setup-complete, WMI SERVICE_READY/INIT/READY, HTT version/rings, the regulatory/channel/vdev/scan command sequence and a passive 2.4/5 GHz scan, logging only counts/channels/SNR/noise/band totals and never SSID/BSSID/MAC values. The runtime random MAC is local-admin and is not logged.
- `scripts/test-gta4l-wifi.py`, `scripts/test-gta4l-wifi-core.c` and `scripts/test-gta4l-wifi-adapter.c` pass 1,758 ASan/UBSan core checks and 913 adapter checks, including SMMU fault-mask/config/PTE assertions, SMMU restore, W4 event/credit/scan/SMMU paths and privacy log checks.

Still to add for W5:
- `package/Gta4lWifiNet.cpp`: `IO80211Controller` / `IONetworkController` / Apple80211 / `en0` / BPF adapter (`22H390` ABI).

### Stage W0 — Read-Only Firmware, Partition & `22H390` ABI Inventory (Host + 1 TWRP RO Pass)
- **Status:** Host portion and the SM-T505N read-only TWRP pass are complete and recorded in [wifi-w0-audit.md](wifi-w0-audit.md): SM-T505N `NON-HLOS` pins, exact `apnhlos`/`modem`/`super`/`persist` hashes and file inventories (including `modem.mdt`/`modem.b*`, MPSS `modemr.jsn`, the duplicate but differing `vendor` WLAN files, empty `persist` WLAN search, and stock `pd-mapper`/`tftp_server`/`rmt_storage` services), `modemuw.jsn`, partition dump hashes, `wifid` plist, partial 22H390 `IO80211` evidence, RPM XO correction, and host-tested `Gta4lWifiCore`. The SM-T500 delta and exact 22H390 struct sizes remain pending; no flash, write or reboot was performed.
- **Actions:**
  1. Read-only inspect `modem` (`p36`), `apnhlos` (`p42`), `persist` (`p37`), and `super/vendor` (`p73`) on `SM-T505N` (and `SM-T500` if available) to catalog exact paths, formats (FAT16/FAT32 vs ext4), and SHA-256 hashes of `modem.mdt`, `modem.b*`, and `bdwlan*` / `board-2.bin`.
  2. Check whether Samsung's SM6115 modem/vendor carries `modemuw.jsn` / `wlan_pd` service-registry JSON files or TFTP read files (`archlinux-on-gta4l` enables `rmtfs` + `tqftpserv`, not `pd-mapper` — verify which QMI services MPSS actually requests on SM6115 before writing `pd-mapper` or `tftp`).
  3. Extract `22H390` `com.apple.wifid.plist` and inspect `IO80211.framework` in the `22H390` dyld shared cache for `SIOCGA80211` / `SIOCSA80211` struct sizes and `/arm-io/wlan` matching rules.
- **Exit criterion:** Complete firmware/hash table (`SM-T505N` + `SM-T500` delta if any), confirmed necessity/non-necessity of `pd-mapper`/`tqftpserv`, and verified `22H390` `IO80211` struct layout table.

### Stage W1 — Read-Only SMEM / SMMU / TZ-PAS Probe (`gta4l-wifi=1`)
- **Status:** Implemented, host-verified (359 ASan/UBSan core checks; static read-only/18-only gate) and exercised on SM-T505N with the 18 diagnostic image (`0ff45741…`, kernel `9ccdea41…`, payload `7346febb…`, log generation 158). The probe logged `smmu-write=0 rpm-write=0 mpss-boot=0`, did not panic, and returned to TWRP. No W2+ side effects were present.
- **Actions:**
  1. Parse SMEM v12 `$TOC` (`0x46000000+0x200000`), inspecting **only** the global and APPS-MODEM (`0 <-> 1`) partitions (never touch protected ADSP/SLPI/CDSP partitions, matching Coachz `[S]`), plus SMP2P inbound item `435` and any pre-existing GLINK items `478..480`.
  2. Read-only scan `apps-smmu@0x0c600000` (`IDR0`, `IDR1`, all `SMR`/`S2CR` pairs) to find an unused SMR slot, an unused Context Bank, and confirm whether XBL/ABL left any existing match on SID `0x1a0`.
  3. Probe TrustZone SMC read-only (`qcom_scm_is_call_available` / `pas_supported(4)`).
- **Hardware result:**
  1. SMEM v12 `$TOC` is valid with 12 entries: global partition at `0x1000+0xbc000`, APPS<->MODEM partition at `0xdd000+0x7c000`. Only the bootloader-side GLINK descriptor (item `478`, `0x20` B) and AP TX FIFO (item `479`, `0x4000` B) are present; the descriptor is zeroed. GLINK RX FIFO (item `480`) and SMP2P inbound item `435` are absent/cold, as expected before MPSS is booted.
  2. Apps SMMU reports `SCR0=0x00250406`, `ID0=0x4c017e32` (50 SMRs), `ID1=0x50000030` (48 CBs, 4 KiB granule, 64 pages), `GFSR=0`/`GFSYNR0=0`. Five SMRs are valid, none matches SID `0x1a0`; the first free SMR is index 5 (`S2CR=0x200ff`, fault type) and the first free CB is index 4 of 48.
  3. EL1 `SMC` works and `IS_CALL_AVAIL` reports PIL `PAS_IS_SUPPORTED`, `PAS_AUTH_AND_RESET` and MP `SHM_BRIDGE_ENABLE` available. The direct `PAS_IS_SUPPORTED(4)` call (`0x42000207`) returned status 0 with result 0 (`supported=0`), so the literal `pas_supported(4) == 1` exit check is not yet satisfied even though TZ accepts the calls and advertises PIL auth/SHM-Bridge support.
- **Exit criterion:** SMEM `$TOC` is valid with a clean cold APPS<->MODEM state and free SMMU SMR/CB slots are identified. Before W2 `pas_auth_and_reset(4)`, resolve why `PAS_IS_SUPPORTED(4)` returns 0 on this TZ (confirm the query's resource-id/secure-call behavior or whether Samsung TZ leaves the query unimplemented while `PAS_AUTH_AND_RESET` works).

### Stage W2 — RPM-GLINK Power Votes + MPSS PAS Cold Boot (`gta4l-wifi=2`)
- **Status:** Implemented, host-verified (`python3 scripts/test-gta4l-wifi.py --require`) and exercised on SM-T505N with the 18 diagnostic image (BOOT `db1b5f02…`, kernel `38b32a61…`, payload `2f36e413…`, log generation 164, 235 blocks/68,675 B). The exit criterion is met: MPSS reported ready and handover.
- **Actions:**
  1. Implement `rpm-glink` (`0x045f0000`, `apcs_glb` ch `0`, SPI `194`) to issue active-state proxy votes (`XO` + `SM6115_VDDCX`) and the four WCN3990 PM6125 LDOA rails (`L8`, `L16`, `L17`, `L23`) if needed (check whether XBL retains `L23` cleanly).
  2. Implement read-only FAT/GPT reader (`Gta4lEmmcBlock` export, reusing touch firmware pattern) to load `modem.mdt` and `modem.b*` segments into `0x4ab00000..0x51400000` with pinned SHA-256 verification.
  3. Execute TZ PAS `init_image(4)` -> `mem_setup(4, 0x4ab00000, 0x6900000)` -> `auth_and_reset(4)` and initialize APPS outbound SMP2P item `428`.
- **Hardware result:**
  1. RPM-GLINK opened (`version=1/1 open-ack=1 remote-open=1 rcid=3`) and all 9 votes (`xo` active/sleep, `cx` SWEN+LEVEL416 active/sleep, LDOA `L8/L16/L17/L23` active) returned `result=1`. SMP2P outbound item `428` allocated at `0xe1070` with a 340-byte payload.
  2. The GPT found `modem` (`p36`, first sector 523008, last 893439, 189,661,184 B); FAT16 mounted; `modem.mdt` parsed as 29 loadable segments, 31 program headers, relocatable, span `0x6900000`, metadata 9,100 B. All 25 file-backed segments were read and pinned-SHA-256 verified; the 4 BSS-only segments were zeroed and the extra `modem.b00`/`modem.b01` pins matched.
  3. `pas-init(4)`, `pas-mem-setup(4, 0x4ab00000, 0x6900000)` and `pas-auth(4)` all returned SMC status 0 / result 0. The initial `pas-auth` attempt failed because the port capped SMCCC interrupted-session resumes at 16; raising the cap to 200,000 let the ~270 ms authentication finish. `PAS_IS_SUPPORTED(4)` still returns 0 but is not a gate in mainline PAS.
  4. SMP2P inbound item `435` changed from absent to `version=1 features=0x1 valid=2 slave=1 state=0x6` within ~100 ms, reporting both `ready=1` and `handover=1` with `fatal=0`. Final log: `done mode=2 rpm=1 smp2p=1 fw=1 pas=1 mpss=1`.
  5. W2 uses a cacheable `ml_io_map_unmappable(..., 2)` mapping for the 105 MiB modem window (the 8 MiB `io_submap` cannot hold it), double-buffered 64 KiB PIO reads so the ~50.3 MiB load completes in ~17 s, and a full D-cache clean before PAS. No protected partition, manifest or vroot changed; each boot returned to TWRP and staging was removed.
- **Exit criterion:** `smp2p-mpss` inbound (`435`) raises `ready` and `handover` without `err-fatal` or watchdog expiry (`SPI 307`).

### Stage W3 — GLINK + QRTR + RAM-Backed `rmtfs` + WLFW QMI (`gta4l-wifi=3`)
- **Status:** Implemented, host-verified and hardware-verified on SM-T505N. The exit criterion is met: WLFW returned `FW_READY` with chip/board IDs and entered mission mode cleanly, with no panic and a return to TWRP.
- **Actions:**
  1. Bring up `glink-mpss` (`IPCRTR`, `apcs_glb` ch `12`, SPI `68`, SMEM `478`/`479`/`480`) and QRTR v1 mux/routing.
  2. Allocate a 2 MiB contiguous `rmtfs` buffer below `0x80000000`, `hyp_assign` it to `VMID_MSS_MSA`, preload `fsg`/`modemst1`/`modemst2` read-only from eMMC, and serve QMI `rmtfs` service `14` (keeping any modem EFS writes strictly in RAM — never touch eMMC writes). Add minimal `tqftpserv`/`pd-mapper` only if W0/W2 logs show MPSS blocking on them.
  3. Handle WLFW (`0x45`) QMI handshake (`0x20..0x38`): `IND_REGISTER`, `CAP`, `MSA_INFO` (`0x51900000+0x100000`, skipping `hyp_assign` per `qcom,msa-fixed-perm`), `MSA_READY`, `BDF_DOWNLOAD` (`bdwlan`), `WLAN_CFG`, and `WLAN_MODE` (mission mode).
- **Hardware result:** With the 18 diagnostic image (`BOOT 155e542e`, kernel `30a67681`, payload `7796ac4c`, log generation 196, 371 blocks/125,455 B) flashed BOOT-only with full readback and protected-partition checks:
  1. GLINK opened (`version=1/1 open-ack=1 rcid=2 features=0x1 local=8 remote=16 reserved=2`), QRTR announced services `66`, `43`, `51`, `69` and `4099`, and `rmtfs` served 8/8 ops with `rd=3073 wr=0`. The adapter served the service-locator queries and TFTP directly (pinned `modemr.jsn`, `modemuw.jsn`, `wlanmdsp.mbn` 945 blocks/3,834,560 B, `bdwlan.bin`, plus the 8 pinned `modem_pr/mcfg/configs` files and bounded `/readwrite` scratch including `unlink|0`); no external `pd-mapper`/`tqftpserv` daemon is required.
  2. WLFW reported `registered fw-status=0x0`, `cap chip=0x150 family=0x4002 board=0x0`, BDF `segments=5 bytes=26328`, `fw-ready`, and `mission ok mode=0`. The post-mission 30 s service tail logged `wlfw=13/13/0 state=0x6` and no panic.
  3. Serving the pinned mcfg tree fixed the post-mission `mcfg_utils.c:419` modem crash: the modem requested `/readwrite/mcfg.tmp` (miss, 1-byte write, unlink), then `mbn_sw.dig` (32 B) and `mbn_sw.txt` (94 B) were served while `mbn_hw.dig`/`oem_sw.txt` misses were logged, and the system stayed up to TWRP return at 116.1 s. Protected partitions, manifest and vroots matched; staging was removed.
  4. Two adapter bugs found on the way were fixed: `gta4l_wifi_fat_mount()` now keeps a persistent block-I/O pointer in `wp_w2_state`, and FAT open handles the 10-component/74-character mcfg paths (limit 12 components, 128-byte buffer).
- **Exit criterion:** WLFW returns `FW_READY`, valid chip/board IDs, and enters mission mode cleanly.

### Stage W4 — Stage-1 SMMU + WCN3990 CE / HTC / WMI-TLV / HTT + Passive Scan (`gta4l-wifi=4`)
- **Status:** Implemented, host-verified and hardware-verified on SM-T505N. The exit criterion is met: HTC/WMI/HTT came up through the stage-1 SMMU, the passive scan completed across 38 channels with beacons on 2.4 GHz and 5 GHz, zero SMMU global/CB faults and zero `smp2p` fatal indications, and the tablet returned to TWRP.
- **Actions:**
  1. Allocate a 4–8 MiB WLAN DMA pool, build AArch64 4 KiB translation tables mapping **only** that pool into 32-bit IOVA `0xa0000000+`, and program the dedicated `qsmmu-v500` Context Bank (`CBAR` S1, `SCTLR.M = 1`) + `SMR`/`S2CR` for SID `0x1a0/0x1`. Do **not** enable `M = 0` bypass.
  2. Initialize `ce0..ce11` at `0x0c800000+0x240000` (start polled on dedicated worker thread, then attach SPIs `358..369`), HTC endpoint connection (`WMI_CONTROL`, `HTT_DATA`), WMI-TLV `SERVICE_READY` -> `INIT` -> `READY`, HTT RX ring setup, channel table (`eeprom_rd` regulatory), and one station vdev.
  3. Trigger a passive 2.4/5 GHz scan and log discovered BSSID counts/channels (without logging sensitive network credentials or personal SSIDs in repo docs).
- **Hardware result:** With the 18 diagnostic `gta4l-wifi=4` image (`BOOT 31b9ddb9…`, kernel `6f24a3ca…`, payload `c6e7d1fe…`, log generation 199, 397 blocks/126,906 B) flashed BOOT-only with full readback (post full p69 `f135e03b…`) and protected-partition checks:
  1. The borrowed apps SMMU slot 5 / context bank 4 was programmed with `CBAR=0x0001f300`, `CBA2R=1`, `TCR=0x0080351c`, `TCR2=0x00038011`, `TTBR0` at `0x00040000…`, `MAIR0=0xf404ff44`, `SMR=0x800101a0`, `S2CR=0x4`, `SCTLR=0x67` (the `S1_ASIDPNE` bit 12 reads 0 on this qsmmu-v500) and an 8 MiB pool at PA `0xa36e1000` mapped to IOVA `0xa0000000+`; the first 8 MiB-ceiling allocation used `2,780,096` bytes and reached `4,967,680` bytes with the 1023-buffer HTT RX ring. Two earlier iterations exposed the mismatch: the initial 39-bit TCR/40-bit `TCR2.PASIZE` configuration caused a WLAN firmware `NOCError`; matching the hardware 36-bit IAS/OAS (`ID2=0x00005111`) and Linux stage-1 PTE `nG`/`AP_UNPRIV` attributes resolved it without enabling bypass.
  2. CE0..CE11 started polled; HTC reported READY (`credits=2/1`, `size=2184`, `eps=22`, `ver=1`), connected `HTT` (`eid=1`, `max=2000`) and `WMI` (`eid=2`, `max=2040`), sent setup-complete, then received WMI SERVICE_READY (`fw=0x324affff`, ABI `0x1000000/1071`, `scan_ch=68`, `reorder=1`), sent INIT, received WMI READY (`status=0`), HTT version `3.96`, and sent the HTT frag/ring/aggr plus 7 pdev, regulatory-domain, channel-list and vdev-create commands.
  3. The passive scan started on 38 channels and completed (`events=115`, `channels=38`, last channel 5825 MHz, `bad=0`) with `mgmt=13 beacons=13 bss=12 band2=12 band5=1 best_snr=62 chaninfo=39 noise=-119..0 busy=36%`; link counters were CE `rx=190 tx=19 done=19 bad=0 polls=5145`, WMI events `174`, HTT messages `1`, drops `0`, and SMMU `GFSR=0`, `GFSYNR0=0` (the CB `FSR` `FORMAT` field read `0x400`, not a fault bit, and the fault-mask check stayed clear). `w4 final ok=1`, `done mode=4 rpm=1 smp2p=1 fw=1 pas=1 mpss=1 w3=1 w4=1`, `fatal=0`, no panic, and the tablet returned to TWRP. Protected partitions, manifest and vroots matched; staging was removed.
- **Exit criterion:** Passive scan receives valid 802.11 beacons across 2.4 GHz and 5 GHz with zero SMMU global/CB faults and zero `smp2p-wlan` crash indications.

### Stage W5 — iPadOS `en0`, Apple80211, DHCP & `wpa_supplicant` 2.12 (`gta4l-wifi=5`)
- **Hardware status (2026-12-21, `w5fix`, BOOT `2460d08e…`, payload `8e37feeb…`, kernel `8a517be6…`, log generations 203/204):** Wi-Fi MMIO mappings no longer use the fixed 8 MiB `io_submap`; `ml_io_map_unmappable(..., 7u)` plus cleanup unmaps fixed the `kmem_alloc` panic at ~89 s in the SPMI/buttons path. The tablet booted to SpringBoard and stayed up 600 s, auto-returned to TWRP at 669.4 s, and logged `/chosen` + `/arm-io/wlan` address properties, `IONetworkStack`/controller/interface publication, `en0` attachment, W4 scan (38 channels, 18 BSS, best SNR 63) and `wifid` Apple80211 requests (`kCardCaps`, `kPower`, `kSsid`, `kChannel`, `kRssi`). No scan/join request from `wifid` was observed yet, so DHCP and join remain open.
- **Host implementation status (2026-12-21, `w5net`, not yet booted):** the 22H390 prelink now includes the original `com.apple.iokit.IONetworkingFamily`, and `patches/xnu-11417/gta4l-wifi-network-family.patch` removes its `IONetworkStack` personality before `IOBSD` is published. `IO80211Interface` and `Gta4lNetworkStack` derive from the original `IONetworkInterface` / `IONetworkStack` with every original `IOService` override replaced; the configd user client is an original `IONetworkStackUserClient` instance whose `IOUserClient` override slots are taken from `Gta4lNetworkStackUserClient`. `scripts/record-gta4l-network-bindings.py` records 60 original bindings for the pinned kernelcache, and `scripts/build-gta4l-wifi.py` validates the compiled vtables, owned slots, original imports and binding archive. Apple80211 accepts the 900-byte 22H390 association request, returns the 19-byte `kCardCaps` bitmap and an empty `kChannelsInfo` list. Host gates (`test-gta4l-wifi.py --require`, `test-gta4l-boot-args.py --require`, porting-record check and all 16 preflight gates) pass on the `w5net` image (BOOT `110d1cde…`, AMFI kernel `5db1e917…`, payload `0a35722a…`); device boot and Settings toggle/scan/join verification remain pending.
- **InterfaceNamer/network-stack fix (2026-12-22, `w5if12`, BOOT `86f31589…`, AMFI kernel `caf15df9…`, payload `89698d26…`, log generation 221):** `patches/xnu-11417/gta4l-interface-namer.patch` overlays `InterfaceNamer.bundle/Info.plist` with `WaitStackTimeout=5` and `WaitQuietTimeout=10` (the 22H390 bundle has no executable; `configd` special-cases its built-in InterfaceNamer), `patches/xnu-11417/gta4l-union-one-volume.patch` reports `statfs` flags without `MNT_UNION` so libc `opendir` avoids the `openat_nocancel` syscall Protobox denies `configd`, and `patches/xnu-11417/gta4l-wifi-network-family.patch` skips the original `IONetworkingFamily` `IONetworkStack` personality in `IOCatalogue` on every add path while `Gta4lNetworkStack` grants `configd` via `NativeSandboxGrantProcess`. On SM-T505N the tablet booted with no panic, auto-returned to TWRP at 665.5 s, and log generation 221 (1278 blocks/525,586 B, 0 missing/torn) shows `GTA4L net: original IONetworkStack personality skipped` at 26.3 s, `configd` opening `Gta4lNetworkStack` at 173.8 s and `wifid` issuing Apple80211 requests from 175.9 s. `wifid` still holds the radio off until the first unlock after boot, so the Settings/Control Center toggle, scan, join and DHCP require a physical unlock.
- **W5 open-network hardware result (2026-12-22, `w5if12`, log generation 223, 1448 blocks/899,631 B, 0 missing/torn):** After the first physical unlock, `wifid` issued Apple80211 type 10 scan (5528 B), which ran two 38-channel W4 scans (115 events, 63 BSS, 2.4/5 GHz) and returned results via type 11; type 20 (900-byte layout) joined an open network at 2412 MHz, associated with AID 1 and posted events 9/2/3/4. `bpf` attached to `en0`, DHCP ACK (352 bytes, 10 options) assigned IPv4, and sustained TCP/HTTPS traffic reached 61,318 RX frames/88,148,259 B with 61,007 TX frames all acked at 633.8 s (link state 7, no key errors/bad/discard/full, no deauth or link loss), no panic, auto-return to TWRP at 672.0 s. WPA2/WPA3 password join remains untested because the on-screen keyboard does not appear in the Wi-Fi prompt or SpringBoard search.
- **W5 WPA2-Personal hardware result (2026-12-22, `w5rsn`, BOOT `97e0385c…`, AMFI kernel `56667009…`, payload `e912198a…`, log generation 231, 1742 blocks/675,033 B, 0 missing/torn):** The on-screen keyboard and Wi-Fi password prompt work after the `UIKitCore` keyboard geometry fix, and the RSN parser now rejects only PMF-required (`MFPR`, bit 6) while accepting PMF-capable-only (`MFPC`, bit 7). At 400.1 s Apple80211 type 20 (900-byte layout, 32-byte PMK, cipher 6) joined a WPA2-Personal network at 5220 MHz/80 MHz VHT (`rsn group 4 pairwise 10 akm 4 caps 408c`); authentication and association completed with AID 1, messages 1–4 of the four-way handshake completed (`keys in`), a 352-byte DHCP ACK arrived, and sustained HTTPS traffic reached 122,203 RX frames/182,590,803 B with 46,269 TX frames all acked by 634.3 s (link state 7, 0 key errors/bad/discard/full, no deauth or link loss). No panic and no `backboardd` alignment fault; auto-return to TWRP at 663.9 s. Mixed TKIP-group + CCMP-pairwise RSN parsing and TKIP group-key install fields are host-verified in the adapter tests but not needed for this AP.
- **W5b userspace `wpa_supplicant` 2.12 + `org.unixnu.wifi.control` hardware result (2026-12-22, `w5sup2`, BOOT `6bfb1049…`, AMFI kernel `617099c1…`, payload `9d5e41ca…`, log generation 233, 1814 blocks/783,001 B, 0 missing/torn):** Added portable `org.unixnu.wifi.control` wire codec and bounded single-client broker (`package/Gta4lWifiControl.{h,c}`), kernel control socket registration (`CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED`) and expanded `kCardCaps` (TKIP, WPA1, MFP capable/required, WPA3-SAE/SHA256) in `package/Gta4lWifiNet.cpp`, full WCN3990 supplicant SME backend in `package/Gta4lWifiMpss.c` (Open/SAE Commit+Confirm `auth_alg=3`, WPA1/WPA2/WPA3 IE forwarding, `WMI_TLV_PEER_PMF` `0x08000000`, TKIP/CCMP/BIP-CMAC-128 key handling, RFC 4493 AES-128-CMAC broadcast MMIE verification, SA Query Action forwarding, explicit `no_encrypt` EAPOL TX + HTT ACK status, and in-kernel WPA2 fallback when detached), and 18-only boot mount patch `patches/xnu-11417/gta4l-wifi-supplicant-mount.patch` (`NGPUADD2` unpack + `/System/Library/xpc` and `/usr/libexec` union mounts when `gta4l-wifi >= 5` and an addon is present). Built `unixnu-wpa_supplicant` 2.12 (`arm64-apple-ios18.0`, 4K ad-hoc signed, `libSystem.B.dylib`-only), merged `org.unixnu.wifi.supplicant` into 22H390 `launchd.plist` (608 → 609 jobs, `libxpc`-verified, 4K detach-signed `.sig`), and appended both CDHashes to the 22H390 trust bundle. Initial `w5sup1` boot (`gen 232`) unpacked and mounted cleanly (`GTA4L-WIFI-SUPP: files=4 written=4 xpc=5/0 bin=5/0`) but AMFI enforced Launch Constraints against both `/usr/libexec/unixnu-wpa_supplicant` (`c[8]p[1]m[1]e[6]`) and Safari's WebKit extensions (`c[1]p[1]m[1]e[4]`). Adding `--kernel-arg no-lc=1` in `w5sup2` lifted both: `unixnu-wpa_supplicant` attached (`session=1`, `INFO ok gen=1` at 162.9 s), drove the full WPA2-CCMP + TKIP-group join in 0.48 s (`auth` -> `assoc pw=000fac04 grp=000fac02 akm=000fac02 wpa=2 pmf=0` -> AID 8 -> PTK CCMP 16 B + GTK TKIP 32 B -> `port authorized` at 401.59 s), received 316-byte DHCP ACK, and carried 4,681 RX frames (4,869,156 B, 0 bad) and 3,746 TX frames (3,746 acked, 0 noack/discard) with Safari WebKit Networking/WebContent active and auto-return to TWRP at 627.9 s. (Safari web tiles render blank white until Adreno Metal GPU support is added, since `com.apple.WebKit.GPU` has no Metal device.) Live WPA3-SAE / PMF-required AP verification remains open for a WPA3-capable test AP.
- **17.7.11 static backport (2026-12-22, host-only, no device testing):** `scripts/record-gta4l-network-bindings.py` records both pinned kernelcaches (21H461 `f18b4df8…`, 22H390 `6cbf58bc…`, 60 bindings each) with identical IONetworkingFamily class shapes; `scripts/build-gta4l-wifi.py` selects `network-original-21H461-bindings.S`/`.json` for 21H461 and the 22H390 files otherwise, and compiles the 21H461 archive (`6b1e2f85…`). The base 17 profile adds `com.apple.iokit.IONetworkingFamily` to prelink roots, `build-gta4l-wifi.py` to kernel archives and `libGta4lWifi.a` to `gta4l_defconfig`; `patches/xnu/series` applies the shared probe hook plus `patches/xnu-10063/gta4l-wifi-supplicant-mount.patch`, `gta4l-interface-namer.patch` (21H461 InterfaceNamer plist fields, `WaitStackTimeout=5`/`WaitQuietTimeout=10`) and `gta4l-wifi-network-family.patch`, and `gta4l-union-statfs-fsid.patch` hides `MNT_UNION`. On 17 the InterfaceNamer overlay and supplicant union mounts run only for `gta4l-wifi >= 5`; the in-kernel WPA2 fallback works without the userspace addon. The 21H461 `unixnu-wpa_supplicant`/merged `launchd.plist`/appended trust addon is not built in this static backport (the 21H461 OS launchd cache is not a pinned local input). Rebuilt 17 kernel `73b85c97…`, 80 MiB payload `bc7674b0…`, boot.img `21ebbe36…` (85,700,608 B < 96 MiB BOOT), panic cave moved to `0xfffffff00743c050` (0x56a bytes spare); host gates pass, no tablet flash/boot/reboot.
- **W5a (Open network + OS plumbing):**
  1. Add `com.apple.iokit.IONetworkingFamily` to `board.toml` prelink roots, add `/arm-io/wlan` and `/chosen/mac-address-wifi0` in ADT, and link `Gta4lWifiNet.cpp` behind `nw_wifi_*`.
  2. Verify `en0` attaches, `wifid` discovers the `IO80211Controller` (`Infrastructure`), Settings → Wi-Fi lists scanned networks, open-network join (`PE_PEER_ASSOC` + `VDEV_UP`) succeeds, `bpf_attach` delivers DHCP offer/ack, and `curl`/Safari loads HTTP/HTTPS.
- **W5b (WPA2/WPA3-SAE via `wpa_supplicant` 2.12):**
  1. Integrate `wpa_supplicant` 2.12 in userspace (matching `UniXNU/Ath12kWifi` `/usr/libexec/unixnu-wpa_supplicant` + Data-backed overlay + trust cache) over a clean `org.unixnu.wifi.control`-style kernel broker so 4-way handshake, replay protection, GTK rekey, PMF, and WPA3-SAE are handled cleanly without custom crypto.
  2. Implement 184-byte event-39 LQM/RSSI updates and clean interface reset/disassociate behavior (system suspend stays disabled via `sleep-disabled = 1`).
- **Exit criterion:** Toggle Wi-Fi, Settings → Wi-Fi scan, WPA2-PSK/WPA3-SAE join, DHCPv4/DNS, sustained HTTPS traffic, and clean autonomous return to TWRP.

---

## 7. Safety, Privacy & Verification Rules

- **Flashing & partitions (`docs/flashing.md`):** BOOT-only flashes with SHA-256 readback and protected-region checks. **Never** write to `RECOVERY`, `EFS`, `sec_efs`, `modem`, `apnhlos`, `fsg`, `fsc`, `modemst1`, `modemst2`, `persist`, or `misc`.
- **Forbidden hardware accesses:** Never read TCSR `0x003d3000`. Never touch non-WLAN SMMU streams or enable `SCTLR.M = 0` bypass on SID `0x1a0`. Never dereference ADSP/SLPI/CDSP SMEM partitions.
- **Build & baseline invariants:** Preserve `gta4l-cpufreq=1`, monitor `BOOT` `96 MiB` (`100,663,296 B`) and `owned_memory_size` (`0x7c000000`) headroom, and recompute `entry_probe_panic_cave` if layout shifts (the 21H461 IONetworkingFamily prelink and W5 archive moved the 17 cave from `0xfffffff0074365a8` to `0xfffffff00743c050`).
- **Privacy (`docs/flashing.md` Rule 6):** Never commit local paths, IP addresses, device serials, MAC addresses (even spoofed hardware reads), SSIDs, or Wi-Fi passphrases/PSKs.
- **Host test gate (required before every device test):**
  - Unit tests (`scripts/test-gta4l-wifi.py`, ASan/UBSan) covering SMEM v12 bounds/partition guards, SMP2P bitfields, RPM-GLINK packet serialization, GLINK/QRTR/QMI wire framing, WLFW TLV parser/state machine, SMMU stage-1 PTE builder, firmware SHA-256 pinning, and `22H390` `IO80211` `static_assert` layouts.

---

## 8. Unresolved Questions (`[U]`) to Close in W0–W2

1. SM-T500 (`gta4lwifi`) delta: `SM-T505N` is resolved (`apnhlos` holds `bdwlan*`/`wlanmdsp.mbn`/`modemuw.jsn`; `modem` holds `modem.mdt`/`modem.b*`/`modemr.jsn`; `vendor` carries a different `wlanmdsp.mbn`/`bdwlan.bin` copy), while whether `SM-T500` differs in BDF selection or firmware remains `[U]`.
2. Whether Samsung's SM6115 TrustZone accepts `pas_init_image(4)` and `hyp_assign` from XNU EL1 without extra SHMBridge setup (recall Clang/DXE `ShmBridgeDxeLA` in Mu-Silicium `[S]`).
3. Resolved in W3 hardware runs: SM6115 MPSS needs `rmtfs`, service-locator replies and TFTP service (including the `modem_pr/mcfg/configs` tree), all served directly by the adapter; no external `pd-mapper`/`tqftpserv` daemon is required.
4. Whether XBL/ABL leaves any of `L8`/`L16`/`L17`/`L23` already enabled/configured at XNU entry, and exact `uv`/`ma` vote tolerances accepted by RPM.
5. Exact `22H390` `IO80211.framework` ioctl struct sizes (`assoc_request`, `scan_result`) and `com.apple.wifid.plist` launch/matching keys.
6. Final `BOOT` image and `owned_memory_size` budget once `com.apple.iokit.IONetworkingFamily` and the Wi-Fi module are prelinked alongside USB/display/touch.
