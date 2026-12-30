# Building gta4l

This page takes a new machine from clean checkouts to a flashable diagnostic
boot image. The shared steps follow UniXNU [Building](https://unixnu.com/building);
only the gta4l additions are described here. Paths are relative to the
directory that holds the four checkouts listed in the README.

This is a **diagnostic rebuild from staged inputs**, not the one-command
release that UniXNU [packaging](https://unixnu.com/porting/packaging) requires
of every device repository. `scripts/package.sh` is present but does not yet
produce a flashable image (section 7). Besides the inputs that come from the
tablet or are built here, a fresh checkout must stage four files that no
repository carries and that this page cannot regenerate as qualified inputs:

- the packed Data seed and its companion files (section 6);
- the Legacy display reference (section 3);
- a pre-fix or deliberately broken `kern_exec.c` for the preflight's G1
  negative control (section 6);
- a qualified baseline boot image (section 5). A baseline built from source is
  a new, unqualified boot chain until the owner boots it.

## 1. Host

Linux x86_64 with glibc is the build host for everything on this page: the
kernel, firmware, payload, boot image, QEMU audits, preflight and host tests.
A build from an already qualified Data seed never calls a macOS-only tool.

macOS is needed today only for the APFS seed tools in section 6. Creating,
repairing or growing the Data seed attaches it with `hdiutil` and, for growth,
resizes it with `diskutil apfs resizeContainer`; no Linux replacement is
qualified yet; [apfsprogs](https://github.com/linux-apfs/apfsprogs) and the
go-apfs-v2 writer library are untested candidates (section 6). Treat seed authoring as maintainer-only until
that changes.

| Task | Linux | macOS |
| --- | --- | --- |
| Kernel, firmware, payload, boot image | yes | yes (UniXNU supports it) |
| Storage-ABI audit, host tests, preflight | yes | not recorded |
| Diagnostic image from a qualified seed | yes | yes |
| Create, repair or grow the Data seed | not yet (apfsprogs, go-apfs-v2 untested) | yes |
| Release `package.sh --os 17` | not recorded | `package.yml` workflow, never run |

- `python3` must be Python 3.11 or later (`tomllib`). If the distribution
  `python3` is older, put a `python3` shim for 3.11 first in `PATH`.
- UniXNU Linux toolchain: run `scripts/linux/setup-toolchain.py --print-packages`,
  then `sudo scripts/linux/setup-toolchain.py [PREFIX]` from `UniXNU/`. The
  default prefix is `/opt/unixnu-linux`; export `UNIXNU_TOOLCHAIN=PREFIX` for
  any other prefix. The toolchain's `iig` links the host libclang, so rerun the
  installer after the host LLVM major version changes.
- `qemu-system-aarch64`, a 64 MiB AArch64 UEFI pflash image and `llvm-dwarfdump`
  for the storage-ABI audit (section 4). Set `QEMU_EFI` to the image, for
  example `/usr/share/edk2/aarch64/QEMU_EFI-pflash.raw` from the
  `edk2-aarch64` package (the audits so far used SHA-256 `437410e5…`).
- `dtc`/`fdtget`/`fdtput`, `mtools` and `lzfse` for payload and boot images
  (installed by the toolchain script on Linux).
- PyYAML for `python3` (or Ruby) to run `scripts/test-gta4l-workflow.py`.
- `adb` (Android platform tools) to pull the touch firmware from TWRP, and
  `sha256sum` for the hash checks below.

### Shell variables used on this page

Set these once per shell. Every command below assumes them.

```sh
export UNIXNU_TOOLCHAIN=/opt/unixnu-linux        # the toolchain prefix
export QEMU_EFI=/usr/share/edk2/aarch64/QEMU_EFI-pflash.raw
export OUT="$PWD/UniXNU/out/gta4l/ipados-17.7.11-21H461/gta4l"
export UNIQUE_CHIP_ID=...                         # section 6; never commit it
export NEGATIVE_KERN_EXEC=...                     # section 6; outside the repos
```

Run them from the directory that holds the checkouts so that `$OUT` is
absolute. Per-machine values (the firmware checkout, the platform seed) can
also go in the ignored `UniXNU/unixnu.local.toml`, copied from
`unixnu.example.toml` (`uefi = "../Mu-Silicium"`, `unique_chip_id = "<hex>"`);
see UniXNU [configuration](https://unixnu.com/reference/configuration). Never
commit that file.

## 2. Sources and the IPSW

Check out `gta4lunix/UniXNU` at branch `ipados-18.7.12`
(`e6176d38ad6b5d05decaba19cd2b764ef0876ee2`) and `gta4lunix/Mu-Silicium` at
`4a6084d995c1f60f371ba621d592d864eb737b8a` (or the current `gta4lunix`
firmware build). The UniXNU branch builds both the 17.7.11 and 18.7.12
profiles; record the revisions with every result.

```sh
cd UniXNU
./unixnu defconfig gta4l_defconfig -D ../UniXNU-gta4l
./unixnu fetch -D ../UniXNU-gta4l          # submodules, feeds, unixnu.lock
./unixnu ipsw info -D ../UniXNU-gta4l      # first line: 17.7.11 (21H461) ...
./unixnu ipsw fetch -D ../UniXNU-gta4l     # the IPSW members board.toml lists
./unixnu status --json -D ../UniXNU-gta4l  # check revisions, overrides, patch order
./unixnu tree -D ../UniXNU-gta4l
```

The output directory is `UniXNU/out/gta4l/ipados-17.7.11-21H461/gta4l/`
(`$OUT`). `fetch` checks out the submodule gitlinks recorded in
`gta4lunix/UniXNU`; `status` should report no local overrides. `ipsw fetch`
stores the members under `UniXNU/out/ipsw/21H461/` (the two disk images
`044-76034-038.dmg` and `044-76040-038.dmg` and the decompressed kernelcache),
not the whole IPSW.

Then build the userdata root image in two passes. `board.toml` lists the
signed `OS.vroot` and `SystemOS.vroot` objects under `[userdata] objects`, and
`unixnu build userdata` stops with `userdata object source not found` while
they do not exist. They are signed from the windows of a userdata image, so
pass 1 builds the windows alone from a copy of this checkout without the
`objects` list:

```sh
GTA4L_NOOBJ="$(mktemp -d)"
git -C ../UniXNU-gta4l archive HEAD | tar -x -C "$GTA4L_NOOBJ"
sed -i '/^objects = \[/,/^\]/d' "$GTA4L_NOOBJ/board.toml"
./unixnu build userdata --dry-run -D "$GTA4L_NOOBJ"   # OS 4918 MiB, SystemOS 3150 MiB
./unixnu build userdata -D "$GTA4L_NOOBJ"
```

The copy has the same board name, profile and defconfig, so it writes the
same `$OUT/userdata/userdata-root.img` (manifest version 1). Section 3 signs
that image; pass 2 follows there. Pass `-D ../UniXNU-gta4l` again on the next
command, because `-D` is remembered, then delete the copy.

On Linux the disk images are read with UniXNU `scripts/unixnu/udif.py` and
`lzfse` instead of `hdiutil`. The iPadOS 17.7.11 members are plain UDIF and
raw images, not AEA, so no macOS `aea` step is involved. The final output is
`$OUT/userdata/userdata-root.img` (the SHNGROOT layout described in
[flashing.md](flashing.md)).

## 2a. Building both OS profiles

`gta4lunix/UniXNU` branch `ipados-18.7.12` builds both profiles. Always pass
`--os` to `defconfig`, `tree`, `build` and `bootimg`: without it `unixnu`
writes the default 17.7.11 configuration. Each profile has its own output
directory and its own storage-ABI audit and policy inputs.

The device repository link
`.cache/firmware/kernelcache.macho/kernelcache.release.ipad7.decompressed`
must point at the profile kernelcache: `UniXNU/out/ipsw/21H461/kernelcache.decompressed`
for 17.7.11 and `UniXNU/out/ipsw/22H390/kernelcache.decompressed` for 18.7.12.
The PMGR bridge and the AMFI/PMGR contract audit select their 21H461/22H390
constants from the selected profile.

17.7.11 (`ipados-17.7.11-21H461`, `gta4l_defconfig`):

```sh
./unixnu defconfig gta4l_defconfig --os ipados-17.7.11-21H461 -D ../UniXNU-gta4l
./unixnu tree --os ipados-17.7.11-21H461 -D ../UniXNU-gta4l
GTA4L_STORAGE_ABI_DIR=../UniXNU-gta4l/out/gta4l/storage-abi \
GTA4L_POLICY_DIR=../UniXNU-gta4l/out/gta4l/s5-policies \
  ./unixnu build kernel --os ipados-17.7.11-21H461 -D ../UniXNU-gta4l
```

18.7.12 (`ipados-18.7.12-22H390`, `gta4l_18_defconfig`; after the kernel
build, patch a copy with `scripts/patch-amfi-ce-stack.py` and pass that copy
to `build payload`):

```sh
./unixnu defconfig gta4l_18_defconfig --os ipados-18.7.12-22H390 -D ../UniXNU-gta4l
./unixnu tree --os ipados-18.7.12-22H390 -D ../UniXNU-gta4l
GTA4L_STORAGE_ABI_DIR=../UniXNU-gta4l/out/gta4l/storage-abi-18 \
GTA4L_POLICY_DIR=../UniXNU-gta4l/out/gta4l/s5-policies-18 \
  ./unixnu build kernel --os ipados-18.7.12-22H390 -D ../UniXNU-gta4l
```

The 18.7.12 payload args enable the Apple boot splash (`gta4l-boot-logo=1`
with `serial=0`, no `-v` and `entry_probe_no_bars = true`); 17.7.11 remains
opt-in. Generate the ignored logo header with
`scripts/generate-gta4l-boot-logo.py apple.svg
../UniXNU/package/UniXNUPkg/Include/Gta4lBootLogoData.h`
(see [boot-splash.md](boot-splash.md)) and export
`GTA4L_BOOT_SPLASH_DIR="$PWD/package/UniXNUPkg/Include"` for the kernel
build. Both the firmware package build and the kernel archive read that
header; without it the splash compiles to a stub and normal boot is
unchanged. The 17.7.11 and 18.7.12 kernel archives and defconfigs remain
distinct.

### 2b. 18.7.12 seven-app visibility

The 18.7.12 kernel copies only the selected removable system apps from the
OS volume's `/private/var/staged_system_apps` into Data before `launchd`
starts. The selected Apple bundles are App Store, Camera, Files, Safari,
Messages, Photos and Voice Memos. Compass is not shipped by iPadOS 18 on iPad
and is intentionally not included; no third-party app, payload addon or
extra trust-cache entry is added by this board. Every boot mounts the SystemOS
cryptex view at `/System/Cryptexes/OS` (the same read-only binds used for
WebKit) before `launchd`, then overlays the Data
`/private/var/staged_system_apps` directory read-only and root-owned over
`/Applications` with a bindfs union. `lsd` scans `/Applications` but never
`/private/var/staged_system_apps`, so the overlay exposes the real bundles
alongside the sealed system apps; stale LaunchServices caches are removed
once so `lsd` rebuilds with both the cryptex view and the staged apps visible
under `/Applications`. The kernel reports that overlay mount as part of the
root union volume, so `lsd` does not treat `/Applications` as an ephemeral
container and drop its records on the next boot. Bindfs also reports the
mountpoint component (`Applications`) as its root directory's `ATTR_CMN_NAME`;
iPadOS 18.7 `realpath()` combines that name with the `getattrlist` device id,
and the backing directory name would make it resolve to
`/staged_system_apps/...`. It also binds an empty read-only directory over
`/System/Library/AppPlaceholders`, so the placeholder scan cannot replace the
real app records.

Both 18 kernel series apply `patches/xnu-11417/gta4l-union-one-volume.patch`
instead of `gta4l-union-statfs-fsid.patch` (used by the 17 series): the
SystemOS union at `/` reports one device/fsid across `getfsstat`, `statfs`,
`stat`, `getattrlist` and `getattrlistbulk`, with the covered root mount
omitted from the fsid list, so CoreServices can resolve the volumes of both
upper and lower files. The 17 statfs patch now also hides `MNT_UNION` in the
reported flags, matching the configd opendir fix on 18. If a diagnostic run left
`/private/var/staged_system_apps.off`, the kernel restores that directory on
each boot before the overlay.

`gta4l-staged-apps.patch` is in both 18 kernel series and not in the 17
series. The 18 boot argument `staged-apps=1` stays in
`configs/gta4l_18_bootargs`. `GTA4L-APPS:` in the boot log reports the copy
counts, LaunchServices-store drops, cryptex mount stage, `/Applications`
overlay status and hidden AppPlaceholders status; `GTA4L-UNION:` and
`GTA4L-LSIDS:` report the effective union fsid and the resolved paths,
including `/Applications/AppStore.app` (reported under the root union) and
`/Applications/Preferences.app`. The app copy happens once
(`/private/var/db/.gta4l-apps-18-v1`) and the store rebuild happens once
(`/private/var/db/.gta4l-apps-18-ls-v8`), both persisting in Data while the
cryptex view, `/Applications` union and empty AppPlaceholders bind are mounted
on every boot.

### 2c. 18.7.12 GPU, display and Wi-Fi defaults

On 22H390 the GPU/NativeMetal/display/Wi-Fi configuration is default-on in
code (`gta4l-gpu=6`, `gta4l-gpu-metal=1`, `gpu-addon=1`, `no-lc=1`,
`gta4l-wifi=5`, the display flip/copy-back/damage/vsync path and the
NativeMetal batch/shadow options; logging/profiling/diagnostic sampling stays off),
so the payload command line carries none of those tokens. Explicit `=0` opts out; the 17.7.11 profile remains opt-in.
The NativeMetal bundle is still required and is built on macOS (or by the
`native-metal` workflow) with `python3 scripts/build-gta4l-native-metal.py
out/gta4l/native-metal`, then packed into the NGPUADD2 addon and owner trust
bundle with:

```sh
python3 scripts/build-gta4l-gpu-addon.py out/gta4l/gpu-addon \
  --bundle-dir out/gta4l/native-metal \
  --trust out/gta4l/original-static-system-trust-22H390/original-static-system.bundle \
  --clients '*,!cameracaptured' --a610-3d 1
```

Pass `--gpu-addon out/gta4l/gpu-addon/gpu.gpuaddon` and
`--owner-trust-cache out/gta4l/gpu-addon/gpu-trust.bundle` to the 18.7.12
payload build (and only the remaining diagnostic arguments needed for the
test). The kernel unpacks the addon under `/private/var/ngpu` and unions
`/System/Library/Extensions` with the bundle; its xpc/wifi-bin entries supply
the Wi-Fi supplicant. Rebuild the bundle from the updated NativeMetal patch
before expecting the default NativeMetal options. GPU options, registers,
hardware evidence and the remaining opt-in limits are recorded in
[gpu-audit.md](gpu-audit.md). The release image carries the bundle/addon and
the owner trust cache; without that addon the CPU display and software paths
remain as the fallback.

## 3. Board inputs

The kernel archive builders read these files from the ignored `out/gta4l/`
directory of this repository. None of them may be committed: they contain
vendor firmware, Apple code or signatures made with a private key.

| Input | Path | Produce it with |
| --- | --- | --- |
| Touch firmware | `out/gta4l/firmware-hx83102e/Himax_firmware_djn_jdi.bin` (131,072 bytes, SHA-256 `bb4ae597…`) | Copy `/vendor/firmware/Himax_firmware_djn_jdi.bin` from the tablet's stock vendor partition, read-only: with the tablet in TWRP and `/vendor` visible, `adb pull /vendor/firmware/Himax_firmware_djn_jdi.bin out/gta4l/firmware-hx83102e/`. The builder checks the hash. Other panels: see [touch-firmware-dump.md](touch-firmware-dump.md). |
| VerifiedRoot windows | `out/gta4l/s5-policies/` (`Gta4lEmmcBlockPolicies.h`, `objects/OS.vroot`, `objects/SystemOS.vroot`) | `python3 scripts/build-gta4l-window-policies.py --image $OUT/userdata/userdata-root.img --key-dir KEYDIR --output out/gta4l/s5-policies`; add `--generate-key` once to create the owner key in `KEYDIR`. `--image` is the pass-1 image from section 2. Keep `KEYDIR` private and outside every repository. |
| Storage-ABI audit | any directory, passed as `GTA4L_STORAGE_ABI_DIR` | `python3 scripts/audit-gta4l-storage-interface.py --kernel $OUT/kernel/kernel.macho --out out/gta4l/storage-abi-<sha12> --qemu qemu-system-aarch64 --firmware "$QEMU_EFI"`. It boots the kernel in QEMU TCG for several minutes and must end with `PASS: 190 ordinary iOS storage slots; 181 kernel bindings (167 inherited + 14 pure virtual)` and `candidate <sha256>`, where the hash is the audited `kernel.macho`. Section 4 shows when to run it. |
| Legacy display reference | `out/gta4l/legacy-class-reference/` (`native-owner-mobile-graphics-candidate.{macho,json}`, `gdb-stop.json`) | One reference serves every kernel of this OS build. It was recorded once from a board kernel with a QEMU TCG metaclass stop (commit `df8b594`) and `scripts/qemu-smoke.py` writes `gdb-stop.json` during that run, so the recording itself is a Linux/QEMU procedure. The recording is maintainer-local today, so a fresh checkout stages the recorded files rather than creating them. |

Pass 2 rebuilds userdata from this checkout so the image carries the
objects (manifest version 2):

```sh
cd UniXNU
./unixnu build userdata -D ../UniXNU-gta4l
```

The windows come first in the layout and the objects follow them, so the
window offsets and digests are the same in both passes and the signatures
stay valid. The pass-2 image is the one [flashing.md](flashing.md) installs.

The signed windows are installation state: the tablet's userdata must carry
the same `OS.vroot` and `SystemOS.vroot` objects that the kernel embeds.
A kernel signed with a different key cannot read another installation's root.

Order on a new machine: touch firmware, userdata pass 1, the signed
windows and userdata pass 2 first (the kernel archives read the firmware and
the policies), then the two-pass kernel build of section 4, which produces
the storage audits. The display reference is staged once.

Everything in the table except the Data seed is produced on Linux: the touch
firmware comes from the tablet over `adb`, the windows come from the userdata
image, the storage audit runs in QEMU, and the display reference is recorded
with QEMU TCG. A fresh checkout still has to stage the recorded display
reference and the pre-fix `kern_exec.c` used by the preflight's G1 negative
control; neither file is in this repository.

## 4. Kernel

The eMMC block archive binds its vtable against a storage-ABI audit of the
*previous* kernel at `$OUT/kernel/kernel.macho`, and the audit candidate must
match that file. A new machine therefore builds twice:

```sh
cd UniXNU
# Pass 1: no compile records yet, so the block builder links a bootstrap stub.
./unixnu build kernel -D ../UniXNU-gta4l -j"$(nproc)"
# Audit the pass-1 kernel in QEMU.
python3 ../UniXNU-gta4l/scripts/audit-gta4l-storage-interface.py \
  --kernel "$OUT/kernel/kernel.macho" \
  --out ../UniXNU-gta4l/out/gta4l/storage-abi-pass1 \
  --qemu qemu-system-aarch64 --firmware "$QEMU_EFI"
# Pass 2: link the real block adapter against that audit.
GTA4L_STORAGE_ABI_DIR=../UniXNU-gta4l/out/gta4l/storage-abi-pass1 \
  ./unixnu build kernel -D ../UniXNU-gta4l -j"$(nproc)"
# Audit the final kernel; the preflight requires an audit of the exact kernel.
python3 ../UniXNU-gta4l/scripts/audit-gta4l-storage-interface.py \
  --kernel "$OUT/kernel/kernel.macho" \
  --out ../UniXNU-gta4l/out/gta4l/storage-abi-final \
  --qemu qemu-system-aarch64 --firmware "$QEMU_EFI"
```

Each kernel build ends with a line `== kernel: …/kernel.macho sha256 <hash>`;
the final audit's `candidate` must print the same hash. Record it: the
preflight and the flash record bind the image to that kernel.

Later builds only need the second and third steps, with
`GTA4L_STORAGE_ABI_DIR` pointing at the audit of the kernel currently in
`$OUT/kernel/`. The block ABI (190 slots) is unchanged by board code, so an
older audit's addresses stay valid for the bindings, but the candidate hash
must match.

Post-link checks: `scripts/check-gta4l-hid-abi.py --kernel "$OUT/kernel/kernel.macho"`
(HID vtable, 207 slots) and `scripts/check-gta4l-legacy-display.py --kernel
"$OUT/kernel/kernel.macho"` (display family unchanged; it reads the reference
from `out/gta4l/legacy-class-reference/`). The preflight in section 6 runs
both again, so a manual run is only for early feedback. Both expect the
`UniXNU/` checkout next to this one.

## 5. Package, firmware and the baseline boot image

```sh
./unixnu build package -D ../UniXNU-gta4l
./unixnu build firmware --uefi ../Mu-Silicium -D ../UniXNU-gta4l
```

`build package` builds the EDK II package (`$OUT/package/Build/Out/AARCH64-DEBUG/UniXNU.efi`
and the other UniXNU drivers). `build firmware` builds
`Platforms/Samsung/gta4lPkg` from `gta4lunix/Mu-Silicium` with the board's
`[firmware]` values; `scripts/prepare-gta4l-boot-dtb.py` stages the boot DTB.

The diagnostic packager in section 6 keeps the header and boot-kernel section
(gzip of BootShim and firmware, with the boot DTB appended) of a *baseline*
boot image byte for byte and replaces only the ramdisk. It requires the
baseline to match pinned values: a version-1 header with an 83,886,080-byte
(80 MiB) ramdisk, boot-kernel section `a4b054e0…`, firmware `1e8a3132…` and
DTB `dc4c719d…`. Two hardware-tested baselines carry exactly these:

| Baseline | SHA-256 | Bytes | Packager option |
| --- | --- | --- | --- |
| v5 | `ce4d76e8…` | 85,688,320 | default |
| T5 (current images) | `b395e477…` | 85,688,320 | `--baseline-sha256 b395e477fb354c9d33fcd97656582c9c3b9f471d680c4f42c464fd6948712d85` |

Both are maintainer-staged inputs. The firmware they carry has not been
rebuilt from a public clone, and an FD built elsewhere differs at least in its
debug paths (section 5a), so a fresh `build firmware` is not expected to
reproduce `1e8a3132…`.

Without a staged baseline, pack a new one from the fresh firmware and an
80 MiB diagnostic payload (section 6). `bootimg` writes the ramdisk size into
the DTB's `linux,initrd-end`, so a baseline packed with a different payload
size has a different header and DTB and the packager refuses it:

```sh
cd UniXNU
./unixnu bootimg --uefi ../Mu-Silicium -D ../UniXNU-gta4l \
  --ramdisk ../UniXNU-gta4l/out/gta4l/image/payload.img \
  -o ../UniXNU-gta4l/out/gta4l/image/baseline.img
cd ../UniXNU-gta4l
python3 -B scripts/check-gta4l-boot-image.py --json \
  --baseline out/gta4l/image/baseline.img --candidate out/gta4l/image/baseline.img
```

Pass the new image's `image_sha256` and `image_bytes` as `--baseline-sha256`
and `--baseline-bytes`, and its `kernel_sha256`, `firmware_sha256` and
`dtb_sha256` as `--expected-kernel-sha256`, `--expected-firmware-sha256` and
`--expected-dtb-sha256`. Record those values with the image: a new baseline
is a new boot chain, and only an owner boot qualifies it.
`scripts/check-gta4l-boot-image.py` must pass on every packaged image.

## 5a. Firmware artifacts and build paths

The firmware links each module's PDB path into its PE debug data, so an FD
built in a personal checkout carries that checkout's absolute path and is
printed by the panic screen. Build the firmware somewhere neutral before
sharing the volume: a container whose workspace is `/src` (or any path with
no user or host component) produces an FD with no personal path. A build in
`/src` with the published sources produced 86 modules, byte-identical
`SdccDxe` (4084bbc7), `PmicDxe` (db541f63) and `SPMI` (50be2e1a) modules, and
no home, `/run/media` or user name anywhere in the file. Only debug data
differs from a build at another path.

## 5b. The board probe patcher

`[payload] entry_probe_script` names the board's own
`scripts/patch-gta4l-entry-probe.py`, which applies the stage bars and the
panic screen. It is board-owned because its stage-2 paint must stay small
enough for the panic screen in the same cave; upstream's larger paint
produced a kernel that crashed at handoff. `scripts/test-gta4l-probe-output.py`
fails if the patcher is not deterministic, edits outside a cave-sized window,
or changes the pinned output of a kernel that booted.

## 6. Diagnostic image

### Per-installation inputs

| Input | Source |
| --- | --- |
| Unique chip ID | The platform seed of this installation: UniXNU asks for 8 hex digits. It becomes the ADT `unique-chip-id`, which seeds `IOPlatformUUID`, so reuse the value of the installed Data for every image and never commit or publish it. Pass it as `--unique-chip-id`, `UNIXNU_UNIQUE_CHIP_ID` or `unixnu.local.toml`. |
| Trust cache | See the commands below. Expected bundle SHA-256 `7416ca4f…` (static module `da88460e…`, System module `d121ba89…`). Passed with `--trust-cache FILE --owner-trust-cache`. |
| Data seed | Packed Data image whose volume UUID equals `CONFIG_XNU_OWNER_DATA_VOLUME_UUID` in `configs/gta4l_defconfig`. **Linux path:** use the packed seed, its `seed.json`, `seed-build.json` and Skip-Setup additions that the porting record pins, or copy them from a maintainer; the payload builder checks each hash and needs no macOS tool. **Regenerating it is maintainer-only and uses macOS today:** `scripts/seed-data-skip-setup.py`, `scripts/repair-gta4l-seed-metadata-macos.py`, `scripts/gen-gta4l-seed-metadata.py` and `scripts/edit-gta4l-s5z23-seed-macos.py`, with UniXNU `scripts/seed-data-grow.py`, attach the image with `hdiutil` and grow it with `diskutil`. A new seed needs a new UUID in the defconfig and a kernel rebuild. |

Trust cache, built once per OS build (only `BuildManifest.plist` and the two
trust-cache members are range-read from Apple's public IPSW; the full IPSW
is not downloaded):

```sh
cd UniXNU-gta4l
python3 -B scripts/fetch-gta4l-trust-inputs.py --output out/gta4l/trust-inputs
python3 -B scripts/build-gta4l-original-trust.py \
  --manifest out/gta4l/trust-inputs/BuildManifest.plist \
  --static "$(python3 -c 'import json;print(json.load(open("out/gta4l/trust-inputs/report.json"))["components"]["StaticTrustCache"]["path"])')" \
  --system "$(python3 -c 'import json;print(json.load(open("out/gta4l/trust-inputs/report.json"))["components"]["Cryptex1,SystemTrustCache"]["path"])')" \
  --output out/gta4l/original-static-system-trust/original-static-system.bundle
```

Both scripts refuse to overwrite existing files and stop on any digest
mismatch.

The current Data seed and its companion files must be staged; the builder and
the preflight check each hash. Without a Mac, a fork can run UniXNU's hosted
macOS workflow for seed growth and Skip Setup (UniXNU
[Building, macOS runner](https://unixnu.com/building)); that is still macOS,
just not a local one.

#### Untested Linux alternative: apfsprogs

[apfsprogs](https://github.com/linux-apfs/apfsprogs) provides `mkapfs` (an
experimental formatter) and `apfsck` (an integrity checker); the companion
kernel module [linux-apfs-rw](https://github.com/linux-apfs/linux-apfs-rw)
mounts APFS with experimental write support (`-o readwrite`). Together they
could build a Data seed on Linux without macOS. **This path has not been tried
for gta4l and no seed made this way has booted.** Known constraints:

- apfsprogs has no resize tool, so the seed must be formatted at its final
  size instead of grown from the current seed with `seed-data-grow.py`.
- linux-apfs-rw warns that writes can corrupt the container (especially with
  kernel pages other than 4 KiB) and does not support encryption; only work on
  a disposable sparse image file, never on a host disk or a tablet partition.
- The current seed scripts call `hdiutil` and `diskutil` directly; they would
  need a Linux variant that formats, mounts, populates and unmounts the image.

A Linux-made seed is a new seed: give it a new volume UUID in
`configs/gta4l_defconfig` and rebuild the kernel; do not reuse the pins of the
current seed. Before any image uses it, check it with `apfsck`, verify the
volume role, UUID, ownership, permissions and extended attributes the seed
checks expect, pack it as `.dbr` and pass the existing seed checks and the
preflight. Only an owner boot qualifies it.

#### Untested Linux alternative: go-apfs-v2 (rebuild instead of resize)

[go-apfs-v2](https://pkg.go.dev/github.com/deploymenttheory/go-apfs-v2)
(MIT, pure Go, no kernel module) has no resize either, but its library can
write a fresh container at a chosen size. The notes below come from reading
the v0.18.0 source; nothing was built or run.

- `pkg/apfswrite.CreateContainer(w, sizeBytes, opts)` writes a raw APFS
  container of any size. Its options set the volume and container UUIDs, the
  volume role and case sensitivity; each entry carries its mode, uid/gid,
  timestamps, extended attributes and BSD flags, and hard links and
  transparent compression are kept.
- The `apfs` command alone is not enough: `create` formats only an empty
  volume, and `pack <dir> --fs apfs` has no size or case-sensitivity option
  and writes only a `.dmg`. A small Go program calling the library is needed.
- `apfs extract IMAGE -C DIR --preserve-meta --xattrs --metadata-root META`
  copies the current seed out with its ownership and extended attributes, so
  the tree can be rebuilt into a larger container. Like apfsprogs, it reads
  images directly and needs no root or mount.

The idea is to grow by rebuilding: extract the current seed, rebuild it at the
target size with the same volume UUID, Data role and case sensitivity, then
pack it as `.dbr`. Keeping the UUID avoids the defconfig change and kernel
rebuild, but the result is still a new seed: its hash and `seed.json` /
`seed-build.json` change, and a persistent store bound to the old seed will
not resume on it.

Risks that must be cleared before an owner boot:

- The writer targets macOS 15, 26 and 27, not iPadOS. iPadOS Data volumes can
  carry per-file data-protection classes and iOS-specific feature flags that
  it may not write; the current seed has not been checked for them.
- A rebuild is not a resize: inode numbers and the on-disk layout change,
  where `diskutil apfs resizeContainer` keeps every object.
- The project's GitHub repository returned 404 when this was written (the
  source is still on the Go module proxy), and it is a v0.x release.

Before use, diff the rebuilt tree against the original (paths, sizes, hashes,
mode, uid/gid, extended attributes and flags), run `apfsck`, then the seed
checks and the preflight, as for any other new seed.

### Payload, image and preflight

The T3a configuration is the volatile-Data fallback image: root from the
verified eMMC windows, a RAM Data seed, touch with HID, all eight cores at the
top frequency rows, and no diagnostic deadline. The daily image is the
persistent-store p8 in section 6a; its arguments now live in `board.toml`.

```sh
cd UniXNU-gta4l
ARGS="sheng-pmgr=2 gta4l-sample=450 offline-key-events=1 aks=1 -no_corpses
armcpu-timer-intid=19 sheng-smp=1 cpus=8 armcpu-self-ipi=1 armcpu-spi-ipi=1
armcpu-spi-ipi-base=536 armcpu-clock-probe=1 gta4l-touch=1
gta4l-touch-spimode=3 gta4l-touch-hid=1 gta4l-touch-poll=1 gta4l-touch-reset=1
gta4l-emmc-runcache=0 gta4l-cpufreq=1 sheng-touch-hid=1 dk=0"
python3 -B scripts/build-gta4l-diagnostic-payload.py \
  --unixnu ../UniXNU --uefi ../Mu-Silicium --kernel "$OUT/kernel/kernel.macho" \
  --unique-chip-id "$UNIQUE_CHIP_ID" --diagnostic emmc-block-3-root-data \
  --payload-size-mib 80 --data-ramdisk SEED.dbr --data-seed-manifest seed.json \
  --data-seed-report seed-build.json --skip-setup-additions ADDITIONS_DIR \
  --require-launchd-policy --trust-cache original-static-system.bundle \
  --owner-trust-cache $(printf -- '--kernel-arg=%s ' $ARGS) \
  --output out/gta4l/image/payload.img
python3 -B scripts/package-gta4l-diagnostic.py \
  --baseline BASELINE.img --baseline-sha256 BASELINE_SHA --baseline-bytes BASELINE_BYTES \
  --payload out/gta4l/image/payload.img \
  --payload-sha256 "$(sha256sum out/gta4l/image/payload.img | cut -d' ' -f1)" \
  --expect-diagnostic emmc-block-3-root-data --output out/gta4l/image/boot.img
```

`ARGS` holds only the image-specific arguments; the builder adds the
`[payload] kernel_args` of `board.toml` and the diagnostic personality. Add
`--kernel-arg=gta4l-log=1` (and, for a deadline panic,
`--kernel-arg=gta4l-deadline=480`) when the boot must keep its `dmesg` in the
eMMC window; see [storage.md](storage.md#log-window). It
copies the device checkout to a temporary directory, runs `unixnu build
payload` there and copies the result out, so it writes into
`$OUT/payload/` as an intermediate step: do not run two builds that share
one `UniXNU/out/` at the same time. `scripts/check-gta4l-boot-image.py`
validates the packaged image; `package-gta4l-diagnostic.py` writes a
`boot.img.manifest.json` next to it with every input hash.

The diagnostic personality adds `gta4l-emmc-block=3 gta4l-emmc-windows=1
gta4l-emmc-verify=1 gta4l-emmc-dma=1 gta4l-emmc-root=1`. Argument meanings are
in [boot-arguments.md](boot-arguments.md).

Before any write, run `scripts/check-gta4l-preflash.py` against the exact
kernel, payload, boot image and final storage audit. The seed arguments are
the same files passed to the payload builder.

`--negative-source` feeds the G1 negative control, which proves the format
gate is not vacuous: `scripts/check-gta4l-format.py --expect-fail` must report
at least one `-Werror=format` error for it. The recorded file is the S5z
`kern_exec.c` with the `m1=%s` summary bug. Without it, any copy of the
patched `$OUT/tree/.cache/xnu-work/bsd/kern/kern_exec.c` with one deliberate
format mismatch serves the same purpose; record which file you used, and keep
it outside every repository.

```sh
UNIXNU_TOOLCHAIN=/opt/unixnu-linux python3 -B scripts/check-gta4l-preflash.py \
  --kernel "$OUT/kernel/kernel.macho" \
  --boot out/gta4l/image/boot.img \
  --payload out/gta4l/image/payload.img \
  --audit out/gta4l/storage-abi-final \
  --negative-source "$NEGATIVE_KERN_EXEC" \
  --seed SEED.dbr --seed-manifest seed.json \
  --seed-report seed-build.json --seed-build-report seed-build.json \
  --rung t2-touch --out out/gta4l/image/preflight.json
```

It prints `PASS` or `FAIL` per gate and ends with
`report out/gta4l/image/preflight.json pass=True`; any `FAIL` blocks the
image. The report binds the BOOT and kernel hashes and has no override; the
T3a image passed 29/29 gates. Then follow [flashing.md](flashing.md): only
BOOT is written, with a full readback, and only the owner boots the tablet.

### 6a. Finalized persistent-store image (p8)

The persistent Data image qualified for hardware is built from these public
revisions: UniXNU `46dfb8c` (branch `persistence/userdata-store`; it carries the
clean-build fixes and the display-audit D GopFramebuffer pin `5d28aff`),
RamBlock
`33ed000` (branch `persist/v2-double-buffer`) and the VerifiedRoot kit
`def0266`. It uses the fair gate, DDR52 with ADMA, write-through persistence,
verify off and no timing ring. Since the release-fit change `board.toml`
carries this argument list, so the release payload is the same image; `ARGS`
below still lists it explicitly for a diagnostic rebuild, and the builder
drops the board copy of a key that `--kernel-arg` also passes.

```sh
cd UniXNU-gta4l
ARGS="sheng-pmgr=2 offline-key-events=1 aks=1 -no_corpses armcpu-timer-intid=19
sheng-smp=1 cpus=8 armcpu-self-ipi=1 armcpu-spi-ipi=1 armcpu-spi-ipi-base=536
armcpu-clock-probe=1 gta4l-touch=1 gta4l-touch-spimode=3 gta4l-touch-hid=1
gta4l-touch-poll=1 gta4l-touch-reset=1 gta4l-emmc-runcache=0 gta4l-cpufreq=1
sheng-touch-hid=1 dk=0 gta4l-data-persist=3 serial=3 debug=0x14e keepsym=1 -v
fb-base=0x5c000000 fb-width=1200 fb-height=2000 fb-stride=4800 panel-rot=270
offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4
offline-legacy-gop=1 offline-legacy-unit-scale=1 offline-legacy-pm=1
offline-legacy-validate=1 offline-legacy-transfer=1 offline-legacy-cpu-present=1
sheng-vsync=60 sheng-vsync-fixed=1 gta4l-data-canary=2 gta4l-store-verify=0
gta4l-emmc-ddr52=2"
python3 -B scripts/build-gta4l-diagnostic-payload.py \
  --unixnu ../UniXNU --uefi ../Mu-Silicium \
  --diagnostic emmc-block-3-root-data \
  --data-ramdisk SEED.dbr --data-seed-manifest seed.json \
  --data-seed-report seed-build.json --skip-setup-additions ADDITIONS_DIR \
  --require-launchd-policy --trust-cache original-static-system.bundle \
  --owner-trust-cache --unique-chip-id "$UNIQUE_CHIP_ID" \
  --kernel "$OUT/kernel/kernel.macho" --owned-memory-size 0x7c000000 \
  $(printf -- '--kernel-arg=%s ' $ARGS) \
  --output out/gta4l/image/payload.img
python3 -B scripts/package-gta4l-diagnostic.py \
  --baseline BASELINE.img --baseline-sha256 BASELINE_SHA --baseline-bytes BASELINE_BYTES \
  --payload out/gta4l/image/payload.img \
  --payload-sha256 "$(sha256sum out/gta4l/image/payload.img | cut -d' ' -f1)" \
  --expect-diagnostic emmc-block-3-root-data --output out/gta4l/image/boot.img
```

The image on disk was built before the tests-only RamBlock re-pin; rebuilding
with `33ed000` reproduces kernel `e08e9c17` exactly. It produced payload
`a932be7d` and BOOT `c35fad96`, and passed 29/29 preflight against the exact-kernel audit
`storage-abi-q6-final` (190/181), and was written once to BOOT only with full
readback (p69 `cee06047`). The owner booted it; the read-only audit at 98%
battery found 373,347 pages (+2,526), all two-copy, 0 single-copy, 0 bad CRCs
and 0 regressed or missing, with 965,610 cumulative sequence advances
(+31,074) and record SHA-256 `bd7c0f72`. p69, the chunked SHNGROOT, the canary
and every protected region matched. The image has no timing ring, so there is
no `rk` to check. The same kernel with the 10x30 s ring booted as q6 and
audited exactly (370,821 pages, 934,536 advances).

Only the kernel hash is reproducible from the pinned revisions. The payload
and BOOT hashes also cover per-installation inputs (chip ID, trust cache and
Data seed), so they differ on a rebuild with different inputs.

## 7. Release packaging

`scripts/package.sh` is the verbatim UniXNU `templates/package.sh` and reads
`[package]` and `[bootimg] dtb` from `board.toml`:

```sh
scripts/package.sh --check --os 17                    # deps, preflight, patches
scripts/package.sh --os 17 --uefi ../Mu-Silicium      # full release flow
```

`board.toml` sets `[payload] size_mib = 80` for both profiles (the ramdisk
loads at `0x41000000` and 80 MiB ends at the SMEM reservation `0x46000000`; a
larger payload makes Samsung ABL enter Download Mode),
`[payload.adt] owned_memory_size = "0x7c000000"` and the p8 daily arguments, so
`release` builds the same kernel and payload contents as section 6a. The
per-installation inputs are passed on the command line (or through
`[build]` in `unixnu.local.toml`):

```sh
GTA4L_STORAGE_ABI_DIR=../UniXNU-gta4l/out/gta4l/storage-abi-release \
  scripts/package.sh --os ipados-17.7.11-21H461 --no-deps \
  --uefi ../Mu-Silicium \
  --data-ramdisk 6G-SEED.dbr \
  --owner-trust-cache original-static-system.bundle \
  --unique-chip-id "$UNIQUE_CHIP_ID"
```

On a fresh checkout the first release links bootstrap stubs (section 4) and
must not be flashed: audit its kernel, then rebuild with
`GTA4L_STORAGE_ABI_DIR` pointing at that audit. The Data seed must be the one
the installed store is bound to; `gta4l-data-persist=3` refuses another seed.

`release` writes `boot/boot.img`, `payload/payload.img`,
`kernel/kernel.macho` and `package.manifest.json` under `$OUT`. `verify`
refuses a boot image over `boot_partition_bytes` or a command line of 1000
bytes or more.

The 2026-12-05 host run (UniXNU `24593a9`, RamBlock `33ed000`,
`gta4lunix/Mu-Silicium` `4a6084d`) produced kernel `e08e9c17` (reproducing the
p8 kernel), payload `3fb1d284` (83,886,080 bytes) and BOOT `9703bb6a`
(85,696,512 bytes); `verify` passed. `check-gta4l-boot-image.py` passed, the
exact-kernel QEMU storage audit matched `e08e9c17` (190 slots, 181 bindings)
in `out/gta4l/storage-abi-release-24593a9`, and
`check-gta4l-preflash.py --release --package-manifest $OUT/package.manifest.json`
passed 34/34 gates. The image was then written once to BOOT only with full
readback at 100% battery (pre p69 `cee06047` → post `9ceca7e7`); the image
region, the tail and every protected region matched. The owner booted it and
used iPadOS normally. The read-only audit at 99% battery found 375,967 pages
(+2,620), all two-copy, 0 single-copy, 0 bad CRCs and 0 regressed or missing,
with 992,366 cumulative sequence advances (+26,756) and record SHA-256
`94a99019`; p69, the chunked SHNGROOT, the canary and every protected region
matched. The image has no timing ring, so there is no `rk` to check.

The 2026-12-07 rebuild from `main` (after the log-window merge, window off and
no deadline) produced kernel `d608d7c9`, payload `ddaafe20` and BOOT
`8a83e00c` (85,696,512 bytes, 936-byte command line), passed the exact-kernel
QEMU storage audit `d608d7c9` (190 slots, 181 bindings) and the 37-gate
release preflight. Host-qualified, not flashed.

A clean-path rebuild from fresh public clones under `/tmp/release-neutral`
(UniXNU `f250dae`, device `b67bb4e`, `gta4lunix/Mu-Silicium` `4a6084d`) also
passed `verify`: kernel `cd588e7c`, payload `64c2fec3`, BOOT `a825c37c`
(85,696,512 bytes), and `check-gta4l-boot-image.py` passed. The kernel differs
from `e08e9c17` because XNU embeds source paths, so byte-identical kernels
require the same checkout path. This run used the qualified `e08e9c17` kernel
and its audit as the staged previous-kernel input; the pass-1 bootstrap
archives for the block and Legacy display paths still need a previous kernel
to build real members. Treat the clean-path artifact as host-qualified, not
flashable, until that bootstrap path is complete.

The clean rebuild fixed four public-checkout gaps: the ArmCpu and DarwinBoot
commits are now published on the forks' `gta4l` branches, the toolchain builds
unifdef 2.12 (Debian's 2.10 rejects `pfvar.h`), `[firmware] submodules` now
initializes `Binaries`, and the archive link checks accept bootstrap reports.
A boot image for publication must be built under a neutral path such as
`/tmp/release-neutral` or `/src`, because firmware PE debug data embeds the
build path.

**Display audit A1.** GopFramebuffer `144e7c3`
(branch `display/audit-fixes`, pinned by UniXNU `9169a55`) carries the audit
hygiene fixes: the `PE_current_console` success test for the panic marker, a
fail-closed accepted-swap table (a ninth pending swap is refused with
validation reason 6), shadow-buffer release, one scanout prepare per CPU
frame, and once-parsed per-frame boot arguments; the probe releases its
phase-4 `ranges`/`memory` references. Host gates passed:
`Test/request-state.c` under clang, gcc and ASan/UBSan, the legacy-display
ABI builder, and the board display tests. The release build produced kernel
`6b840340` (A1 archive `b0cf2002`), payload `422006af` and BOOT `9a9cc7db`
(85,696,512 bytes) with the p8 command line (49 tokens, 878 bytes); the QEMU
storage audit `out/gta4l/storage-abi-display-a1b` found 190 slots/181
bindings, and `check-gta4l-preflight.py --release` passed 34/34. The
host-qualified run used a placeholder chip seed; the flash candidate built
with the private device seed has the same kernel and audit, payload
`78e93428` and BOOT `7c691998` (85,696,512 bytes), and its own 34/34
preflight in `out/gta4l/display-a1/preflight-flash.json`. It was written
BOOT-only at 100% battery under the owner's new test recovery
(`3.7.1_12-gta4l`): p69 `9ceca7e7` became `2a506bfd`, the image region reads
`7c691998`, and the tail, EFS, sec_efs, manifest and both vroots are
unchanged. The owner's new RECOVERY image (`f759656c`) was pinned for the
run and is unchanged. The owner booted the image once and reached SpringBoard
with no observed display defects. A read-only audit under the original TWRP
found record SHA-256 `7b870597`, 379,303 committed pages (all two-copy, 0 bad
CRCs, 0 regressed or missing; +3,336 pages over the 375,967-page release
audit), 1,017,756 sequence advances against the pre-release snapshot
(`records-device-after-patch.bin`), and the canary, store header, full padded
SHNGROOT, GPT, BOOT and every protected region matching. The session length
is unknown, so the advance count is not a rate. `unixnu` checks out the UniXNU gitlink, so the
catalog revision and gitlink must move together: the first attempt, which
changed only the GopFramebuffer worktree, built the old driver.

**Display audit A2 (written, boot pending).** GopFramebuffer `48874db`
defaults the first-frame pixel scans off (`gta4l-fb-scan=<n>` opts in). The
probe publishes its accepted-client table under an `IOLock` with release
increments and acquire loads, dedups by object and refuses to overwrite a
live slot; the Legacy display builder checks that the 256-slot vtable copy
covers the compiler-qualified 186-slot `IOUserClient` base and the wrapped
slots 168/175. The release build produced kernel `a7cb01ac` (archive
`ef5b1f36`), payload `9f2ccd3e` and BOOT `50381dfd` (85,696,512 bytes); the
exact-kernel audit `out/gta4l/storage-abi-display-a2` has 190 slots and 181
bindings and the 34/34 preflight passed. The image was written BOOT-only at
100% battery: p69 `2a506bfd` became `e3f83f9c`, the image region reads
`50381dfd`, and the tail, RECOVERY, EFS, sec_efs, manifest and both vroots
are unchanged. The owner booted it and reported the test finished with no
display defect; the post-boot store audit was skipped at the owner's request.
The owner then changed RECOVERY again; RECOVERY is owner-managed and is not
pinned across boots.

**Display audit B (written, boot pending).** GopFramebuffer `2cab548` maps
the scanout with write-combining (Normal-NC; `gta4l-fb-wc=0` escapes), keeps
up to four Copyback-cached IOSurface maps with one PoC D-cache invalidate per
frame (`gta4l-fb-cached=0` escapes), and adds a 64-byte non-volatile
`ldp`/`stp` copy/fill path with scalar volatile tails (no FP/SIMD). The
release build produced kernel `d30f8356` (archive `c3accb24`), payload
`270e56e5` and BOOT `dabab686` (85,696,512 bytes); the exact-kernel audit
`out/gta4l/storage-abi-display-b` has 190 slots and 181 bindings and the
34/34 preflight passed. It was written BOOT-only at 100% battery: p69
`e3f83f9c` became `c493a0f4`, the image region reads `dabab686`, and the
tail, EFS, sec_efs, manifest and both vroots are unchanged; the owner-managed
RECOVERY was unchanged by the write. It is not booted. The release image
records but does not print the copy counters, so the A/B copy-time numbers
need a diagnostic image.

**Phase B measurement image (written, boot pending).** Kernel `09f663a2`
(archive `bd343d15`), payload `f42b0461`, BOOT `34c42668` (85,696,512 bytes);
the command line is 50 tokens/897 bytes with `gta4l-deadline=900`, the
exact-kernel audit `out/gta4l/storage-abi-display-measure` has 190 slots and
181 bindings, and the 34/34 preflight passed. It was written BOOT-only at 92%
battery: p69 `c493a0f4` became `3a41a832`, the image region reads `34c42668`,
and the protected regions are unchanged; the owner-managed RECOVERY was
unchanged by the write. The owner booted it; at `up=926` the panic printed
`cp=670/4325/12798/4619`: 670 frames, last 4.325 ms, max 12.798 ms, mean
4.619 ms. Against the ~143-285 ms per-swap baseline this is about 31-62x
faster, in the expected range. The live GOP scanout is still not synchronized
to the panel, so the same tearing as before remains; removing it needs
panel/vblank-synchronized presentation, not just a GPU driver.

**Display audit C (written, boot pending).** GopFramebuffer `37d6b8d`
accepts a full-frame canvas different from the display and scales it
nearest-neighbour (1536x2048 -> 1200x2000; repeated source rows reuse the
previous output row); 1:1 frames keep the B fast path, and the GPU offer and
differential copy stay 1:1. The refresh gate now publishes 15..240 Hz and
fixed 60 Hz with `sheng-vsync-fixed=1`. The release build produced kernel
`e6a4933f` (archive `56db182a`), payload `a363ae5a` and BOOT `d4ba8259`
(85,696,512 bytes); the exact-kernel audit
`out/gta4l/storage-abi-display-c` has 190 slots and 181 bindings and the
34/34 preflight passed. It was written BOOT-only at 97% battery: p69
`3a41a832` became `fb4f8c37`, the image region reads `d4ba8259`, and the
tail, EFS, sec_efs, manifest and both vroots are unchanged; the owner-managed
RECOVERY was unchanged by the write. The owner enabled Display Zoom and
rebooted; C did not reach SpringBoard (no SpringBoard after more than five
minutes). The audit traced it to request fields 816/820: the original family
writes its display dimensions there (+5808/+5812), so they are destination
fields, and C compared the 1536x2048 source rectangle against 1200x2000 and
rejected the frame. D corrects the geometry decoder.

**Display audit D (geometry correction).** GopFramebuffer `5d28aff` decodes
the source full-frame rectangle from request +17 and the destination from
+81 in one helper used by validation and presentation; 816/820 stay
destination-only. Any bounded full-frame source (1..16384 per axis) is
accepted and scaled to 1200x2000; native frames keep the B fast path. Tests
cover packed 1200x2000, 1536x2048, 800x600, 2160x1620 and 2048x1536
requests, the rejection cases and a full-size 1536x2048 -> 1200x2000 scaler
with sampled markers. The release build produced kernel `000756c3` (archive
`6a5dcada`), payload `fd61346e` and BOOT `b0f4151b` (85,696,512 bytes); the
exact-kernel audit `out/gta4l/storage-abi-display-d` has 190 slots and 181
bindings and the 34/34 preflight passed. It was written BOOT-only at 100%
battery: p69 `fb4f8c37` became `2c210205`, the image region reads `b0f4151b`,
and the tail/EFS/sec_efs/manifest/vroots are unchanged; the owner-managed
RECOVERY was unchanged by the write. The owner booted D with the saved Display
Zoom preference: it reaches SpringBoard, so the C geometry rejection is fixed,
but the zoomed UI is stretched vertically. The audit traced the canvas to the
inherited iPad Pro ADT (`artwork-device-subtype=2732`, scale 2): Apple's
MobileGestalt `AvailableDisplayZoomSizes` provider offers 2048x2732 (Standard)
and 1536x2048 (Zoomed), both 3:4, while the GOP panel is 1200x2000 (3:5), so
the full-panel copy scales each axis differently. Phase E replaces the 2732
table pair in `dyld_shared_cache_arm64.11` with 1200x2000 and 900x1500 through
the existing signed-text fixup mechanism; it is built as E below.

**Display audit E (Zoom aspect, payload-only).** Two signed-text fixups in
`dyld_shared_cache_arm64.11` replace the subtype-2732 table pair: Standard
`2048x2732` becomes `1200x2000` (native) and Zoomed `1536x2048` becomes
`900x1500` (4/3, both 3:5). The fixups are at file offsets `0x587944` and
`0x587954`; the original bytes and the post-swap geometry are checked by
`scripts/check-gta4l-text-fixups.py` (13/13, including the built payload).
The kernel and driver are unchanged from D (`000756c3`); the release build
produced payload `a5d378b7` and BOOT `8d9264a8` (85,696,512 bytes). The
34/34 preflight passed against the D kernel audit and the boot-image check
passed; the command line stays 49 tokens/878 bytes. Written BOOT-only at 99% battery: p69 `2c210205` became `0ed2505a`, the
image region reads `8d9264a8`, and the after-image block, EFS, sec_efs,
userdata manifest and both vroots are unchanged. The owner was flashing
RECOVERY in the same TWRP session, so RECOVERY changed `d5268b74` ->
`5741d3df` by owner action; the BOOT write covered p69 blocks 0..20921 only,
the full p69 readback matched image+tail, and the script stopped at the
recovery check, so the post manifest/vroot checks were run separately and
matched. The owner booted it with the saved preference after a full reboot:
Settings shows **Zoomed** selected and the zoomed UI is **horizontally**
stretched (D was vertically stretched); widgets and icons measure about
1.37x wider than tall while the screen itself keeps the panel shape. The
tick is the client-reported selection, not independent proof of the saved
canvas; E4 measured the accepted frame as 900x2048 (below), so the visible
canvas was not the patched 900x1500. A static trace found that the kernel
applies a canvas only through a hardware scaler object at +5656, which this
port does not provide; the canvas remains a userland value, so the
remaining mismatch is between the frame QuartzCore renders and the canvas.
The E4 diagnostic image records the last accepted swap's
rect0/rect1/surface geometry. Taps were observed to land correctly with the
full-panel scaled canvas. The patched Standard mode is native 1200x2000 and
is the undistorted resting choice until the scaled path is fixed.

**Display audit E4 (Zoom geometry diagnostic).** The probe records the last
accepted swap's scaled/native counts, `rect0`, `rect1`, the destination
from request 816/820 and the surface width/height/stride. The shipped panic
field is `z=<scaled>/<native>:<rect0>/<rect1>/<dest>/<stride4>`; the surface
width and height are captured but the format prints only the stride. The
diagnostic build (archive `835db792`) uses the E payload plus a temporary
`gta4l-deadline=900`: kernel `d29d4d3d`, payload `31c107db`, BOOT `957d10c7`
(85,696,512 bytes), command line 50 tokens/897 bytes. The exact-kernel audit
`out/gta4l/storage-abi-display-e4` (190 slots/181 bindings), the 34/34
preflight and the boot-image check pass; the text-fixup check passes 13/13
and the `z=` format is present in the kernel. Written BOOT-only at 99%
battery: p69 `0ed2505a` became `e08c1e20`, the image region reads `957d10c7`,
and the after-image block, EFS, sec_efs, RECOVERY, userdata manifest and both
vroots are unchanged; the full p69 readback matched image+tail and staging
was removed. The deadline is diagnostic only and is removed from `board.toml`
before the record commit.

The owner booted it. At `up=929` the deadline panic printed
`z=16/0:900x2048/1200x2000/1200x2000/960`: 16 scaled and 0 native
observations, source `rect0` 900x2048, destination `rect1` and the request
words 1200x2000, surface stride 3840 B (960 px). The surface width/height
were captured but not printed. The mixed source predicts
`(1200/900)/(2000/2048) = 1.365x` horizontal stretch, matching E's photo,
and rules out the earlier hypothesis that the frame was the patched
900x1500 canvas. The 900 width is the patched Zoomed width; the 2048 height
is the stock (pre-patch) Zoomed height 1536x2048 and is not a value in the
patched table, so the height came from a source E did not update. The
read-only E5 audit (below) shows that the saved preference is itself
900x2048; the E4 frame is the saved canvas, not a reused surface. The
kernel canvas fields (+6280/+6284, flag +6294) and the actual surface
extent remain unmeasured. The deadline policy is now 480 s for geometry
diagnostics; 900 s is reserved for frame/time-series measurements.

**Display audit E5 (saved canvas and MobileGestalt cache, read-only).** With
the tablet in TWRP and Data unmounted, the 6 GiB Data store was reconstructed
read-only on the host attached to the device. The epoch-1 header matched
`e2a11fdd`; the 48 MB record area held 405,717 committed pages, all with two
valid record copies and 0 bad CRCs, and the selected 4 KiB slots were overlaid
on the known 6G seed. The reconstructed APFS image was read with the apfs-fuse
library. The saved
`mobile/Library/Preferences/com.apple.iokit.IOMobileGraphicsFamily.plist` is
an 83-byte binary plist stored in a data stream: `canvas_width = 900`,
`canvas_height = 2048`. The file was created and last written at the same
APFS time (the device clock read 2026-11-25 16:17:29Z, about nine minutes
before the MobileGestalt cache). The IOMobileFramebuffer user-client setter
writes those two keys with `CFPreferencesSetAppValue` against
`com.apple.iokit.IOMobileGraphicsFamily` and then sends selector 53, so the
caller passed exactly 900x2048. The MobileGestalt cache holds only the
artwork traits (`ArtworkDeviceSubType = 2732`, `ArtworkDeviceScaleFactor = 2`,
iPad Pro 12.9-inch 2nd generation); it does not cache the zoom sizes. The
`libMobileGestalt` `copyAvailableDisplayZoomSizes` path also calls
`IOMobileFramebufferGetCanvasSizes`; the stock 2048 height is therefore
still attributed to the kernel/device-tree canvas-size source that E did not
patch, not to the saved preference alone. No Data or preference write was
made. The next trace is that canvas-size source; the preference must not be
edited or deleted.

**Display audit E6 (canvas-aspect setter fix, payload-only).** The E5 result
showed the userland IOMobileFramebuffer setter persists the caller's
900x2048 pair. E6 patches the setter at `0x1b63d3c7c` in
`dyld_shared_cache_arm64.17` (file offset `0x2b5fc7c`) to ignore the passed
height and derive it from the width with the 3:5 panel aspect:
`w8 = w9 * 5 / 3`, so 900 becomes 1500 and 1200 becomes 2000. The
replacement branch uses a 20-byte cave in the image's Mach-O `__TEXT`
header padding (`0x1b63cf840`, file offset `0x2b5b840`); the cave returns to
the `stp`. The saved preference is not edited: the next setter call
overwrites `900x2048` with `900x1500` in the client state and the
preference. The text-fixup checker now expects ten entries (the two E table
fixups, the setter branch and two cave entries); it passes with the
extracted caches and the built payload. The kernel stays `d29d4d3d` (the E4
probe change, no deadline). The release build produced payload `76430c33`
and BOOT `41ec85fc` (85,696,512 bytes), command line 49 tokens/878 bytes.
The exact-kernel audit `out/gta4l/storage-abi-display-e4` still matches
`d29d4d3d`; the preflight is 34/34, the boot-image check passes with the new
payload, and the text-fixup check passes 10/10. Written BOOT-only at 99%
battery: p69 `e08c1e20` became `b14322c6`, the image region reads `41ec85fc`,
and the after-image block, EFS, sec_efs, RECOVERY, userdata manifest and both
vroots are unchanged; the full readback matched image+tail and staging was
removed. RECOVERY is owner-managed and was unchanged by the write. The owner
booted it and reports the zoomed UI is **uniform**: the horizontal stretch is
gone. It looks **pixelated**, which is the expected 4/3 upscale of the
900x1500 canvas to 1200x2000 through the nearest-neighbour CPU scaler, not a
geometry fault. The geometry goal is met. A quick touch test found taps
landing correctly, so the uniform 4/3 path has no touch regression. The
read-only post-boot read-back below (E6b) confirms the saved preference is
now 900x1500. If a later boot ever shows the old stretch, opening Settings ->
Display Brightness & Size -> Display Zoom and selecting Zoomed triggers the
patched setter.

**Display audit E6a (stock-cache check through the gta4lunix TWRP APFS
mounts, read-only).** The APFS OS/SystemOS mounts are **exclusive to our
gta4lunix TWRP image**; stock or upstream TWRP does not expose the UniXNU
containers. Android `/data` support remains in the same image. With userdata
starting with `SHNGROOT`, the OS volume mounts at `-s 0x104400 -v 0` and
SystemOS at `-s 0x16a600000 -v 0`, both read-only; the SHNGDATA store is not
exposed. Both mounted cleanly read-only, listed `private-dir/` and `root/`,
and unmounted cleanly. `ro.twrp.version` should read `3.7.1_12-gta4lunix`; if
it still reads `3.7.1_12-gta4l`, only the ID-only rebuild has not been flashed
and the APFS support is already in the running image. See
[storage.md](storage.md#twrp-apfs-access) for the mount forms.

SystemOS's
`dyld_shared_cache_arm64.17` (115,261,440 bytes, SHA-256 `327888d1dffcb0041c836b533f295ceb8c87b70f4698d009636d11b88ef7c7d3`)
and `.11` (111,951,872 bytes, SHA-256 `52a53135221ec94a15404877d57de51031e08451fc7daf0bc94bc19fe22a7ce6`)
match the host 21H461 extraction byte for byte. The 16 bytes at `0x2b5fc7c`
are `28 00 79 1e e8 27 00 29 48 93 1a 90 08 a9 47 f9` in `.17`: the first
word is the original setter `fcvtzu w8,d1` and the second is the
`stp w8,w9,[sp]` the E6 cave returns to. The same offset in `.11` reads
`20 00 20 d4 ...`; it is not the setter, which is in `.17`. Because the whole
files match, the device also holds the 20 zero bytes at the cave
(`0x2b5b840`) and the original E-table bytes at `0x587944`, so the payload
fixups apply to exactly the caches the device runs. The mounts are for
stock-file verification, not runtime logs: the unified logs, crash reports
and the IOMobileGraphicsFamily preference live on Data; E6b below reads the
preference through the E5-style reconstruction. No write, wipe or format was
performed, and this read-only check does not show whether the E6 setter
fired; the E6 boot above shows the canvas correction took effect.

The same read-only session read the manifest directly from userdata: magic
`SHNGROOT`, version 2, root-image size `0x2339e5000` (9,455,947,776 bytes).
Entries start at `0x18` and are `0x80` bytes; the OS window is at `0x100000`,
SystemOS at `0x16a600000`, and the two vroot records follow. OS is UUID
`04769D26-2CA0-4825-B443-E2E5F88300F2`, role System, label
`DawnUpdate21H461.J120J121J207J208OS`, no FileVault and unsealed. SystemOS is
UUID `8846FE78-2910-4297-AF97-D59BB6F8FC16`, no specific role, label
`DawnUpdate21H461.J120J121J207J208SystemCryptex`, no FileVault and sealed.
These match `board.toml`, the window-policy constants and the probe's
expected identities; no offset, UUID, label, role, sealing or encryption
state changed. The layout table is in
[storage.md](storage.md#shngroot-layout-device-verified).

**Display audit E6b (saved Zoom preference after the E6 boot, read-only).**
With the tablet in TWRP and Data unmounted, the current 6 GiB store was read
read-only and its selected slots were overlaid on the E5 Data image on the
attached host; only the small plist was extracted. The store header is v2,
epoch 1, seed `b4a50481`, CRC ok. The record area holds 411,146 committed
pages, all with valid CRCs: 5,429 more than E5, with 14,331 selected-slot
changes. The canary matched before and after the overlay. The saved
`mobile/Library/Preferences/com.apple.iokit.IOMobileGraphicsFamily.plist` is
83 bytes (SHA-256 `25abb8d2...`) with `canvas_width = 900`,
`canvas_height = 1500`, so the E6 setter replaced the old 900x2048 pair.
No Data or preference write was made: the device was only read, and the
reconstructed image stayed on the attached host. This confirms the uniform
4/3 Zoom and the pixelation explanation above.

### 7a. GitHub Actions beta release pipeline (`.github/workflows/package.yml`)

`.github/workflows/package.yml` builds the iPadOS 18.7.12 (22H390) beta release
from clean public checkouts on `macos-26` inside the neutral directory
`/tmp/gta4l-ci` so no local user directory, hostname or runner workspace path
appears in the firmware PE/PDB debug data, kernel, payloads, manifests or TWRP
zips.

The workflow pins `gta4lunix/UniXNU` (`e6176d38ad6b5d05decaba19cd2b764ef0876ee2`)
and `gta4lunix/Mu-Silicium` (`4a6084d995c1f60f371ba621d592d864eb737b8a`),
applies the tracked component patches under `patches/components/`
(`DarwinBoot/gta4l-ngpuadd3.patch`, `UniXNU/gta4l-payload-ngpuadd3-mbr.patch`,
`Mu-Silicium/gta4l-panel-args-dxe.patch`, `ArmCpu/gta4l-spi-route.patch`), and
produces the full 22H390 beta stack:

- **Seven Apple staged apps** (`AppStore`, `Camera`, `Files`, `MobileSafari`,
  `MobileSMS`, `Photos`, `VoiceMemos`) via `gta4l-staged-apps.patch` and
  `staged-apps=1`.
- **NativeMetal Adreno 610 GPU bundle** (`scripts/build-gta4l-native-metal.py`)
  and **Wi-Fi userspace `wpa_supplicant` 2.12** (`scripts/build-gta4l-wifi-supplicant.py`).
- **Rootless jailbreak environment** (`scripts/build-gta4l-jailbreak.py --fetch`):
  Procursus bootstrap 1900, Sileo 2.5.1, patched TrollStore Lite 2.1.1,
  `ldid`, `libkrw0-tfp0`, ElleKit 1.2 and PreferenceLoader 2.2.8 merged into
  an 80 MiB-fitting `NGPUADD3` addon (`jb.addon`) and trust bundle
  (`jb-trust.bundle`).
- **Clean 22H390 max-size APFS Data seed** (`scripts/build-gta4l-data-seed-18.py`,
  5,733,728,256 B / 1,399,836 pages) with Skip-Setup, SpringBoard sleep-off
  keys and persona/keybag directories.
- **Two-pass 22H390 kernel** with QEMU TCG storage-ABI audit
  (`scripts/audit-gta4l-storage-interface.py`) and AMFI CE stack patch
  (`scripts/patch-amfi-ce-stack.py`).
- **First-boot (`gta4l-data-persist=2`) and second-boot (`gta4l-data-persist=3`)
  boot images** plus **flashable TWRP zip installers**
  (`scripts/build-gta4l-twrp-zips.py`):
  `gta4l-ipados18-first-boot-and-userdata.zip` and
  `gta4l-ipados18-second-boot.zip` (see [flashing.md](flashing.md)).

Before uploading artifacts, the workflow runs
`scripts/check-gta4l-release-privacy.py --strict-no-runner` across every
release boot image, firmware FD, payload, manifest, report and TWRP zip to
block any leaked home/runner path. No repository secret is required for public
beta builds: the workflow defaults `unique_chip_id` to `1122334455667788` for
`ipados-18.7.12-22H390` (and `8877665544332211` for `ipados-17.7.11-21H461`),
while still honoring `UNIXNU_UNIQUE_CHIP_ID` or the `unique_chip_id` dispatch
input if set. Optionally configure `GTA4L_OWNER_KEY_PEM` to preserve an
existing VerifiedRoot owner signing key across releases.

## 8. Host tests

Every `scripts/test-*.py` is a standalone host test; none touches a device.
The historical firmware-volume tests use the optional local fixture in
`proprietary-files.txt`. Set `GTA4L_FIRMWARE_FIXTURE` to override its location.
The fixture contains build paths: keep it private and never publish it.

```sh
for t in scripts/test-*.py; do python3 -B "$t" || echo "FAIL $t"; done
python3 ../UniXNU/scripts/porting-record.py check --device . --base origin/main
```

`test-gta4l-emmc-block.py` runs the full block-driver simulator and mutation
set and is by far the slowest. Tests that check wiring in the patched XNU
source or the linked kernel read the assembled tree under `../UniXNU/out/`,
so run them after a kernel build.
