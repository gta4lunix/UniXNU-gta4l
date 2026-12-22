# Boot arguments

Read UniXNU [boot arguments](https://unixnu.com/xnu/boot-arguments#apply-arguments)
first. The release payload takes `[payload] kernel_args` from `board.toml`;
diagnostic payloads take the `--kernel-arg` list given to
`scripts/build-gta4l-diagnostic-payload.py` plus the personality string of
`--diagnostic`. Rebuild the payload and boot image after any change; the
kernel does not need a rebuild.

## Shared system routing (compiled for 18.7.12)

Confirmed gta4l hardware services default on in their drivers. Boot arguments
are reserved for shared system policy and diagnostic/logging controls. For
18.7.12 the shared routing lives in `configs/gta4l_18_bootargs` (10
arguments, 246 bytes) and is compiled into `libGta4lBootArgs.a` by
`scripts/build-gta4l-boot-args.py`.

| Argument | Owner | Effect |
| --- | --- | --- |
| `disable-watchdogd=1` | XNU | Disable the userspace watchdog job |
| `disable-jobs=com.apple.locationd,com.apple.identityservicesd,com.apple.fairplayd.A2` | board | Skip those jobs; U4 lockdownd must not block on `fairplayd.A2` during pairing |
| `armcpu-timer-intid=19` | ArmCpu | EL1 virtual timer on PPI 3; the default INTID 27 produced an interrupt storm on this SoC |
| `sheng-smp=1` | XNU patches | Start SMP |
| `armcpu-self-ipi=1` | ArmCpu | Each core sends itself SGI 0 in `initCPU` |
| `armcpu-spi-ipi=1`, `armcpu-spi-ipi-base=536` | ArmCpu | IPIs are software-pended SPIs 536–543, above the board's highest real SPI and clamped to `GICD_TYPER` |
| `staged-apps=1` | XNU patch | Enable the seven-app staged `/Applications` overlay |
| `dk=0` | XNU | Disable DriverKit HID matching so the native digitizer is used |
| `offline-mobile-graphics-load=1` | XNU | Load the original `IOMobileGraphicsFamily` for the Legacy display probe |

## Confirmed hardware defaults (17.7.11 and 18.7.12)

These services now default on in shared code. Explicit `key=0` opts out, and
explicit values still override the default where a diagnostic needs it.

| Service | Default | Opt-out / override |
| --- | --- | --- |
| cpufreq | Top non-turbo row of both `qcom,cpufreq-hw` domains (1804/2016 MHz). Dropping it stretched the boot from 3:15 to 5:30+ on both units | `gta4l-cpufreq=0` |
| PMGR bridge | Original-PMGR mode 2 | `sheng-pmgr=0` |
| AppleKeyStore | `aks=1`, `aks-sls=3`, offline key events on | `aks=0`, `offline-key-events=0`, `aks-sls=0` |
| eMMC block | Verified-root preset (report/chunked mode, windows, verify, DMA and root on), DDR52 kept at 100 MHz | Explicit `gta4l-emmc-block=N` selects a diagnostic rung; `gta4l-emmc-ddr52=0` leaves SDR, `=1` is the bounded test with revert |
| Display | Legacy display probe, GOP/PM/unit-scale/phase 4, validate/transfer/CPU-present, fixed 60 Hz vsync, panel power and backlight service all on | `gta4l-legacy-display=0`, `offline-legacy-*=0`, `sheng-vsync-fixed=0`; backlight `gta4l-backlight=0`, panel power `gta4l-panel-power=0` |
| Touch | Himax probe, SPI mode 3, polling, reset and HID digitizer on | `gta4l-touch=0`, `gta4l-touch-hid=0`, `gta4l-touch-poll=0`, `gta4l-touch-reset=0`; NativeHidInput `sheng-touch-hid=0` |
| Buttons | PM6125 PON/GPIO poll and HID report-2 bridge on | `gta4l-buttons-hid=0` |
| Battery | PMI632 QGauge `IOPMPowerSource` service on | `gta4l-battery=0` |
| Charger keeper | Rung B3a watchdog pet and stage-7 recovery on | `gta4l-chg-persist=0` (read-only); unsupported values fall back to `1` |
| USB | Native U4 stack on at stage mask `0x1f`; delay 150 s | `gta4l-usb=0`, `gta4l-usb-stack=0`, `gta4l-usb-delay=SECONDS` |
| R1 recovery | 18-only button recovery reset on | `gta4l-r1=0` |

## iPadOS 18.7.12 (`22H390`) command line

The 18 payload takes its short command line from
`[os_overrides."ipados-18.7.12-22H390".payload]` in `board.toml`:

`serial=0 gta4l-boot-logo=1 cpus=8 gta4l-data-persist=3 debug=0x14e keepsym=1 -no_corpses`
(88 bytes). `gta4l-boot-logo=1` must stay on this explicit line: the UniXNU
boot menu and DarwinBoot scan only the entry command line for it, so a copy
in the compiled defaults does not draw the firmware splash. The 10 shared
defaults are compiled into `libGta4lBootArgs.a`; `patches/xnu/gta4l-builtin-bootargs.patch`
makes `PE_boot_args()` return the command line with every default whose key
is not already present appended once (`gta4l_boot_args_effective`) into the
hard 1,024-byte `GTA4L_BOOT_LINE_LENGTH` buffer (the XNU CommandLine limit).
Both `PE_parse_boot_argn`/`PE_parse_boot_arg_str` and raw-token consumers (the
eMMC block argument counts and touch panel scan) therefore see the same
effective string. The command line plus defaults is 335 bytes. A diagnostic
payload adds only logging/probe controls (`gta4l-log=1 gta4l-buttons-log=1
gta4l-usb-return=600`): with UniXNU's live panel token the effective line is
435 bytes, and the longest supported diagnostic set stays below 457 bytes, well
inside the 1,024-byte buffer. The command line always wins, and `key=0` turns a
default off. Dash flags such as `-no_corpses` stay on the command line because
they cannot be disabled from the defaults. The kernel logs the effective
defaults once as `GTA4L-BOOTARGS <args>` after the handoff audit runs.

The 17.7.11 profile keeps its explicit 51-token command line (972 bytes; 984
with the diagnostic `gta4l-log=1`, below the 1,024-byte limit), including the
U4/EnterRecovery switches, `gta4l-chg-persist=1`, `aks-sls=3`, the fairplayd.A2
`disable-jobs` and `gta4l-cpufreq=1`; the shared code defaults match those
values, so its behavior is unchanged. The 18 profile defaults to
`gta4l-data-persist=3` (the exact-max 5.34 GiB store on SM-T505N); the opt-in
`gta4l-emmc-trace=SECONDS` diagnostic is not in the list and is passed only
for a trace boot. The volatile T3a image in `docs/building.md` section 6 adds
`gta4l-sample=450` and omits the eMMC/store block above.

## Persistence modes

| Argument | Effect |
| --- | --- |
| `gta4l-data-persist=0` | Volatile Data from the packed seed; no store access (driver default when omitted; the board profiles pass `3`) |
| `gta4l-data-persist=1` | Open the fixed Data store read-only for a survey |
| `gta4l-data-persist=2` | Explicitly initialize a fully zero 4 KiB store header, then open for writes; hardware-qualified for the 1 GiB extent |
| `gta4l-data-persist=3` | Resume an existing store with a matching header; hardware-qualified for the 1 GiB extent |

## Diagnostic-only arguments

| Argument | Effect |
| --- | --- |
| `gta4l-deadline=SECONDS` | Panic with the compact diagnostic screen after SECONDS. Omit it for normal use |
| `gta4l-battery=0` | 17.7.11 and 18.7.12: disable the PMI632 QGauge `IOPMPowerSource` service (enabled by default in `Gta4lBattery.c`; `=0` opts out) |
| `gta4l-chg-persist=0\|1` | 17.7.11 and 18.7.12: Rung B3a PMI632 charging keeper, on by default in `Gta4lBattery.c`. Pets the armed watchdog (`0x1643` = 1 every 15 s) and recovers a watchdog-disabled charge (`0x1042` 0 to 1) only at stage 7 with USBIN present and JEITA/BAT_OV/OTG faults clear; rate-limited to one recovery per 60 s, max 4 per plug. `=0` restores read-only; `=2` (B3b ICL) is rejected/unapproved |
| `gta4l-buttons-log=1` | 17.7.11 and 18.7.12: log `GTA4L-BTN` start, state, callback, HID-report and poll lines. Off by default |
| `gta4l-usb-return=SECONDS` | 18.7.12: auto-return to TWRP after SECONDS. Diagnostic control only; absent means stay in UniXNU |
| `gta4l-touch-panel=N` | Override the touch panel default |
| `gta4l-emmc-probe=N`, `gta4l-emmc-partobs`, `-partcmp`, `-partread`, `-deblock`, `-breakup`, `-sweep`, `-consume`, `-width`, `-widthhold`, `-widthpub`, `-speed`, `-bulk`, `-live`, `-vread`, `-slow`, `-mb` | Historical eMMC measurement rungs, kept for regression diagnosis; see [storage.md](storage.md) |
| `gta4l-sdhci-snapshot`, `gta4l-sdhci-audit`, `gta4l-sdhci-host-init` | SDHCI register snapshot, handoff audit and host-init diagnostics |
| `gta4l-emmc-runcache=1` | Four-slot verified-read run cache (slower on hardware) |
| `gta4l-emmc-ddr52=0\|1\|2` | `2` (default) keeps DDR52 active; `1` is the bounded test with revert; `0` leaves SDR |
| `gta4l-data-canary=1\|2\|3` | Diagnostic canary write, full 4 KiB check, or continuous stress loop |
| `gta4l-emmc-stats=SECONDS` | Sample store, CMD24, controller-gate and RamBlock-lock counters every interval, then panic with a 16-line ring after SECONDS |
| `gta4l-emmc-stats-interval=SECONDS` | Sampling interval for the above, default 30 |
| `gta4l-store-cut=1\|2\|3` | Diagnostic stop after a page-slot write (1), after the first record-sector write (2), or before the second record copy of a first-ever page (3) |
| `gta4l-store-verify=1` | Read every 4 KiB CMD23+CMD25 page slot back and compare it before its record commit; a mismatch latches all writes closed |
| `gta4l-emmc-scratch=1` | Retired. The legacy scratch LBA lies inside the 6 GiB store; the argument is logged and ignored |
| `gta4l-log=1` | Keep the full `msgbuf` (`dmesg`) in a raw 16 MiB window at the end of `userdata` and flush it every second. Off by default; see [storage.md](storage.md) |
| `gta4l-emmc-trace=SECONDS` | With `gta4l-log=1`, log one cumulative `GTA4L-EMMC TRACE:` line (root-window reads, Data store reads/writes, CMD24, gate and lock waits) every `SECONDS` (1–60) for the first 300 s. Temporary boot-time diagnostic |
| `gta4l-emmc-gpt=1` | With `gta4l-emmc-windows=1`: stop after reading the verified GPT and panic with `GTA4L-EMMC GPT: userdata=<first>+<blocks> valid=<0|1> st=<step>`. Needs the disk, not an installed `userdata` image |[storage.md](storage.md#log-window) |
| `gta4l-emmc-gpt-line=1` | With `gta4l-emmc-block=3 gta4l-emmc-windows=1`: discover `userdata` from the verified GPT, then leave the windows path without a panic. The Novatek panic line carries `gpt=<first>+<blocks> v=<0|1>`, so one boot reports both diagnostics |
| `gta4l-touch-nt=1` | Bring up the Novatek NT36523, identify it and panic with `gta4l nt: st=... id=... match=... parts=... fw=... frame=...`; then downloads, boots the selected panel image and reads one frame. Diagnostic only; see [touch.md](touch.md#novatek-nt36523-first-stage) |
| `gta4l-touch-nt-hid=1` | Run the Novatek driver instead: download, boot, poll the event buffer and publish contacts through the HID ring. Takes the panel image from the firmware container the installer wrote, or from `out/gta4l/firmware-novatek/` in an embedded build; uses the default-on `gta4l-touch-hid` |
| `gta4l-wifi=1\|2\|3\|4\|5` | 17.7.11/18.7.12 diagnostic only, off by default: `1` runs the read-only SMEM/SMMU/TZ probe; `2` adds RPM-GLINK votes, read-only `modem` firmware load, TZ PAS MPSS boot and SMP2P ready poll; `3` adds GLINK/QRTR, RAM-only `rmtfs` with read-only EFS/BDF preload and the WLFW QMI mission-mode handshake; `4` adds the stage-1 SMMU, WCN3990 CE/HTC/WMI-TLV/HTT and passive scan; `5` adds `en0`, Apple80211 scan/join and WPA2/WPA3-SAE over the kernel broker (the 17.7.11 profile is statically backported and untested on hardware; add `no-lc=1` with the userspace supplicant addon) |

The 17.7.11 `board.toml` command line still carries its explicit hardware
switches; the 18.7.12 command line carries only system policy, while confirmed
hardware services are default-on in code. Pass the same key with `--kernel-arg`
to override one value for a single payload build.
