# Rootless jailbreak image (18.7.12)

The 22H390 build can stage a rootless Procursus environment together with
Sileo and TrollStore Lite. The host builder is
`scripts/build-gta4l-jailbreak.py`; the kernel side is the 18-series patch
`patches/xnu-11417/gta4l-jailbreak-addon.patch`.

## Inputs and output

Pinned public inputs live in the ignored `out/gta4l/jb-18/inputs/` directory
(or the existing Sileo input under `out/gta4l/apps-18/inputs/`):

| Input | Pin |
| --- | --- |
| Procursus rootless bootstrap 1900 | SHA-256 `8354c3aa…a9cb`, 20,772,810 B |
| Sileo 2.5.1 `iphoneos-arm64` | SHA-256 `8e3c90e5…7bc97a`, 2,909,972 B |
| TrollStore Lite 2.1.1 `iphoneos-arm64` | SHA-256 `61ffce07…7b33`, 212,938 B |
| ldid `v2.1.5-procursus7-new` | SHA-256 `b6aa4018…f52a`, 2,630,205 B |

The builder verifies each pin, trims non-essential bootstrap paths
(`usr/share/locale`, `man`, `dict`, `zoneinfo`, `info`, `vim`, `emacs`,
`autoconf`/`automake`/`aclocal`, and `zsh`), and writes:

- `out/gta4l/jb-18/jb.addon` — one `NGPUADD3` addon containing the
  `/private/var/jb` tree, Sileo and TrollStore Lite under both
  `/private/var/jb/Applications` and `staged/` (for the existing
  `/private/var/staged_system_apps` -> `/Applications` overlay), ldid, the
  Sileo dpkg registration, and any `--extra-addon` `NGPUADD2` inputs (GPU
  addon and Wi-Fi supplicant addon).
- `out/gta4l/jb-18/jb-trust.bundle` — the pinned original 22H390 trust
  modules plus one module with the highest-ranked CodeDirectory CDHash of
  every arm64 Mach-O in the bootstrap, Sileo, TrollStore Lite, ldid and the
  merged extra addons.
- `out/gta4l/jb-18/report.json` — input pins, entry counts, addon/trust sizes
  and added CDHashes.

The bootstrap `giveMeRoot` is staged `04755`, `/var/jb/var/mobile` is
`501:501`, and all bootstrap symlinks are preserved by `NGPUADD3`.

The builder also patches the TrollStore Lite main binary: the
`bl _chineseWifiFixup` at file offset `0x4580` is NOPed (the unsupported
CoreTelephony policy call hung the full TrollStore in Gen151), the ad-hoc
CodeDirectory page hash for that page is recomputed, and the new CDHash is
the one added to the trust bundle.

## Kernel installation

`NGPUADD3` keeps the existing `addons/`, `daemons/`, `wallpaper/`, `xpc/`
and `wifi-bin/` routes to `/private/var/ngpu`; `jb/` routes to
`/private/var/jb` and `staged/` routes to `/private/var/staged_system_apps`.
Directories, regular files and symlinks carry mode/uid/gid. The first
successful install writes `/private/var/db/.gta4l-jb-18-v1`, so later boots
and the second Wi-Fi addon install skip the tree. The patch also sets the
SpringBoard `SBShowNonDefaultSystemApps` preference once (the bounded binary
plist mutator is carried from the Gen150 work) and the staged-apps marker is
bumped to `gta4l-apps-18-ls-v8` so LaunchServices rescans the new app set.

## Build example

```sh
python3 -B scripts/build-gta4l-jailbreak.py \
  --extra-addon out/gta4l/gpu-addon/gpu.gpuaddon \
  --extra-addon out/gta4l/wifi-supplicant-22H390/wifi-supplicant.gpuaddon
```

Use the generated `jb.addon` as `--gpu-addon` and `jb-trust.bundle` as
`--owner-trust-cache`. The combined addon is 34,500,832 B, so the 18.7.12
payload override sets `size_mib = 94`; the BOOT partition allows 94.27 MiB at
the observed boot-image overhead. The resulting `jb1` boot image is
100,380,672 B (24,507 blocks), leaving 282,624 B inside the 100,663,296-byte
BOOT partition. The 17.7.11 profile keeps 80 MiB.

## Status

The `jb1` image (kernel `4d15ab85…`, AMFI kernel `c3bffa83…`, payload
`ab239044…` 98,566,144 B, BOOT `887e05ad…` 100,380,672 B) passed 20/20 host
gates and was written BOOT-only with full readback (`post full p69 a9e1e633…`,
tail/protected/EFS/vroots/RECOVERY unchanged, staging removed); the tablet was
left in TWRP without booting it. Remaining validation requires the owner boot:
first-boot install timing (~103 MB of files into Data), Sileo opening with its
bundled libzstd/liblzma, TrollStore Lite launch with the patched main binary,
and Sileo `giveMeRoot` setuid behavior on the Data mount.
