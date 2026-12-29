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
| Procursus `libkrw0-tfp0` 1.1.1-2 | SHA-256 `be27d936…f15ec80`, 3,924 B |
| ElleKit 1.2 `iphoneos-arm64` | SHA-256 `e21dc91b…b1f43906dc`, 331,444 B |
| PreferenceLoader 2.2.8 `iphoneos-arm64` | SHA-256 `a22e3a24…c756c2046671dd`, 19,180 B |

The builder also seeds the Procursus virtual packages that
`prep_bootstrap.sh` would install through `/var/jb/usr/libexec/firmware`
(`firmware`, `cy+os.ios`, `cy+cpu.arm64`, `cy+model.ipad`,
`cy+kernel.darwin`), installs `libkrw0-tfp0` so `libkrw0`'s
`libkrw0-plugin` dependency is satisfied in dpkg status, and installs
ElleKit 1.2 (providing `mobilesubstrate (= 99)` and
`org.coolstar.libhooker (= 1.6.9)`) thinned to its `arm64` slice (leaving
its arm64 code signature and CDHash unchanged while staying within the
80 MiB payload budget), along with `/var/jb/bin/bash -> /var/jb/usr/bin/dash`
symlinks for tweak maintainer scripts and a `501:501`
`/var/jb/var/mobile/Library/Preferences` directory.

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
successful install writes a versioned marker under `/private/var/db/` (now
`.gta4l-jb-18-v5`), so later boots skip the tree until the marker is bumped
for a new addon. The patch also sets the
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
booted.

jb4 was then booted by the owner: the SpringBoard UI came up and TrollStore
Lite opened, but Sileo aborted on startup. The jb4 log (generation 462, slot
0, 2,237 blocks/655,178 B, 0 missing/torn) records at 668.8 s `System Policy:
Sileo(454) deny(1) file-map-executable
/private/var/jb/usr/lib/liblzma.5.dylib` (and the same for
`libzstd.1.5.5.dylib`), followed by `gta4l abort: Sileo[454] ... Library not
loaded: @rpath/libzstd.1.dylib`. The rootless bootstrap lies outside the
stock 18 executable allow list and the Data mount is nosuid, so System
Policy/Sandbox denied mapping its dylibs and would drop giveMeRoot's setuid
bit.

jb5 adds `patches/xnu-11417/gta4l-jailbreak-sandbox.patch` to both `series-18`
and `series-18-core` after the addon patch. `mac_vnode_is_jailbreak_path`
recognises vnodes under `/private/var/jb`; `mac_file_check_mmap` and
`mac_vnode_check_exec` skip only the `Sandbox` MAC policy for that subtree
(AMFI and other policies still run), matching the rootless
`com.apple.sandbox.executable` extension; and `exec_check_permissions` honors
VSUID/VSGID under `MNT_NOSUID` for `/private/var/jb`,
`/private/var/staged_system_apps` and `/Applications`. The addon
(`bad4e00a…`) and trust bundle (`dbe51a4c…`) are unchanged; kernel input
`52eeb7dd…`, AMFI kernel `828bb3a0…`, payload `e8c5158a…` (83,886,080 B,
507,904 B FAT free), BOOT `4e60e5f3…` (85,700,608 B); 21/21 host gates passed
including the boot-chain check. jb5 was flashed BOOT-only with full readback
(pre full p69 `99d74a3c…`/jb4 `71fc2ea4…` -> post full p69 `88d2e4f9…`, image
region `4e60e5f3…`, tail `38f3660c…`, protected/EFS/vroots/RECOVERY
unchanged, battery 100%); the tablet is left in TWRP, not booted. Remaining
validation requires the owner boot: Sileo opening with the `/private/var/jb`
liblzma/libzstd libraries, Sileo `giveMeRoot` setuid/root behavior, TrollStore
Lite launch with the patched main binary, and Sileo package operations.

The owner booted jb5: Sileo opened to the Packages tab with installed packages
and updates, but updating packages failed with `An unknown error occurred. The
folder "apt.procurs.us_dists_1900_main_binary-iphoneos-arm64_Packages" doesn't
exist.` Sileo decides the bootstrap from marker files: with `.procursus_strapped`
but no `.installed_dopamine`/`.installed_fugu15max`, its `Jailbreak.bootstrap`
falls back to `other_strap`, so `CommandPath.rm`/`mkdir`/`chmod`/`mv`/`cp` use
`/bin/...` (absent on iPadOS 18) instead of `/var/jb/usr/bin/...`.
`DependencyResolverAccelerator` therefore never creates
`/var/jb/var/lib/apt/sileolists`, and its write to
`sileolists/apt.procurs.us_dists_1900_main_binary-iphoneos-arm64_Packages`
fails with that folder error.

jb6 makes the builder emit `/var/jb/.installed_dopamine` (0644, root:root) so
Sileo selects the Procursus rootless bootstrap paths. Addon
`e9043d99…` (25,017,096 B, 1,097 entries), trust `dbe51a4c…` unchanged, kernel
input `52eeb7dd…`, AMFI `828bb3a0…`, payload `c9c318a1…` (83,886,080 B,
507,904 B FAT free), BOOT `17ce6f42…` (85,700,608 B); 21/21 host gates passed.
jb6 was flashed BOOT-only with full readback (pre full p69
`88d2e4f9…`/jb5 `4e60e5f3…` -> post full p69 `c4d236ab…`, image region
`17ce6f42…`, tail `38f3660c…`, protected/EFS/vroots/RECOVERY unchanged,
battery 90% Charging); the tablet is left in TWRP, not booted.

The owner booted jb6 and got the same update error. Cause: the kernel's
first-boot marker `/private/var/db/.gta4l-jb-18-v1` already existed from
jb3/jb4, so `native_gpu_addon_install_v3` skipped every `jb/` and `staged/`
entry and never installed `.installed_dopamine`; the jb6 addon change never
reached the device. jb7 bumps `native_jb_addon_marker` to
`/private/var/db/.gta4l-jb-18-v2` so the next boot re-installs the 1,097
addon entries (addon `e9043d99…` unchanged, trust `dbe51a4c…` unchanged).
Kernel input `7057c9d8…`, AMFI `f1506be0…`, payload `f5a35efe…` (83,886,080
B, 507,904 B FAT free), BOOT `a20790aa…` (85,700,608 B); 21/21 host gates
passed. jb7 was flashed BOOT-only with full readback (pre full p69
`c4d236ab…`/jb6 `17ce6f42…` -> post full p69 `c5880d6d…`, image region
`a20790aa…`, tail `38f3660c…`, protected/EFS/vroots/RECOVERY unchanged,
battery 83% Charging); the tablet is left in TWRP, not booted.

The owner booted jb7 and got the same Sileo folder error. The jb7 log
(generation 465, 1,846 blocks/714,144 B, 0 missing/torn) shows `GTA4L-JB
entries=1086 files=834 dirs=175 links=77 failed=0`, confirming the v2
reinstall and `.installed_dopamine` install. Read-only TWRP inspection of
Data and the unified trace then found the real failure: Sileo runs as UID
501 and requests persona 99 with UID/GID 0 for privileged helpers, but XNU's
`spawn_validate_persona` rejects zero credentials from non-root callers with
`EPERM`; Sileo ignores the failed spawns and `/var/jb/var/lib/apt/sileolists`
is never created. `patches/xnu-11417/gta4l-jailbreak-persona.patch` allows
the zero UID/GID persona only when the caller also holds
`com.apple.private.spawn-subsystem-root` (Sileo does).

jb8 also carries the Files/persona subagent's
`patches/xnu-11417/gta4l-persona-data.patch` (before launchd, idempotently
creates `PersonaVolumes`, `keybags`, `keybags/backup` 0:0 0755 and repairs
`mobile/tmp` 501:501 0755, preserving keys/manifests), since the seed lacks
those provisioning dirs and Files/fileproviderd had no default persona.
Kernel input `58854896…`, AMFI `9e8ee9a6…`, addon `e9043d99…` and trust
`dbe51a4c…` unchanged, payload `bd2e2545…` (83,886,080 B, 507,904 B FAT
free), BOOT `590e9ddc…` (85,700,608 B); 21/21 host gates plus
`test-gta4l-persona-data.py` passed. jb8 was flashed BOOT-only with full
readback (pre full p69 `c5880d6d…`/jb7 `a20790aa…` -> post full p69
`dc436f07…`, image region `590e9ddc…`, tail `38f3660c…`,
protected/EFS/vroots/RECOVERY unchanged, battery 87% -> 88% Charging); the
tablet is left in TWRP, not booted. Next: owner boot, check
`GTA4L-PERSONA-DATA: ok=4 ... failed=0`, then test Sileo package updates and
Files/picker access.

jb8 booted with `GTA4L-PERSONA-DATA: ok=4 changed=2 failed=0`, but Files
still missed FileProvider/DocumentManager app groups and Sileo still failed.
Astra found Data still declared ephemeral in the payload ADT
(`/chosen/ephemeral-storage = 1`), so `usermanagerd --init` and `keybagd
--init` return early with `DEVICE HAS EPHEMERAL DATA VOLUME, SKIP INIT`;
no system/default persona exists (launchd records `kpersona_find_by_type`
`ESRCH`), and persona 99 is absent for Sileo's root-persona spawn. jb9 sets
`persistent_data = true` on the 18.7.12 payload ADT (no ephemeral property)
and adds the explicit `gta4l-key-fixture=1` boot arg for the unencrypted
AppleKeyStoreState stand-in on persistent Data; 17.x behavior and the
key-store refusal boundary are unchanged. Kernel input `252db861…`, AMFI
`a592c3a9…`, addon `e9043d99…` and trust `dbe51a4c…` unchanged, payload
`453853ba…` (83,886,080 B, 507,904 B FAT free), BOOT `20284bc4…`
(85,700,608 B); payload ADT checked free of `ephemeral-storage` and carrying
`gta4l-key-fixture=1`; 21/21 gates plus the persona-data/boot-arg/pairing
gates passed. jb9 was flashed BOOT-only with full readback (pre full p69
`dc436f07…`/jb8 `590e9ddc…` -> post full p69 `cf8ca9c3…`, image region
`20284bc4…`, tail `38f3660c…`, protected/EFS/vroots/RECOVERY unchanged,
battery 86% Charging); tablet left in TWRP, not booted. Next boot should
create `keybags/usersession.kb`/`persona.kb`, `keybagd_init.log` and
`usermanagerd_init.log`; a keybagd fatality can request recovery if system
bag loading fails.

jb9 booted without keybagd fatality: both keybag manifests were created
(usersession 1,020 B, persona 1,514 B), usermanagerd created personas
(system 99/199, mobile 100/200/1000/0), and Sileo's root helpers ran as UID
0. Files' LocalStorage provider registered and its app-group containers now
resolve under persona 1000; RecentsAvocado still looks up
`group.com.apple.DocumentManager` under SYSTEM_PROXY persona 200 (separate
mismatch). Sileo's error changed to permission denied saving in
`sileolists`: `chown -R mobile:mobile` fails because the bootstrap omits
`/var/jb/etc/pwd.db` and `spwd.db` (builder skipped `prep_bootstrap.sh`, so
`pwd_mkdb` never ran). jb10 adds an owner LaunchDaemon
`org.unixnu.gta4l-pwd-mkdb` running `/var/jb/usr/sbin/pwd_mkdb -p
/var/jb/etc/master.passwd` to the merged launchd cache and re-signs its
detached CodeDirectory; the trust bundle carries the new cache CDHash. Addon
`15e6ba4d…` (24,991,120 B, 1,097 entries), trust `2814cb5a…` (77,488 B),
kernel input `252db861…`/AMFI `a592c3a9…` unchanged, payload `63711bfe…`
(83,886,080 B, 507,904 B FAT free), BOOT `a1cf240f…` (85,700,608 B); 21/21
host gates plus jailbreak builder tests passed. jb10 was flashed BOOT-only
with full readback (pre full p69 `cf8ca9c3…`/jb9 `20284bc4…` -> post full
p69 `3f5bc111…`, image region `a1cf240f…`, tail `38f3660c…`,
protected/EFS/vroots/RECOVERY unchanged, battery 88% -> 89% Charging);
tablet left in TWRP, not booted. Next boot should create `pwd.db`/`spwd.db`
before Sileo launch; then test Sileo updates and Files local browsing.

jb10 booted to Sileo's Update sheet with dependency errors instead of the
sileolists permission error: `libkrw0` ("Depends libkrw0-plugin"),
`org.coolstar.sileo`, `shshd` and `snaputil` (missing `firmware`/`cy+`
virtual packages). Procursus already provides the plugin via `libkrw0-tfp0`;
the bootstrap builder had skipped `prep_bootstrap.sh`, so neither the
firmware helper virtual packages nor a plugin provider reached dpkg status.
jb11 seeds the `firmware`/`cy+` virtual packages in host-built dpkg status
and installs pinned `libkrw0-tfp0` 1.1.1-2 (provides `libkrw0-plugin`, its
dylib CDHash added to trust); static status/Packages checking reports zero
missing dependencies. Addon `07872827…` (24,995,280 B, 1,107 entries), trust
`6d223bf0…` (77,512 B), kernel input `252db861…`/AMFI `a592c3a9…` unchanged,
payload `ffcef05c…` (83,886,080 B, 507,904 B FAT free), BOOT `5f65f391…`
(85,700,608 B); 21/21 host gates passed. jb11 was flashed BOOT-only with full
readback (pre full p69 `3f5bc111…`/jb10 `a1cf240f…` -> post full p69
`5e461640…`, image region `5f65f391…`, tail `38f3660c…`,
protected/EFS/vroots/RECOVERY unchanged, battery 90% Charging); tablet left
in TWRP, not booted. Next boot test: Sileo updates should resolve without
missing-dependency errors, then install/update and Files local browsing.

jb11 booted with the same Sileo dependency errors (`libkrw0` depends
`libkrw0-plugin`; Sileo, snaputil and shshd depend `firmware`/`swift`).
Cause: the first-boot marker `/private/var/db/.gta4l-jb-18-v2` still existed,
so the kernel skipped every `jb/` entry in the new addon; only the non-`jb/`
`xpc/launchd.plist` pwd_mkdb job had applied. jb12 bumps the marker to
`/private/var/db/.gta4l-jb-18-v3` so the jb11 addon (virtual packages,
`libkrw0-tfp0`, pwd_mkdb job) installs on next boot. Kernel input
`42b70eba…`, AMFI `31002871…`, addon `07872827…`/trust `6d223bf0…` unchanged,
payload `30402e26…` (83,886,080 B, 507,904 B FAT free), BOOT `0e174bac…`
(85,700,608 B); 21/21 host gates passed. jb12 was flashed BOOT-only with full
readback (pre full p69 `5e461640…`/jb11 `5f65f391…` -> post full p69
`6770dd54…`, image region `0e174bac…`, tail `38f3660c…`,
protected/EFS/vroots/RECOVERY unchanged, battery 94% Charging); tablet left
in TWRP, not booted. Next boot must log `GTA4L-JB entries=1107 ... failed=0`
and create the v3 marker; then Sileo updates should install.

Tweak-injection support (`jb15` built, gated and flashed, hardware boot
pending) ships ElleKit 1.2 (`iphoneos-arm64`, SHA-256 `e21dc91b…`, 331,444 B, providing
`mobilesubstrate (= 99)` and `org.coolstar.libhooker (= 1.6.9)`) thinned to
its `arm64` slice (preserving every arm64 Mach-O CodeDirectory/CDHash while
saving ~356 KiB compressed so the 80 MiB payload retains ~153 KiB FAT free),
adds `org.unixnu.gta4l-ellekit-loader` (`RunAtLoad`, root, running
`/var/jb/usr/libexec/ellekit/loader`) to the re-signed merged launchd cache,
aliases `/var/jb/bin/bash` and `/var/jb/usr/bin/bash` to
`/var/jb/usr/bin/dash` for tweak maintainer scripts (such as SnowBoard
`postinst`), pre-creates `/var/jb/var/mobile/Library/Preferences` (`501:501`),
bumps the install marker to `/private/var/db/.gta4l-jb-18-v4`, and adds
`patches/xnu-11417/gta4l-jailbreak-tweak.patch` to both `series-18` and
`series-18-core`:

- **Dynamic trust under `/private/var/jb`:** `trust_cache_runtime_init`
  enables `allow_legacy_caches` so `gta4l_jb_trust_cdhash` can admit
  single-entry version-2 trust cache modules (capped at 2,048 entries) into
  `trust_cache_mut_rt->loadableTCHead` right before AMFI's
  `mac_vnode_check_signature` runs for vnodes under `/private/var/jb`. AMFI
  still parses entitlements, validates signatures and enforces page hashes,
  and library validation passes naturally for tweaks downloaded later via
  Sileo without a global AMFI bypass.
- **Scoped `task_for_pid(1)` and remote thread:** `mac_proc_check_get_task`
  and `mac_proc_check_remote_thread_create` allow PID 1 (`launchd`) only for
  root `/private/var/jb/usr/libexec/ellekit/loader` holding
  `task_for_pid-allow`; `task_for_pid` relaxes `cs_enforcement` and
  `switch_protect` on `launchd`'s `vm_map` when the loader attaches so its
  remote `dlopen` stub runs without killing PID 1 or stripping `CS_VALID`.
- **Dyld injection policy and ElleKit hooks:** `__mac_syscall` sets
  `AMFI_DYLD_OUTPUT_ALLOW_PATH_VARS | AMFI_DYLD_OUTPUT_ALLOW_FAILED_LIBRARY_INSERTION`
  (`0x22`) on AMFI syscalls 90/91 for non-setugid processes so `dyld` honors
  `DYLD_INSERT_LIBRARIES` from `pspawn.dylib`, and `mac_file_check_mmap`
  relaxes `cs_enforcement`/`switch_protect` on the mapping process's `vm_map`
  when mapping ElleKit runtime dylibs executable.

Host build results: `jb.addon` `4391a6e0…` (25,350,064 B, 1,134 entries),
`jb-trust.bundle` `92749b1d…` (77,632 B, 312 Mach-Os incl. all 5 ElleKit
arm64 CDHashes and re-signed `xpc/launchd.plist` `a75ddb51…`); both 18
series apply cleanly and all 7 modified XNU C files compile cleanly with
22H390 flags. jb14 rebuilt the kernel with `gta4l-jailbreak-tweak.patch`
(kernel input `50544941…`, AMFI-stack `373e2ed1…`), payload `4ae4cd42…`
(83,886,080 B, 172,032 B FAT free) and BOOT `bf16e121…` (85,700,608 B);
21/21 host gates passed. jb14 was flashed BOOT-only (post full p69
`64e66e6b…`), left in TWRP, not booted.

The jb13/jb14 owner boot reached UniXNU but found no payload boot entry
(`Return to firmware` / `No boot entry found`); the device log stayed at
generation 470 (jb12). Root cause (reproduced in QEMU with EDK II
PartitionDxe + EnhancedFatDxe): `mformat` wrote a CHS-rounded legacy MBR
partition record at FAT boot-sector offset 446 (`OSIndicator 0x06`,
`StartingLBA 0`, `SizeInLBA 0x27de0` = 163,296 sectors, 544 sectors shorter
than the 163,840-sector volume). PartitionDxe exposed a truncated child
BlockIo ending at `0x04fbc000`; the 64 KiB EnhancedFatDxe DataCache page at
`RootPos 0x28200` fails past `0x04fb8200`. jb12's `unixnu.toml` at
`0x04f7ca00` stayed below that; jb13/jb14 moved it to `0x04fd8200` /
`0x04fd5200` after ElleKit grew the addon. The 80 MiB ramdisk itself is
loaded by ABL at `0x406ff000..0x456ff000` inside the 87 MiB `Kernel`
reservation, so this was not an overwrite of SMEM or a RAM tail region.

jb15 fixes the image: local `UniXNU/scripts/unixnu/payload.py` zeroes boot
sector bytes 446..510 after `mformat` (making the FAT volume a full-size
superfloppy) and `verify_volume` rejects nonzero MBR partition entries;
`scripts/check-gta4l-payload.py` now gates `no_mbr_partition_table` and
`fat_boot_sector_present`. QEMU with the jb14 payload reproduced the failure
and the zeroed boot sector loaded `\EFI\UniXNU\unixnu.toml`. Rebuilt jb15
keeps the jb14 kernel/addon (`50544941`/`373e2ed1`, `4391a6e0`/`92749b1d`)
with payload `2de753bc…` (`payload.json` `f9043a89…`, 83,886,080 B) and
BOOT `9d246f9a…` (85,700,608 B, first 4K `945f6fe2…`); 21/21 host gates
passed. jb15 was flashed BOOT-only with full readback (pre full p69
`64e66e6b…`/jb14 `bf16e121…` -> post full p69 `882b3a18…`, image region
`9d246f9a…`, tail `38f3660c…`, protected/EFS/vroots/RECOVERY unchanged,
battery 99% Charging); tablet left in TWRP, not booted. Next boot: confirm
the payload menu appears, check `GTA4L-JB entries=1134 ... failed=0` and the
v4 marker, then check `/var/jb/var/log/ellekit-loader.out` and install
SnowBoard from Chariz and test theming/respring.

jb15 booted cleanly to iPadOS (`log` generation 471 slot 1, 1,899 blocks /
825,837 B, 0 missing/torn), Sileo resolved and installed SnowBoard 2.0.6 and
PreferenceLoader 2.2.6-1, and ElleKit's `loader` injected `pspawn.dylib` into
`launchd` (~218.5 s; `SpringBoard[718]` after respring at 533.35 s loaded
`libinjector.dylib` and `MobileSafety.dylib`, evidenced by `logd_helper(92)`
reading `/private/var/jb/usr/lib/ellekit/MobileSafety.dylib` at 541.91 s).
However, SnowBoard took no effect and Settings had no SnowBoard pane due to
three root causes confirmed across the jb15 log and read-only APFS inspection
of the live Data volume (xid 59291):

1. **Colliding `DynamicLibraries` directory (`GTA4L-JB ... links=86 failed=1 err=1`):**
   `/private/var/jb/Library/MobileSubstrate/DynamicLibraries` already existed
   on Data as a real directory (inode 700158) containing all 6 installed tweak
   files (`AAASnowBoardStub.{dylib,plist}`, `PreferenceLoader.{dylib,plist}`,
   `Snowboard.{dylib,plist}`), while `/private/var/jb/usr/lib/TweakInject` was
   empty (0 entries). `native_jb_addon_symlink` called `unlink()` on the
   existing directory after `EEXIST`, which fails with `EPERM` (`err=1`) on
   XNU; the v4 marker was never written (so each pass retried and doubled
   cumulative counters), and `libinjector.dylib` scanned empty
   `/var/jb/usr/lib/TweakInject/`.
2. **Seatbelt read denials on `/private/var/jb`:** jb15 logged 1,192 Sandbox
   denials (`983` `file-read-data`, `209` `file-read-metadata`) across 153
   processes on `/private/var/jb/usr/lib/ellekit/libinjector.dylib`,
   `/private/var/jb/usr/lib/ellekit`, `MobileSafety.dylib`, `libiosexec.1.dylib`
   and `libintl.8.dylib`. Because `dyld` must `stat`/`open`/`mmap`
   `libinjector.dylib` before its constructor can call
   `sandbox_extension_consume()`, `gta4l-jailbreak-sandbox.patch` needed
   read-only vnode and non-shared-write `mmap` exemptions under
   `/private/var/jb`.
3. **Cold-boot `SpringBoard` race:** `SpringBoard[27]` started at ~196 s,
   ~22 s before `org.unixnu.gta4l-ellekit-loader` finished injecting
   `pspawn.dylib` into `launchd` (~218.5 s), so cold-boot `SpringBoard` lacked
   `libinjector.dylib` until a manual respring.

jb16 fixes all three:
- `patches/xnu-11417/gta4l-jailbreak-addon.patch`: when `native_jb_addon_symlink`
  hits `EEXIST` on a `VDIR`, it removes an empty directory or migrates a
  non-empty directory into its canonical `/private/var/jb/...` target (fast
  `rmdir`+`rename` when target is empty, or `VNOP_READDIR`+per-entry `rename`
  fallback), preserves live `/private/var/jb/Library/dpkg/status` when
  `/private/var/jb/Library/dpkg/info/ellekit.list` already exists on Data so
  reinstall does not wipe user-installed tweaks from Sileo's database, switches
  to per-pass counters, and logs per-entry failures (`GTA4L-JB: fail kind=...`).
- `patches/xnu-11417/gta4l-jailbreak-sandbox.patch` (with context rebased in
  `gta4l-jailbreak-tweak.patch`): adds `MAC_CHECK_SKIP_SANDBOX` plus
  `..`-guarded `mac_vnode_is_jailbreak_lookup` and
  `mac_vnode_is_jailbreak_preflight`, skipping only the `"Sandbox"` MAC policy
  for read-only vnode hooks (`access` read/exec/existence, `chdir`,
  `fsgetpath`, `getattr`, `getattrlist`, `getattrlistbulk`, `getextattr`,
  `listextattr`, `lookup`, `lookup_preflight`, `open` without write/create/
  trunc/append/exlock, `read`, `readdir`, `readlink`, `searchfs`, `stat`,
  `exec`) and non-`MAP_SHARED`-writable `mmap` (`!(prot & VM_PROT_WRITE) ||
  (flags & MAP_PRIVATE)`) under `/private/var/jb`. Writes, non-`/private/var/jb`
  paths, and all AMFI signature/trustcache checks remain enforced.
- `scripts/build-gta4l-jailbreak.py`: updates `org.unixnu.gta4l-ellekit-loader`
  to run `/var/jb/usr/bin/dash -c '/var/jb/usr/libexec/ellekit/loader && /var/jb/usr/bin/sbreload'`
  so `SpringBoard` automatically respawns with `pspawn.dylib` active on cold
  boot.

Host jb16 results (built, gated and flashed): `jb.addon`
`9ac97d93…` (25,350,048 B, 1,134 entries), `jb-trust.bundle` `8aa24237…`
(77,632 B, 312 Mach-Os), kernel input `69d4404b…`, AMFI-stack `1497c582…`,
embedded kernel `54cab353…`, payload `e556db98…` (83,886,080 B, `payload.json`
`e632ae0d…`), BOOT `be5b8cb2…` (85,700,608 B, first 4K `b67fe0ba…`, DTB
`dc4c719d…`, firmware `0c387300…`); 21/21 host gates pass
(`/tmp/opencode/variants/preflight-jb16.json`). jb16 was flashed BOOT-only
with full readback (pre full p69 `882b3a18…`/jb15 `9d246f9a…` -> post full p69
`bfd0ba1e…`, image region `be5b8cb2…`, tail `38f3660c…`, protected/EFS/vroots/
RECOVERY unchanged, battery 98% Full); tablet left in TWRP, not booted. Next
hardware verification: confirm `GTA4L-JB: preserving live dpkg/status`,
`GTA4L-JB: migrated dir /private/var/jb/Library/MobileSubstrate/DynamicLibraries -> /private/var/jb/usr/lib/TweakInject`,
`GTA4L-JB: entries=1123 files=851 dirs=185 links=87 failed=0 err=0 prefs=0`,
zero `Sandbox: ... deny ... /private/var/jb` read denials, automatic cold-boot
`sbreload` into tweak-injected `SpringBoard`, and SnowBoard pane in Settings +
active theming.

jb16 booted cleanly to iPadOS (`log` generation 472 slot 0, 2,022 blocks /
628,207 B, 0 missing/torn): `GTA4L-JB: preserving live dpkg/status`,
`GTA4L-JB: migrated dir /private/var/jb/Library/MobileSubstrate/DynamicLibraries -> /private/var/jb/usr/lib/TweakInject`,
`GTA4L-JB: entries=1123 files=851 dirs=185 links=87 failed=0 err=0 prefs=0`,
zero `/private/var/jb` Sandbox denials, zero `GTA4L-TC` errors, and automatic
cold-boot respawn of `SpringBoard[157]` at 212.51 s with SnowBoard theming
active on SpringBoard. However, SnowBoard's preference pane was absent in
Settings.

Root cause confirmed by disassembling installed `PreferenceLoader.dylib`
(`2.2.6-1` pulled from Procursus by Sileo) against the 22H390 `Preferences.app`
binary and dyld shared cache (`PreferencesUI.framework`,
`GeneralSettingsUI.framework`), plus read-only APFS inspection of live Data
(`xid=59537`):

- `Preferences.app` is unsandboxed (`com.apple.private.security.no-sandbox`)
  and ran without crashing or Sandbox/AMFI errors (launching `AppSSODaemon`,
  `GSSCred`, `VideoSubscriberAccount.DeveloperService` and `progressd` at
  635–640 s; `SnowboardPrefs.plist`, `SnowboardPrefs.bundle`,
  `CydiaSubstrate.framework/CydiaSubstrate`, and `501:501`
  `/var/jb/var/mobile/Library/Preferences/com.spark.snowboardprefs.plist`
  were all intact).
- Apple's iPadOS 18 Swift Settings rewrite removed both
  `PSUIPrefsListController` and `PrefsListController` (`Preferences.app` has
  neither symbol and `PreferencesUI.framework` exports only 11
  Passcode/Biometrics/PearlID classes). `PreferenceLoader 2.2.6-1` queries
  only those two classes and passed `NULL` to `MSHookMessageEx`, making it a
  complete no-op on 22H390.

jb17 stages Dhinak G's iOS/iPadOS 18 rootless `preferenceloader_2.2.8_iphoneos-arm64.deb`
(SHA-256 `a22e3a24…`, 19,180 B) in `scripts/build-gta4l-jailbreak.py`, thinned
to its `arm64` slices (`PreferenceLoader.dylib` 71,888 B / 7,305 B zlib9,
CDHash `73035c61…`; `libprefs.dylib` 94,224 B / 12,151 B zlib9, CDHash
`69cfd11b…`), remapping `Library/MobileSubstrate/DynamicLibraries/` entries
into `jb/usr/lib/TweakInject/` (matching ElleKit's symlink while preserving
dpkg `.list`/`.md5sums` paths) and trimming `usr/include/`. `PreferenceLoader
2.2.8` falls back from `PSUIPrefsListController`/`PrefsListController` to
`PSGGeneralController` (directly linked via `GeneralSettingsUI.framework` in
22H390 `Preferences.app`) and mutably copies `_specifiers` on iOS 18+, placing
tweak preference panes (including SnowBoard) at the bottom of **Settings ->
General**. `patches/xnu-11417/gta4l-jailbreak-addon.patch` bumps
`native_jb_addon_marker` to `/private/var/db/.gta4l-jb-18-v5` so existing jb16
Data volumes install `PreferenceLoader 2.2.8` and `libprefs.dylib` in place
while `jb_preserve_dpkg_status` preserves live Sileo packages (SnowBoard).

Host jb17 results (built, gated and flashed): `jb.addon`
`e21e58eb…` (25,370,584 B, 1,142 entries: 867 files, 188 dirs, 87 symlinks),
`jb-trust.bundle` `5e07a4dc…` (77,680 B, 314 Mach-Os), kernel input
`2ebba149…`, AMFI-stack `19ed1d40…`, embedded kernel `2f6e16b7…`, payload
`5afbc9d5…` (83,886,080 B, `payload.json` `7f1cb95b…`), BOOT `95431716…`
(85,700,608 B, first 4K `3ba16e5f…`, DTB `dc4c719d…`, firmware `0c387300…`);
21/21 host gates pass (`/tmp/opencode/variants/preflight-jb17.json`). jb17 was
flashed BOOT-only with full readback (pre full p69 `bfd0ba1e…`/jb16 `be5b8cb2…`
-> post full p69 `449b9664…`, image region `95431716…`, tail `38f3660c…`,
protected/EFS/vroots/RECOVERY unchanged, battery 98% Full). The owner booted
jb17 on the tablet and confirmed SnowBoard 2.0.6 works: SpringBoard theming
loads and its preference pane is present and configurable under **Settings ->
General** (at the bottom). The rootless jailbreak stack (Procursus bootstrap,
Sileo, TrollStore Lite, ElleKit 1.2 tweak injection, PreferenceLoader 2.2.8
and SnowBoard) is therefore device-verified on 18.7.12.
