# Device agent guide

This repository owns the gta4l board DTS, peripheral wiring, component
selections, firmware inputs, partition layout and packaging.

## Privacy (strict, always applies)

This repository is public. Never commit or push device serial numbers, unique
device identifiers, usernames, account names, hostnames, SSH targets, e-mail
addresses, IP addresses, VPN names or absolute home paths. Use `$HOME`, a
relative path or a neutral placeholder. Raw evidence that needs an identifier
stays outside the tracked tree and is referred to by path/hash, never by the
private value. The same rule applies to commit messages, tags, branch names,
code comments, test fixtures and generated records. Before every commit, run
the checks in `.opencode/rules/privacy.md` and require no unexplained hits. If
private data is already in published history, stop and report it; rewriting
published history requires explicit owner approval, a backup bundle and a
coordinated force-push.

## Commits

Commit regularly without waiting to be asked: after every verified step (a
hardware-validated change, an integrated subagent result, regenerated
component patches, a finished audit or record). Use small logical commits on
the working branch and run the privacy checks above first. Pushing and pull
requests still need the owner's request; never open pull requests to UniXNU
repositories.

## Read first

Read this README and the following UniXNU documentation before changing the port:

| Task | Required reading |
| --- | --- |
| Every port | [Porting](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository), [component catalog](https://unixnu.com/reference/components), UniXNU `components.toml` |
| Hardware | [Device tree](https://unixnu.com/porting/device-tree), [matching](https://unixnu.com/drivers/device-tree-matching), `UniXNU-sm6115-common` README, `soc.toml`, DTSI |
| Component | Its site page, README, catalog build command, dependencies and source |
| Kernel | [Source and patches](https://unixnu.com/xnu/source-and-patches), [patch reference](https://unixnu.com/xnu/patch-reference), selected OS profile |
| Images | [Prelink](https://unixnu.com/concepts/prelink), [payload](https://unixnu.com/concepts/payload), [UEFI](https://unixnu.com/porting/uefi-firmware) |
| Verification | [Building](https://unixnu.com/building), [bring-up](https://unixnu.com/porting/bring-up) |
| Migration | [Migration](https://unixnu.com/porting/migration) |

## Work

Search the catalog and inspect existing component interfaces before adding code.
Match hardware scope, OS ABI and board dependencies. Shared SM6115 resources and
operations belong in `UniXNU-sm6115-common`. Reusable drivers and libraries
belong in their component repositories. Use canonical component IDs and preserve
runtime identifiers recorded in the catalog.

The board uses the SM6115 SoC source pinned in `feeds.toml`. The firmware keeps
TWRP on `RECOVERY`; never flash or wipe without the owner's approval and a
verified EFS/CPEFS backup.

Automatic host-driven reboots through the two verified USB paths are allowed
without asking in that turn:

- From UniXNU/iPadOS into TWRP, once the tablet has enumerated as the gta4l U2
  CDC-ACM console (`1209:0001`, serial `gta4l-u2`, `/dev/ttyACM0` on the host),
  send `reboot.recovery\n` to that tty. It runs the R1 reset path (PON spare
  `0x088f`, IMEM `0x0c12565c=0x77665502`, PSCI `SYSTEM_RESET`) and lands in
  TWRP. Send it only to the enumerated console, never to another tty or device.
- From TWRP back into UniXNU (split-boot layout), use
  `adb shell /system/bin/twrp reboot`; plain `adb reboot` does not work from
  this TWRP.

Every other reboot remains forbidden unless the owner explicitly asks for it in
that turn: no `adb reboot`, `fastboot reboot`, shell `reboot`, or PMIC, PON,
IMEM, TCSR or other reset writes outside the R1 path. The owner still starts
the first boot after flashing or a power loss; the agent may prepare, write and
verify an image, reboot through the paths above for the test cycle, and hand
the device back in TWRP.

Run from UniXNU:

```sh
./unixnu defconfig gta4l_defconfig -D ../UniXNU-gta4l
./unixnu fetch
./unixnu status --json
./unixnu tree
./unixnu build kernel
./unixnu build package
./unixnu build firmware --uefi ../Mu-Silicium
./unixnu build payload --unique-chip-id <hex>
./unixnu bootimg
```

The canonical packaging entry point is `scripts/package.sh` (verbatim from
UniXNU `templates/package.sh`). It reads `[package]` and `[bootimg] dtb` from
`board.toml`; the boot DTB is staged by
`scripts/prepare-gta4l-boot-dtb.py`. `board.toml` sets an 80 MiB payload and
carries the p8 persistent-store arguments, so the release packs a boot image
that fits the 100,663,296-byte BOOT partition. The release image is booted and
audited; the diagnostic builder remains the path for diagnostic personalities.
See `docs/building.md`.

For the Mu-Silicium payload, include `UniXNURamDiskDxe`, DiskIoDxe and FAT
support in the firmware DSC and FDF. Follow
[required firmware integration](https://unixnu.com/porting/uefi-firmware#required-integration)
before building the firmware and boot image.

Record commands, revisions, output paths, results and unresolved inputs.
Report host, QEMU and hardware results separately. Finish with the
[repository checklist](https://unixnu.com/porting/device-repository#completion)
and update the device pin/documentation when the shared revisions move.

## Porting record

Read `porting.toml` and the [record guide](https://unixnu.com/porting/records)
before implementation. Update each affected area's findings or evidence with
its code change. Follow the schema and completion levels for maintainer and
agent work.

## Local builds and boot diagnosis

Use the shared checkout's `local.toml` for local source overrides. Read
[boot arguments](https://unixnu.com/xnu/boot-arguments#apply-arguments) before
changing the command line. Rebuild the payload and boot image after argument
changes. Use the [green-bar diagnosis](https://unixnu.com/guide/debugging#green-bar)
for loader handoff stalls. Record the last confirmed stage and relevant logs.

## Hardware adaptation

Follow [Port a device](https://unixnu.com/porting/) in order. Read the
[driver adaptation checklist](https://unixnu.com/porting/drivers) before selecting
components. Follow each subsystem guide for board inputs, implementation paths,
archive integration and expected results. Include brightness, buttons, Wi-Fi,
DSP, battery and CPU-frequency services in the porting record.
