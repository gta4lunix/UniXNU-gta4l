# IOS-26-Hot Wi-Fi reference (WCN3990 on SM8150)

Status: host-only read of the pinned sources and of the gta4l stock device
tree `[S]`. No code was imported, built or run, and nothing here was measured
on this board `[S]`. This is a design reference for a future gta4l Wi-Fi port;
the porting record's network area is still `planned` `[S]`.

Markers: `[S]` read in the pinned source, `[C]` conclusion from that source,
`[U]` unverified or not applicable to this board.

## 1. Source identity

| Item | Value |
| --- | --- |
| Repository | `https://github.com/nithinyadavamaraboina-online/IOS-26-Hot` |
| Pinned commit | `d249939b9c36380afaee1a76cf167aeee8347475` (2026-11-01) |
| Directory | `phone/wifi/` (36 files: `wland.c`, `radio.c` 68 KB, `wlfw.c`, `glink.c`, `qrtr_mux.c`, `qmi.c`, `rmtfs.c`, `pdmapper.c`, `servreg.c`, `tftp.c`, `smem.c`, `scm.c`, `pmem.c`, `ipnet.c`, `bridge.c`, `flamewlan.h`) |
| Kernel side | `xnu/patches-26/0123-flame-en0-apple80211-wifid-over-wland.patch` (`flame_sta.c`, `flame_wlan.c`, `redwood_sta.c`, `redwood_net.c`, `redwood_apple80211.c`) |
| License | `LICENSE`: MIT, "Copyright (c) 2026 dipa-studio" `[S]` |
| Targets | Realme X2 Pro (RMX1931) and Pixel 4 (`flame`), SM8150, iOS 26.5.2 on `xnu-12377.121.6` `[S]` |

`radio.c` describes itself as a port of ios-topaz's TopazModem patches, which
in turn follow Linux ath10k (`snoc.c`, `ce.c`, `htc.c`, `wmi-tlv.c`,
`htt.c`); `wlfw.c` follows ath10k `qmi.c` `[S]`. How much text derives from
Linux is not established, so the provenance is unclear even though the
repository is MIT `[U]`. Treat it as a behavioral reference only.

## 2. What it does

A userland daemon, `wland`, brings the radio up and a kernel shim publishes
`en0` `[S]`:

1. Power votes, PAS boot of the modem through SCM, SMP2P.
2. GLINK over SMEM, QRTR (with a multi-client `qrtr_mux`), rmtfs, pd-mapper
   and service registry, then QMI to the WLFW service (`0x45`): host caps, MSA
   memory, MSA ready, capabilities, board-data download, WLAN config with the
   copy-engine tables, mission mode.
3. `radio.c`: copy engines (polled, no interrupts), HTC, WMI-TLV
   SERVICE_READY/INIT/READY, HTT, a station vdev, scans; join and WPA2/WPA3
   handled in userland with CommonCrypto.
4. `/dev/wlan` (`flamewlan.h`): one message per read/write — `SCAN`, `JOIN`,
   `LEAVE`, `TX` from the kernel; `HELLO`, `BSS`, `SCAN_DONE`, `JOIN_DONE`,
   `LINK`, `RX` from `wland`. The kernel station turns that into `en0` and
   Apple80211 so wifid and Settings → Wi-Fi work `[S]`.

The README reports active 2.4/5 GHz scanning, WPA2/WPA3 and native Settings
integration; none of that is verifiable from here `[U]`.

## 3. Why this board is relevant

The gta4l stock device tree (`boot.dtb`, byte-identical to Mu-Silicium
`Resources/DTBs/gta4l.dtb`, SHA-256 `e2ae2d67…`) describes the same
architecture `[S]`:

| Item | SM8150 in `phone/wifi` | gta4l stock DT |
| --- | --- | --- |
| WLAN node | WCN3990, ath10k-snoc style | `qcom,icnss@C800000`, `compatible = "qcom,icnss"`; `bt_wcn3990` (`qca,wcn3990`) `[S]` |
| WLAN register base | copy engines at `0x18800000 + 0x240000` | `membase 0x0c800000` size `0x800000`; `smmu_iova_ipa 0xb0000000` `[S]` |
| Copy-engine interrupts | polled | 12 SPIs `0x166..0x171` (358–369), level high `[S]` |
| Apps SMMU | `0x15000000`, WLAN stream `0x640`/mask 1 | `apps-smmu@0xc600000` (`qcom,qsmmu-v500`); WLAN stream `0x1a0`/mask 1; IOVA pool `0xa0000000`+`0x10000000` `[S]` |
| MSA region | `0x9b000000`, 1.5 MiB | `wlan_msa_region@51900000`, 1 MiB, no-map `[S]` |
| Modem | PAS boot | `qcom,mss@6080000`, `pas-id 4`, firmware `modem`, region `0x4ab00000`+`0x6900000` `[S]` |
| Modem transport | GLINK over SMEM, `IPCRTR` | `qcom,glink` edge `mpss` (`remote-pid 1`) with `IPCRTR` `[S]` |
| Power votes | RPMh ARC/BCM via cmd-db, AOP QMP | `rpm-glink` (`qcom,glink-rpm`): RPM, not RPMh (`docs/rpm-power-interface.md`) `[S]` |
| Supplies | — | `vdd-cx-mx`, `vdd-1.8-xo`, `vdd-1.3-rfa`, `vdd-3.3-ch0` `[S]` |

The QMI/WLFW, QRTR, rmtfs/pd-mapper and WMI-TLV layers are therefore the same
problem on gta4l `[C]`; the power, SMMU, address and memory layers all differ.

## 4. Reusable patterns

Design references only `[S]`.

- **The bring-up order** in `wland up`: modem PAS boot → SMP2P → GLINK/QRTR →
  rmtfs + pd-mapper + servreg → WLFW handshake → copy engines → HTC → WMI
  READY → passive scan before anything transmits `[S]`. A first gta4l
  milestone can stop at "WMI READY + passive scan heard N beacons", which
  needs no association and no keys `[C]`.
- **The `/dev/wlan` split.** A small, explicit message set between the radio
  owner and the kernel station keeps the IO80211/Apple80211 surface separate
  from the Qualcomm stack `[S]`. On gta4l the radio owner should be a kernel
  driver, but the same boundary would let the station side be developed and
  tested against a fake radio `[C]`.
- **The WLFW message list** in `wlfw.c` (IDs `0x20..0x38`, host caps, MSA
  info/ready, BDF download, WLAN config, mission mode) is a compact checklist
  of what the WLAN firmware expects `[S]`.

## 5. What must not be copied

- **`/dev/pmem`.** Everything runs through a kernel device that gives userland
  arbitrary physical reads and writes, page allocation and raw SMC calls, and
  `radio.c` switches SMMU translation off for the WLAN stream so the radio can
  DMA anywhere `[S]`. A gta4l port must keep the radio in a kernel driver and
  map its DMA through the apps SMMU (stream `0x1a0`) `[C]`.
- **SM8150 constants**: RPMh/cmd-db/BCM/AOP-QMP votes, `0x18800000`,
  `0x15000000`, stream `0x640`, MSA `0x9b000000`, the SMP2P item numbers and
  every RMX1931 path `[S]`.
- **Firmware and identity**: RMX1931/flame board-data names and the fixed MAC
  `02:50:49:58:45:4c`; gta4l needs its own `bdwlan`, modem images and MAC
  `[S]`.
- Any code, until the Linux-derivation question is settled `[U]`.

## 6. Open questions for gta4l

- Whether Samsung's TrustZone accepts a modem PAS boot requested from XNU, and
  with which firmware images from the stock partitions `[U]`.
- Whether the WLAN firmware on SM6115 sits behind a `wlan_pd` protection
  domain on the modem, as `pdmapper.c` handles on SM8150 `[U]`.
- RPM resource names and levels for the four WLAN supplies; `docs/rpm-power-interface.md`
  covers the transport, not these resources `[U]`.
- Whether the copy-engine layout inside `membase` matches the SM8150 offset
  `0x240000` `[U]`.

## 7. Reuse decision

Reference only; no integration. When network work starts:

1. Inventory the remaining inputs (firmware files, RPM resources, SMP2P
   entries) from the stock device tree and partitions.
2. Plan a kernel-resident radio with SMMU-mapped DMA; use the `wland` order
   and the WLFW checklist as the bring-up script.
3. Keep a `/dev/wlan`-style boundary between the radio and the Apple80211
   station.

## 8. Credit

The Wi-Fi port is the IOS-26-Hot/ios-sweet work (MIT, "Copyright (c) 2026
dipa-studio"), building on ios-topaz and Linux ath10k behavior. This document
records only what may be reusable for gta4l and what must not be copied, at
the pinned commit.
