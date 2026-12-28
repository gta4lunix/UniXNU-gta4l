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
`autoconf`/`automake`/`aclocal`, `zsh`, `doc`, `terminfo`, `include`,
`bash-completion`, `examples`, `polkit`, `sudo`, `vi`/`ex`, bash and the
duplicate Sileo/TrollStore Lite trees), and writes:

- `out/gta4l/jb-18/jb.addon` — one `NGPUADD3` addon containing the
  `/private/var/jb` tree, real Sileo and TrollStore Lite copies under
  `staged/` (for the existing `/private/var/staged_system_apps` ->
  `/Applications` overlay) with `/private/var/jb/Applications` symlinks to
  them, ldid, the Sileo dpkg registration, and any `--extra-addon` `NGPUADD2`
  inputs (GPU addon and Wi-Fi supplicant addon).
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
`--owner-trust-cache`. The payload stays at 80 MiB: the ramdisk loads at
`0x41000000` and 80 MiB ends exactly at the SMEM reservation `0x46000000`.
A larger payload overlaps SMEM and Samsung ABL enters Download Mode instead of
booting (the `jb1` 94 MiB image, 100,380,672 B, was rejected before UEFI and
never produced a log generation). The builder trims the bootstrap so the
combined addon fits the existing 80 MiB payload.

## Status

The `jb1` 94 MiB image (BOOT `887e05ad…`) passed the host gates but was
rejected by Samsung ABL on boot and entered Download Mode because the ramdisk
overlapped SMEM; it never reached UEFI/XNU. The 80 MiB `jb2` rebuild keeps the
jailbreak addon inside the 80 MiB payload: `jb.addon` is now 25,017,024 B
(SHA-256 `bad4e00a…`, 1,096 entries), `jb-trust.bundle` 77,464 B
(`24a16700…`), payload `9c84e300…` (83,886,080 B, 507,904 B FAT free), BOOT
`3e441268…` (85,700,608 B) with kernel `4d15ab85…`/AMFI `c3bffa83…`; 20/20
host gates passed. jb2 was flashed BOOT-only, but its boot stopped before XNU:
DarwinBoot.c accepted only the NGPUADD2 addon magic and returned
`EFI_COMPROMISED_DATA` for NGPUADD3 after drawing the splash, returning to the
UniXNU menu with no new log generation (the log window stayed at 460/gpu219).

The fix accepts both NGPUADD2 and NGPUADD3 in `drivers/DarwinBoot` (local
commit `de2c117`), rebuilds `SILICIUM_UEFI.fd` (SHA-256 `4db774f8…`,
BootShim+FD `0c387300…`), and repacks the unchanged payload into jb3 BOOT
`519eced8…`. jb3 booted through XNU (log generation 461, 598 blocks/182,503 B,
0 missing/torn) and reached launchd, then panicked at 200 s because the merged
`xpc/launchd.plist` CDHash `edd27bc4…` was not in the trust bundle; `GTA4L-JB`
also reported 32/77 symlinks created then 45 failures `err=2` because
`native_jb_addon_symlink` passed the target and destination in reversed
`symlink_args` fields.

jb4 fixes both: the builder adds detached `.sig` CodeDirectory CDHashes to the
trust bundle (`jb-trust.bundle` 77,488 B `dbe51a4c…`), and the kernel patch
passes the target as `symlink_args.path` and destination as `.link` (kernel
input `adf2ccb8…`, AMFI kernel `80e1c8b4…`). The addon is unchanged
(25,017,024 B `bad4e00a…`); payload `c0e549d0…` (83,886,080 B, 507,904 B FAT
free), BOOT `71fc2ea4…` (85,700,608 B, rebuilt firmware embedded); 21/21 host
gates passed including the boot-chain check. jb4 was flashed BOOT-only with
full readback (pre full p69 `d263abce…`/jb3 519eced8 -> post full p69
`99d74a3c…`, image region `71fc2ea4…`, tail `38f3660c…`,
protected/EFS/vroots/RECOVERY unchanged); the tablet is left in TWRP, not
booted. Remaining validation requires the owner boot: first-boot install
timing, Sileo opening with its bundled libzstd/liblzma, TrollStore Lite launch
with the patched main binary, and Sileo `giveMeRoot` setuid behavior on the
Data mount.
