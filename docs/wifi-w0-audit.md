# gta4l WCN3990 Wi-Fi W0 audit

Status: W0 host inventory, protocol core and the SM-T505N read-only device
inventory are complete; the SM-T500 delta and runtime 22H390 ABI checks remain
pending. The tablet was left in TWRP. No device, boot image, firmware, partition
or build configuration was modified; no flash, write or reboot was performed.

Sources: the SM-T505N `NON-HLOS` firmware extract, the pinned local read-only
partition dumps, the 22H390 `com.apple.wifid.plist`, the 22H390 dyld shared
cache `IO80211` image, the pinned Linux gta4l source tree (constants and wire
formats only), Trogdor-ipadOS BSD-2-Clause protocol headers (behavioral
reference), and the gta4l pmaports firmware recipe. No private identifiers,
home paths, MAC addresses, SSIDs or credentials are recorded here.

## 1. Firmware pins (SM-T505N extract)

The extracted `NON-HLOS` image contains 245 files. The WLAN-relevant entries
are `wlanmdsp.mbn`, 37 `bdwlan*` files (all 26,328 bytes; 32 distinct hashes
because several names share content; note the count includes the stem
`bdwlan.bin`) and `modemuw.jsn`. This extract has no `modem.mdt` or `modem.b*`;
the device read-only pass found those in the `modem` partition (section 2.2).

Pinned in `package/Gta4lWifiCore.h`:

| File | Bytes | SHA-256 |
| --- | ---: | --- |
| `wlanmdsp.mbn` | 3,834,560 | `aa262bdc483997a0865041e191220e28de770ae07b9af15e491458c8acc8649d` |
| `bdwlan.bin` | 26,328 | `a18a7fce954ca5b4e7758a4853844d1bdc48e9dbec793c54356e4667c44834e8` |
| `modemuw.jsn` | 713 | `e75d94b61df3e86c5b3f7a976d93f726cb85f2b897a8ea80a0924b9bb9c1a3bf` |

`bdwlan.bin` is the initial W3 download candidate. The firmware may select
one of the other `bdwlan.*` variants from the board id returned by WLFW
`CAP`/service registry; the selected file must be confirmed before enabling a
download. All variant hashes are recorded in the appendix so an SM-T500 delta
can be compared later.

`modemuw.jsn` (`1.1.1`): `sr_domain` `soc=msm`, `domain=modem`,
`subdomain=wlan_pd`, `qmi_instance_id=180`; `sr_provider` services
`kernel/elf_loader`, `tms/servreg`, `wlan/fw`. This confirms the WLFW service
lives in the `wlan_pd` protection domain. It does not yet prove whether MPSS
needs `pd-mapper`/servreg or only `rmtfs` + `tqftpserv`; the pmaports gta4l
`rproc` dependency lists `rmtfs` and `tqftpserv` and no `pd-mapper`, so device
logs must decide.

### 1.1 Partition dump hashes

Read-only local SM-T505N dumps were hashed and left untouched:

| Partition | Bytes | SHA-256 |
| --- | ---: | --- |
| `fsg` | 14,221,312 | `dfd4e1edc7c0be8e62c5af24c51df87244aaf721fb30907ef05cd3d8ab261f68` |
| `fsc` | 3,407,872 | `fc77dda0e6e0aaf12128f8c7749f5b934cf0574a024b08db8ea774fd3ca36900` |
| `modemst1` | 4,194,304 | `2ab1cff69dd6473bea7569b1ee7091fbc7fb6f9f75c1b4c9f11c9aaa650c5dfc` |
| `modemst2` | 4,194,304 | `75c933d0cebaae38cf35f722413a09d7d500af5691c0a1b4fcdb45cf0d301240` |
| `persist` | 33,554,432 | `8a79aa3f1b9b2441fd4dcb1b424da79866a30a9332163d76e9371ae2e14b20bb` |

`persist` is ext4. Its top-level directories (`coresight`, `sensors`, `data`,
`time`, `secnvm`, `iar_db`, `display`, `vpp`, `hvdcp_opti`, `rfs`,
`hlos_rfs`) and the full 331-entry recursive walk (section 2.4) contain no
Wi-Fi, BDF or modem files.

## 2. SM-T505N read-only device inventory (TWRP)

Read-only access used TWRP `adb shell` against `/dev/block/by-name/...` and
the TWRP-mounted `apnhlos` vfat view. Only directory listings, `dd` reads of
partition data, `sha256sum` and host-side `mtools`/`debugfs`/LP parsing were
used. The tablet stayed in TWRP.

| Partition / image | GPT | Format | Bytes | SHA-256 |
| --- | --- | --- | ---: | --- |
| `apnhlos` | `p42` | FAT16 | 100,663,296 | `272af3e4c24bfe100c43ba2c1038e604147ab3df71ae78de8e8ecd37cece1314` |
| `modem` | `p36` | FAT16 | 189,661,184 | `26c5c0f7e278a8ebeb6ed3109058459280b14ae05b6498179563cc346a722898` |
| `super` | `p73` | Android LP metadata | 5,754,585,088 | `39ed121f81aa0f69b809b3d658d2a98cbb429d2842bf32372dfc6ff6bf673ce6` |
| `persist` | `p37` | ext4 | 33,554,432 | `8a79aa3f1b9b2441fd4dcb1b424da79866a30a9332163d76e9371ae2e14b20bb` |

The device `fsg`, `fsc`, `modemst1` and `modemst2` hashes equal the local dump
hashes in section 1.1.

### 2.1 `apnhlos` (p42)

FAT16 contains `/image` (245 files) and `/verinfo` (two directory entries,
both shown as `ver_info.txt` by TWRP, 1,060 and 1,064 B). All 245 `/image`
hashes match the SM-T505N `NON-HLOS` extract byte for byte. The WLAN firmware
is under `/image`: all 37 `bdwlan*` variants, `wlanmdsp.mbn` (3,834,560 B) and
`modemuw.jsn` (713 B). The 37 `bdwlan*` hashes also match the core pin table.
There is no `modem.mdt` or `modem.b*` here.

### 2.2 `modem` (p36)

FAT16 `/image` holds `modem.mdt`, 27 `modem.b*` segments, `modemr.jsn` and
`qdsp6m.qdb` (30 files), plus the `modem_pr/mcfg` configuration tree (8 small
files); it has no WLAN or `bdwlan` files. `modemr.jsn` names `root_pd` with providers
`tms/servreg` and `gps/gps_service`; `modemuw.jsn` in `apnhlos` names
`wlan_pd`. The MPSS firmware segment hashes are:

| File | Bytes | SHA-256 |
| --- | ---: | --- |
| `modem.mdt` | 9100 | `b757752d74b2e4ec01e3c9044b26b69706b1814fe114b08ba365f7c508bfde00` |
| `modem.b00` | 1044 | `ebb476fa43d4a59653ae6d70d83ac9cdfb184ea9025cd4c1eab11ad4f507d3a5` |
| `modem.b01` | 8056 | `f8f900dd22841565ebe9af03d007eb88d91a5c62d218f613953fd6dbea8fad97` |
| `modem.b02` | 10544 | `f25fd3ec6935abd20d61de998332ae12df488cbc4fd600772695d1d92875e472` |
| `modem.b03` | 8456 | `6a413640a01b2bffcd53336424cc9cf7069aad982412a6a667b02b5c2574def1` |
| `modem.b04` | 302860 | `2c8d7ad2d0c38c284460e70c0bdeb11df451a42f87843e96d0fc26810057ed72` |
| `modem.b05` | 72120 | `a15819bb3109c785b8f014c193ad15c91074ea207bc5032e45903d69a1a9da8e` |
| `modem.b06` | 4108 | `91066980bddf616fc71b14316bda9e820308daa289755f3b979e354b8d7acd03` |
| `modem.b07` | 37012 | `7d8e93ed9dc2a2d58e0cb81d44dc88c2932261627808de34d461e3a9b2647ebe` |
| `modem.b08` | 323668 | `836129840089610f98c11f08c69ac7326c4cfbbe5061fe40919bad4d561d3b93` |
| `modem.b09` | 1603956 | `59109fc3a48fe6ca4dbb7b0b14d371438879d6c6b38d19d6968ae0f318f480fd` |
| `modem.b10` | 655360 | `c220ce05dd36be11dfbc027094875dc434fa8d322113ea1ce2bd83584e226b9d` |
| `modem.b11` | 1344 | `03606489c50d80f6027190f288f168970012ebc41fedffdea50cd7bb4fee5427` |
| `modem.b12` | 1916752 | `c9b60664934754b59c46f57d98adbf51776757b86274670e94764a88e6e89334` |
| `modem.b14` | 284 | `287f90f8a37b61c01c15f4440ab7b9470191769e5fb921fcb37a2eed95848bc7` |
| `modem.b15` | 639424 | `7df87553c368735bd3b7a1964426fabaabc5ab8892b963335be99282b9c8bf0f` |
| `modem.b16` | 397584 | `1eb8ecd1a7a73f72187d84b24416012087b821072c42f529d684b44622b87766` |
| `modem.b17` | 2932665 | `e1289fd6b224b1da70b8a289a8b9381ebc4dc48909e134edb4bb31382468b4cc` |
| `modem.b18` | 2951468 | `4d85bccfe0934597160d62bc8698e997c6dedf7f1de22f9ae8c4e7d23bdef295` |
| `modem.b21` | 82688 | `3c206591550fc17cbb561071fcb8fe13dbd5b198edf6a286b328c9660eed0d34` |
| `modem.b22` | 28991552 | `c16ec3c8ae10f8b1fe29de6283e7103c1367925969da799395d96a0294351ad0` |
| `modem.b23` | 10653632 | `dc2fa93916d1080a90fdcd9561a933a6df8b16f56326283c9730f19dc81c7119` |
| `modem.b24` | 568751 | `5f74a0c8411641788dff157d97aee88188038a95e5ea7362f35bb6320a085629` |
| `modem.b25` | 45 | `c7438e584f36ef4acd33e1806373ebee5cf123a0785dafb5ef466aa384445169` |
| `modem.b26` | 472392 | `ed19d9dcf918afe93588ad8e017e9d9221df6531a6d90de5bc6c3e0edc5838b7` |
| `modem.b27` | 72932 | `4825afabe564f95f72755b75774ee3ecf9fec45ad552a4a1340df5efda735407` |
| `modem.b28` | 4984 | `1fa22fbce7045cdd6716fe596f768eadd2b239f20112ffb601c477edefd37874` |
| `modem.b29` | 176 | `235f8c7fbac89aa44a4472b333880c7c8d791f800731f8ab2c019cad8e432575` |
| `modemr.jsn` | 562 | `d9fb1cfc1804923699b971d0e04d858103ec71ff528d9fd151e4725e0f354eb7` |
| `qdsp6m.qdb` | 5207192 | `6bc00d5eafea430215d51810a8e8efbb892d8fde2c94990f330bd5e3fa3ced5e` |

The `modem_pr/mcfg/configs` tree is served to the modem through TFTP under
`/readonly/firmware/image/modem_pr/...`; these eight files are pinned read-only
from the modem FAT:

| File | Bytes | SHA-256 |
| --- | ---: | --- |
| `modem_pr/mcfg/configs/mcfg_hw/mbn_hw.txt` | 0 | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig` | 32 | `9446ce0fc2237e7f3b846b6bf1aec7c9b37db6ff468d399a5d916a5f120daf44` |
| `modem_pr/mcfg/configs/mcfg_sw/mbn_sw.txt` | 94 | `6eccd37a128e46e9b080eb05e853cd348982cae4ffad4b2dbab4a564a104760d` |
| `modem_pr/mcfg/configs/mcfg_sw/oem_ato.txt` | 0 | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.mbn` | 15532 | `bf9a23262784a44e8a5c33b5800cf9ee3d69e18aa0179143158341e45236e2d2` |
| `modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.uns` | 15532 | `0d74f63f12a0873b2b558d4d37af6888e4628c718fda3ad6e02122074354bd1e` |
| `modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.mbn` | 15524 | `d849d965a8d390f78c6dff0f209a90c17a8856e24d66f5c928cbeb470c13addd` |
| `modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.uns` | 15524 | `334c160afffb190b4bdad29011a67ca75795d36a4260590685d082279cf73f74` |

### 2.3 `super` (p73) and `vendor`

The linear-layout metadata has geometry magic `0x616c4467`, header magic
`0x414c5030`, 65,536-byte metadata slots (2 slots), 4,096-byte logical blocks
and four logical partitions with 512-byte sectors:

| Logical partition | Start sector | Sectors | Bytes |
| --- | ---: | ---: | ---: |
| `system` | 2048 | 6,974,552 | 3,570,970,624 |
| `vendor` | 7,163,904 | 1,507,976 | 772,083,712 |
| `product` | 8,755,200 | 2,094,096 | 1,072,177,152 |
| `odm` | 11,016,192 | 8,496 | 4,349,952 |

The `vendor` ext4 image has SHA-256
`130cd4ab02424297ebcf1bad16f1477bf09a53c3ddd07a650d26e8c511466607`.
Its `/firmware` tree contains a second copy of the WLAN firmware and config;
`/firmware-modem`, `/firmware_mnt` and `/bt_firmware` are empty:

| Path in `vendor` | Bytes | SHA-256 | Note |
| --- | ---: | --- | --- |
| `/firmware/wlanmdsp.mbn` | 3,831,852 | `0dcc81e896960c316fd4e2181f80eef92aafb35ac36b88b48df58ddcd0a0725f` | differs from `apnhlos`/extract `wlanmdsp.mbn`; not yet pinned or selected |
| `/firmware/wlan/qca_cld/bdwlan.bin` | 26,328 | `2cd01a6d5972049868fc89ce5032bb5c1cfeec2c6cea1cecc282e387c71b1a66` | differs from `apnhlos` `bdwlan.bin`; not yet pinned or selected |
| `/firmware/wlan/qca_cld/WCNSS_qcom_cfg.ini` | 13,337 | `fc4c11cea35fb4e437d4ac774166d83079f7014bc96c5b3daac67d13f970f549` | stock WLAN ini; not copied into the repository |
| `/firmware/wlan/qca_cld/regdb.bin` | 19,348 | `964c361efc96db7b251d3f6355f5a933d969e71dd7a7565a685fbbfdafb8f83f` | regulatory database |
| `/firmware/wlan/qca_cld/grippower.info` | 415 | `5bac7d86b09db4801fa829870de7b0548112e5be16023a7aa41cfe9ab648054c` | grip power table |

Two vendor symlinks resolve outside `vendor`:
`/firmware/wlanmdsp.otaupdate` -> `/data/vendor/firmware/wlanmdsp.mbn` and
`/firmware/wlan/qca_cld/wlan_mac.bin` -> `/mnt/vendor/persist/wlan_mac.bin`
(the target was absent from the current `persist` contents). The two different
`wlanmdsp.mbn`/`bdwlan.bin` copies make runtime selection a W2/W3 check; the
initial W3 candidate remains the `apnhlos` set already pinned against the
`NON-HLOS` extract.

### 2.4 `persist` (p37) and stock service evidence

`persist` is ext4 and matches the earlier local dump hash. A host `debugfs`
walk of all 331 entries in the matching local dump found no path containing
`wifi`, `wlan`, `bdf`, `modem`, `jsn` or `calib`; no contents are recorded.

Stock `vendor` includes `/bin/pd-mapper` (25,320 B), `/bin/tftp_server`
(110,384 B) and `/bin/rmt_storage` (46,840 B). Its init files declare
`vendor.rmt_storage` and `vendor.tftp_server`, and the vendor image contains
`service vendor.pd_mapper /vendor/bin/pd-mapper`. `pd-mapper`,
`tftp_server` and `rmt_storage` are therefore part of the stock Android MPSS
support set; W3 should plan to provide equivalent servreg/PD mapping and
TFTP/rmtfs services unless W2 logs prove MPSS does not wait for them.

## 3. Firmware source and packing evidence

The pmaports `device-samsung-gta4l/gta4l-firmware-import` script reads the FAT
`apnhlos` and `modem` partitions through mtools without mounting them, and
copies `wlanmdsp`, `bdwlan` and `modem*.jsn` files. The
`firmware-samsung-gta4l` `radio` package installs `modem*.jsn` and
`wlanmdsp.mbn` under `/lib/firmware/qcom/sm6115/Samsung/gta4l/`. This matches
the W0 extraction and supports a read-only FAT/GPT reader for the kernel path.
Section 2 establishes the SM-T505N layout (`apnhlos` WLAN firmware, `modem`
MPSS firmware, `super/vendor` duplicate WLAN files); the SM-T500 delta remains
`[U]`.

## 4. 22H390 `wifid` and `IO80211` ABI evidence

`com.apple.wifid.plist` has `Program=/usr/sbin/wifid`, `RunAtLoad=1`,
`KeepAlive=1`, `Disabled=0`, `POSIXSpawnType=Interactive`, and
`_LimitLoadToDeviceTree=["wlan","marconi-wifi"]`. The 22H390 ADT must export a
`/arm-io/wlan` node matching one of those names for launchd to start `wifid`.

Static inspection of the 22H390 `IO80211.framework` image in the dyld shared
cache found:

- `SIOCSA80211` `0x802869c8` referenced in the IO80211 user-client path.
- `_addScanResultToList` reads `ssid_length` at `scan_result+0x60`, `ssid` at
  `+0x61` and `flags` at `+0x88`, matching the legacy 1164-byte/24A446
  scan-result layout.
- The accepted `assoc_request` sizes/layouts (592 vs 656 bytes) and runtime
  `assoc_result`/`link_event` checks are not yet confirmed in 22H390 `[U]`;
  they need a `wifid`/ioctl trace on the device before W5.

## 5. Power/protocol corrections from W0

- **RPM XO proxy:** mainline SM6115 maps `RPM_SMD_XO_CLK_SRC` to `bi_tcxo`,
  which is `QCOM_SMD_RPM_MISC_CLK` (`0x306b6c63`), id `0`, key
  `QCOM_RPM_SMD_KEY_ENABLE` (`0x62616e45`), value `1` (the branch handoff
  votes active and sleep). `QCOM_SMD_RPM_CLK_BUF_A` (`0x616b6c63`) is for
  other branch clock sources, not the XO source. `docs/wifi-bringup-plan.md`
  is corrected to match.
- **SMP2P inbound item 435:** magic `$SMP` (`0x504d5324`), version 1/2,
  24-bit features, `local_pid=MODEM(1)`, `remote_pid=APPS(0)`, 16 entries of
  `{u8 name[16], le32 value}`; `slave-kernel` is the MPSS state entry.
- **SMEM v12:** only the global (`0xfffe/0xfffe`) and APPS<->MODEM (`0/1`)
  partitions are parsed; protected processor partitions are skipped without
  reading their headers or payloads. Uncached entries grow up to
  `offset_free_uncached`; cached entries grow down from the partition end to
  `offset_free_cached`.
- **QMI/WLFW:** TLV headers are `{u8 tag, le16 len}`; array counts use 1 byte
  when the protocol data-length element is `u8` (WLAN_CFG) and 2 bytes when it
  is `u16` (BDF data). Top-level QMI strings have no length prefix; nested
  strings have a 1-byte length prefix for the WCN3990 sizes. This matches the
  Linux `qmi_wlfw_v01` element tables and `qmi_encdec.c` encoding.

## 6. Implemented host core and pending W0 items

`package/Gta4lWifiCore.{h,c}` is a pure-C, no-allocation, no-kernel-header
model of SMEM v12 restricted partition/item parsing, SMP2P inbound parsing,
RPM-GLINK serialization, GLINK/QRTR/QMI framing, WLFW request builders and
state machine, `qsmmu-v500` stage-1 page-table building, SHA-256 and the three
firmware pins. `scripts/test-gta4l-wifi-core.c` runs it under ASan/UBSan with
byte-exact wire tests, malformed-input checks and a deterministic fuzz sweep.
`scripts/test-gta4l-wifi.py` compiles and runs that suite and checks the pin
manifest against this audit. `scripts/inventory-gta4l-wifi-firmware.py` is the
read-only host inventory helper for later SM-T500 or device dumps.

Pending W0 completion items:

1. SM-T500 (`gta4lwifi`) delta: no SM-T500 device or dump was available; its
   `apnhlos`/`modem`/`super`/`persist` pins and any BDF difference remain `[U]`.
2. Runtime 22H390 `IO80211` struct sizes (`assoc_request`, `assoc_result`,
   `link_event`) and `wifid` launch evidence with a `/arm-io/wlan` node.
3. Confirm the selected `bdwlan*` variant and whether the runtime path uses
   the `apnhlos` firmware set or the different `vendor` `wlanmdsp.mbn`/
   `bdwlan.bin` copies (W2/W3 logs).
4. W1 read-only SMEM/SMMU/TZ-PAS probe ran on SM-T505N with the 18
   diagnostic image and is recorded in [wifi-bringup-plan.md](wifi-bringup-plan.md)
   stage W1: valid SMEM v12 `$TOC`, cold GLINK/SMP2P state, free SMMU SMR 5/CB 4
   with no SID `0x1a0` match, and working EL1 SMC with PIL auth/SHM-Bridge
   availability. The direct `PAS_IS_SUPPORTED(4)` query still returns 0, but
   W2 proved TZ accepts `pas_init_image(4)`, `pas_mem_setup(4, 0x4ab00000,
   0x6900000)` and `pas_auth_and_reset(4)` (status 0/result 0), matching
   mainline PAS which does not gate on `pas_supported`.

## Appendix: `bdwlan*` hashes in the SM-T505N extract

Every entry is 26,328 bytes.

| File | Bytes | SHA-256 |
| --- | ---: | --- |
| `bdwlan.102` | 26328 | `a73fa517a50b8437eca95b157f17d981d718ee04503ccadd2e63bb8b67ac8c98` |
| `bdwlan.104` | 26328 | `07dbb61452da817aeef4086b84893718dafb2ba3b5fbdcd4788302c086127f9c` |
| `bdwlan.105` | 26328 | `bd9fa4f46eada1b2b9f3c1a55a781c0b7c4d53cd7d3dd5d1252ef9c597b67437` |
| `bdwlan.106` | 26328 | `2d40d79a1c1fd6190db8bd7c54d8437d768afa3ec1ba3632eb5beb20c8fbaca8` |
| `bdwlan.107` | 26328 | `0f809ddf89d3db7dd2a62e036620e9e205b37e99bad386f63e74b53aa688edee` |
| `bdwlan.108` | 26328 | `5f9332bd716279d51f788458d39b69cefb2d1480cd6ae1df0576fec6b364c574` |
| `bdwlan.109` | 26328 | `0f809ddf89d3db7dd2a62e036620e9e205b37e99bad386f63e74b53aa688edee` |
| `bdwlan.10e` | 26328 | `4a811cec63da81a1cad376225c084a296e8b43f37a5fc0b475bd70f92dd47f21` |
| `bdwlan.10f` | 26328 | `4e83c6fec99769a85874c30f0648842e6fab1a848ebbcc1c2dfbdd14e48ab16b` |
| `bdwlan.111` | 26328 | `fd19c1a4439ab5f5a26e54ac68f0b15ddd54997f847d902dc9d10a778de0e2c0` |
| `bdwlan.202` | 26328 | `3cf39d960952d2ff79bba63acc6cd1a79d73e1505a0fd1163f28e5faf94217c5` |
| `bdwlan.203` | 26328 | `6c4297bbe754a57547540d91aafbbf377da3b660ec1efac4aca05753dca0ff07` |
| `bdwlan.204` | 26328 | `67b1eec5d252dffa65737b80f4b55a3a53967af9bfc30ed865e286d2d5393f1a` |
| `bdwlan.206` | 26328 | `4942cf948c58ffcd2a07dc9cefedbbcffbbeb5ff03550e9c32c61c925a86f839` |
| `bdwlan.b04` | 26328 | `a3c5b39c896366d6098835b5b883049555077160c1b93d15392d654c2aff45bf` |
| `bdwlan.b07` | 26328 | `a7977952226a134806ef7bc983f0d051928f196228aadd7a684b168997a32c5c` |
| `bdwlan.b09` | 26328 | `3ccfe3bd6d04f59347852f318a6e87a8d698eb05b6171bb4dffebe1a11cdc98e` |
| `bdwlan.b0a` | 26328 | `279d7df911cb539cf072244bdf4e9cb17d91b94fde64e81044c4d79fa7147458` |
| `bdwlan.b0b` | 26328 | `8317f6d04fc2458e49e3119708771cdb8b477f8c2ce9252b78195197fd1f364c` |
| `bdwlan.b0d` | 26328 | `d1c2b37e2dce923ccb67e7447b1d0a01904e2154570775f2448542a854a3d337` |
| `bdwlan.b0e` | 26328 | `85683cdb4cfc906a743c1d0fdc0255567b4f7c5f315b59d1a943d161f0ca7b14` |
| `bdwlan.b0f` | 26328 | `c71341dad163be8af19f8da53d62f981920a1a4a91a77219de2146e3ce960325` |
| `bdwlan.b14` | 26328 | `d8135c905b249a2f9624eed60ae61a85cfc27e25426ef983ea1f2964c5f0d315` |
| `bdwlan.b15` | 26328 | `475cda6b4a7930faddd5d57d894c07b532ece32127edfc23fae075e67393ea92` |
| `bdwlan.b30` | 26328 | `a7977952226a134806ef7bc983f0d051928f196228aadd7a684b168997a32c5c` |
| `bdwlan.b31` | 26328 | `d1c2b37e2dce923ccb67e7447b1d0a01904e2154570775f2448542a854a3d337` |
| `bdwlan.b32` | 26328 | `85683cdb4cfc906a743c1d0fdc0255567b4f7c5f315b59d1a943d161f0ca7b14` |
| `bdwlan.b33` | 26328 | `595ff9e3432798c64b5b712fd8698b2ce88461936c28337a8bdaba888937fdfd` |
| `bdwlan.b34` | 26328 | `f0d80314f084c7f1a1923211ce8a3f30bd1b03aa259f39a261e6198e07353f5f` |
| `bdwlan.b35` | 26328 | `d76e0f09003b5112563c3bbe3e1af75366d2c4241dbd2f7e59018d3f5fded261` |
| `bdwlan.b36` | 26328 | `12c738f0393672ccfa2acf0d5ee5d80f4d7e868cb1238f003fd563362e009e6e` |
| `bdwlan.b37` | 26328 | `93c6e9f50ec6d3dd3acc88921911dbc68a80aa7a581df28062cba59ca3afb6a2` |
| `bdwlan.b38` | 26328 | `a78d1dd5617ecde2fb2706e4edf57fefda2730c54c066552cb8d2639876ecfae` |
| `bdwlan.bin` | 26328 | `a18a7fce954ca5b4e7758a4853844d1bdc48e9dbec793c54356e4667c44834e8` |
| `bdwlant.202` | 26328 | `61864fa4bb98681bb30f33a1da302a18fccea37d1b02387b0ec0f2cbb2b4c50d` |
| `bdwlanu.202` | 26328 | `3cf39d960952d2ff79bba63acc6cd1a79d73e1505a0fd1163f28e5faf94217c5` |
| `bdwlanu.206` | 26328 | `c8a2e0c617cbe72e3741231dd7e66fce7a1d41f074177bf61ac6f9f10537a63c` |
