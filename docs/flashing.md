# Flashing and booting

Each image is written to BOOT only and booted once by the person holding the
tablet. These rules kept the tablet recoverable through every diagnostic
image of the bring-up; keep them.

## Rules

1. **TWRP stays on RECOVERY.** Never write RECOVERY, EFS or sec_efs (CPEFS).
   Every device write needs the owner's explicit approval for the target
   partition and image hash. Existing installations get BOOT-only updates.
   For this handoff, check protected partitions with read-only hashes; do
   not create backup files. A new installation is separate work. RECOVERY is
   owner-managed during recovery experiments: a BOOT write verifies it is
   unchanged by that write, not against a stored hash.
2. **Preflight first.** Only an image whose `check-gta4l-preflash.py` report
   passes every gate and names the image's BOOT and kernel SHA-256 may be
   written (see [building.md](building.md#payload-image-and-preflight)).
3. **One write, one boot.** An image is written once and booted once. A
   consumed image is never booted or flashed again; the next attempt is a new
   image with its own preflight. This keeps every boot result tied to exactly
   one image.
4. **The holder starts every boot.** Tools and agents may prepare, write and
   verify an image, then hand the tablet back. They never issue `reboot`,
   `adb reboot`, `fastboot reboot` or an equivalent.
5. **Battery at least 20 %** and userdata unmounted in TWRP before a write.
6. **No identifiers in the repository.** Serial numbers, the unique chip ID,
   host names and addresses stay in local, untracked files.

## Installing iPadOS (userdata, one time per unit)

iPadOS is not in the boot image. Its root lives at the start of the userdata
partition as a SHNGROOT version-2 image: a 4 KiB manifest, the unchanged IPSW
`OS` and `Cryptex1,SystemOS` disk images as read-only windows, and the signed
`OS.vroot` and `SystemOS.vroot` VerifiedRoot tables as data objects. The
kernel reads it through the read-only eMMC driver and never writes it; Data
is a RAM seed inside the payload, so nothing persists across boots.

1. Sign the windows and build the image (see
   [building.md](building.md#3-board-inputs)):
   `./unixnu build userdata -D ../UniXNU-gta4l` writes
   `$OUT/userdata/userdata-root.img` and `userdata-root.json`. With the
   current policies it is 9,455,947,776 bytes; the userdata partition is
   23,484,415,488 bytes (LBA `0xe7fc00`–`0x3a3dfde`, 512-byte sectors).
   31,268,536,320 bytes is the whole eMMC user area, not the partition.
2. **Writing the image replaces Android's userdata.** Stop unless the owner
   has explicitly approved the separate userdata installation and the
   repository's recovery and EFS/CPEFS requirements are satisfied.
3. In TWRP, unmount userdata, push the image and compare its SHA-256 on the
   device, then write it to the start of `/dev/block/by-name/userdata` with
   `dd bs=4096 conv=fsync` and `sync`.
4. Read back exactly the image length and compare the SHA-256. Record the
   image hash, the hash of its first 4 KiB (the manifest) and the hashes of
   both `.vroot` objects. Every later BOOT write re-checks these read-only.

The kernel must embed the same window policies that signed these objects
(`out/gta4l/s5-policies/Gta4lEmmcBlockPolicies.h`), so build the userdata
image and the kernel from one `s5-policies` directory. Re-signing with
another key or generation means writing userdata again.

## Touch firmware

No separate step. A release boot image carries no panel firmware; the kernel
reads it at boot from the tablet's own vendor partition:

```
GPT -> super -> Android dynamic-partition metadata -> vendor -> /firmware/<name>.bin
```

The panel name comes from the bootloader's device tree through Mu-Silicium
(`gta4l-touch-nt-panel=<panel>`), the bytes are checked against the pinned
SHA-256 list, and the read is bounded by the GPT. Touch comes up about 25 s
after the 60 s touch thread starts.

`scripts/install-gta4l-touch-firmware.py` still exists as a fallback for a
tablet whose `super` cannot be read (for example a custom ROM with an EROFS
vendor image): it writes the same blobs into userdata's reserve as a container
the kernel uses when the vendor read fails. It is not needed on stock
firmware and can be skipped.

## BOOT write procedure (TWRP)

BOOT is `/dev/block/mmcblk0p69` on the reference unit, 100,663,296 bytes
(24,576 blocks of 4 KiB). Confirm with `readlink -f /dev/block/by-name/boot`
before the first write to a unit. The 18.7.12 images are 85,696,512 bytes
(20,922 blocks); older 17 images were 85,688,320 bytes (20,920 blocks).

1. Confirm TWRP and the device: `adb shell getprop ro.product.device` prints
   `gta4l`, `getprop ro.twrp.version` prints a version, and the battery
   capacity is at least 20.
2. Read-only close-out of the previous image: hash the whole BOOT partition and
   compare it with the post-write hash recorded for the image currently on the
   tablet. Hash RECOVERY, EFS, sec_efs, the userdata manifest block and both
   `.vroot` objects and compare them with their recorded values. Stop on any
   mismatch.
3. Push the image to `/tmp`, compare its SHA-256 on the device with the
   preflight report, then write exactly the image blocks and sync:
   `dd if=/tmp/boot.img of=/dev/block/mmcblk0p69 bs=4096 count=20920 conv=fsync && sync`.
4. Read BOOT back. The first `image_bytes` must hash to the image SHA-256, the
   tail after the image must be unchanged, and the full-partition hash must
   equal the predicted value (image + old tail). Re-hash the protected
   partitions and userdata objects from step 2.
5. Delete the staged image from `/tmp`, record the hashes next to the image,
   and hand the tablet back without rebooting it.

## Booting and reading results

Boot from TWRP's power menu or by power-cycling. Diagnostic kernels print a
compact panic screen when a `gta4l-deadline=SECONDS` argument expires or a
fault occurs; photograph it in full. The touch line is described in
[touch.md](touch.md#diagnostic-line). The daily T3a configuration has no
deadline and is judged by the screen: SpringBoard appears about six minutes
after power-on.

TWRP remains on RECOVERY. Returning to Android is a separate owner-approved
recovery operation; do not reuse a consumed diagnostic image.

## Flashable TWRP zip installers (18.7.12 beta)

For clean first-beta installations on SM-T505N (`gta4l`) and SM-T500 (`gta4lwifi`),
`scripts/build-gta4l-twrp-zips.py` (run automatically by `.github/workflows/package.yml`)
produces two flashable TWRP zip archives:

1. **`gta4l-ipados18-first-boot-and-userdata.zip`** — flashes the SHNGROOT v2
   `userdata-root.img` (`OS` + `SystemOS` + `OS.vroot` + `SystemOS.vroot`) by
   streaming gzip-compressed chunks directly to `/dev/block/by-name/userdata`
   (without extracting 10 GiB into `/tmp` RAM), verifies the manifest and both
   `.vroot` tables by readback SHA-256, computes the exact `Gta4lEmmcStore.c`
   Data-store offset for the live partition and zeroes the 4 KiB store header
   plus the dual commit-record area, then flashes `boot-first.img`
   (`gta4l-data-persist=2`) to `/dev/block/by-name/boot` with SHA-256 readback.
   Copy this zip to a **MicroSD card (`/external_sd`)** or **USB-OTG (`/usb-otg`)**;
   the installer refuses to run from `/data` or `/sdcard` because it overwrites
   `userdata`.
2. **First Boot** — reboot to System from TWRP and wait ~4–6 minutes until the
   iPadOS 18.7.12 home screen appears with the seven Apple apps (App Store,
   Camera, Files, Safari, Messages, Photos, Voice Memos), Sileo, TrollStore Lite,
   ElleKit 1.2 and PreferenceLoader 2.2.8. This initializes the persistent Data
   store (`SHNGDATA`).
3. **`gta4l-ipados18-second-boot.zip`** — return to TWRP (Volume Up tap, Volume
   Down tap, hold Power 3 s) and flash this zip (from MicroSD, USB-OTG or
   `adb sideload`). It verifies `SHNGROOT` and `SHNGDATA` on `userdata`, flashes
   `boot-second.img` (`gta4l-data-persist=3`) to `/dev/block/by-name/boot` with
   SHA-256 readback, and leaves `userdata` completely untouched for daily boots.

Neither zip ever writes `RECOVERY`, `EFS`, or `sec_efs`, and both enforce
device (`gta4l`/`gta4lwifi`) and battery (`>= 20%`) checks before writing.

If the image carried `gta4l-log=1`, the kernel kept its full `msgbuf` in the
16 MiB window at the end of `userdata`. Pull and decode it in the same TWRP
session with `scripts/pull-gta4l-log.sh`; windows are kept under
`out/logs/<UTC>/` (`out/` is ignored). The first captured window is
`out/logs/2026-12-07-first-boot/`; see
[storage.md](storage.md#log-window) for the layout and the ring-retention limit.
