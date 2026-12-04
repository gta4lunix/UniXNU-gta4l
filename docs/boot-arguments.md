# Boot arguments

Read UniXNU [boot arguments](https://unixnu.com/xnu/boot-arguments#apply-arguments)
first. The release payload takes `[payload] kernel_args` from `board.toml`;
diagnostic payloads take the `--kernel-arg` list given to
`scripts/build-gta4l-diagnostic-payload.py` plus the personality string of
`--diagnostic`. Rebuild the payload and boot image after any change; the
kernel does not need a rebuild.

## Daily image (T3a)

| Argument | Owner | Effect |
| --- | --- | --- |
| `armcpu-timer-intid=19` | ArmCpu | EL1 virtual timer on PPI 3. The default INTID 27 produced an interrupt storm on this SoC |
| `sheng-smp=1`, `cpus=8` | XNU patches | Start all eight cores |
| `armcpu-self-ipi=1` | ArmCpu | Each core sends itself SGI 0 in `initCPU` |
| `armcpu-spi-ipi=1`, `armcpu-spi-ipi-base=536` | ArmCpu | IPIs are software-pended SPIs 536–543, above the board's highest real SPI and clamped to `GICD_TYPER` |
| `armcpu-clock-probe=1` | ArmCpu | Measure each core's clock (`mhz`, `mhz2` in panic lines) |
| `gta4l-cpufreq=1` | board | Request the top non-turbo row of both `qcom,cpufreq-hw` domains (1804/2016 MHz) |
| `sheng-pmgr=2` | board (`ShengPlatformPower`) | Original-PMGR bridge mode used by every boot |
| `offline-key-events=1`, `aks=1` | AppleKeyStoreState | Offline key-store events and the software key store |
| `-no_corpses` | XNU | Do not create crash corpses |
| `gta4l-sample=450` | board | Time in seconds of the early diagnostic sample |
| `gta4l-emmc-runcache=0` | eMMC block | Keep the verified-read run cache off (it measured slower) |
| `gta4l-touch=1` | Himax touch | Start the touch probe in a kernel thread |
| `gta4l-touch-spimode=3` | Himax touch | SPI mode 3, as the vendor and Arch drivers use |
| `gta4l-touch-poll=1` | Himax touch | Poll the controller from the board thread; the GPIO 80 interrupt stays masked |
| `gta4l-touch-reset=1` | Himax touch | Allow the GPIO 31 reset as the last identification path |
| `gta4l-touch-hid=1` | Himax touch | Publish the contacts through the HID digitizer (`0` keeps HID off) |
| `sheng-touch-hid=1` | NativeHidInput | Enable the HID consumer's digitizer |
| `dk=0` | XNU | Disable DriverKit HID matching so the native digitizer is used |

The `emmc-block-3-root-data` personality adds:

| Argument | Effect |
| --- | --- |
| `gta4l-emmc-block=3` | Start the native eMMC block driver |
| `gta4l-emmc-windows=1` | Publish the OS and SystemOS windows of the userdata manifest |
| `gta4l-emmc-verify=1` | Verify every window block against the embedded VerifiedRoot policy |
| `gta4l-emmc-dma=1` | Use 32-bit ADMA2 for bulk reads |
| `gta4l-emmc-root=1` | Mount the verified OS window as root |
| `gta4l-data-persist=3` | Resume the existing fixed Data store. The normal-boot resume image adds this; omit it and the Data volume stays volatile (default `0`) |

## Persistence modes

| Argument | Effect |
| --- | --- |
| `gta4l-data-persist=0` (default) | Volatile Data from the packed seed; no store access |
| `gta4l-data-persist=1` | Open the fixed Data store read-only for a survey |
| `gta4l-data-persist=2` | Explicitly initialize a fully zero 4 KiB store header, then open for writes; hardware-qualified for the 1 GiB extent |
| `gta4l-data-persist=3` | Resume an existing store with a matching header; hardware-qualified for the 1 GiB extent |

## Diagnostic-only arguments

| Argument | Effect |
| --- | --- |
| `gta4l-deadline=SECONDS` | Panic with the compact diagnostic screen after SECONDS. Omit it for normal use |
| `gta4l-touch-panel=N` | Override the touch panel default |
| `gta4l-emmc-probe=N`, `gta4l-emmc-partobs`, `-partcmp`, `-partread`, `-deblock`, `-breakup`, `-sweep`, `-consume`, `-width`, `-widthhold`, `-widthpub`, `-speed`, `-bulk`, `-live`, `-vread`, `-slow`, `-mb` | Historical eMMC measurement rungs, kept for regression diagnosis; see [storage.md](storage.md) |
| `gta4l-sdhci-snapshot`, `gta4l-sdhci-audit`, `gta4l-sdhci-host-init` | SDHCI register snapshot, handoff audit and host-init diagnostics |
| `gta4l-emmc-runcache=1` | Four-slot verified-read run cache (slower on hardware) |
| `gta4l-data-canary=1\|2\|3` | Diagnostic canary write, full 4 KiB check, or continuous stress loop |
| `gta4l-emmc-stats=SECONDS` | Sample store, CMD24, controller-gate and RamBlock-lock counters every interval, then panic with a 16-line ring after SECONDS |
| `gta4l-emmc-stats-interval=SECONDS` | Sampling interval for the above, default 30 |
| `gta4l-store-cut=1\|2\|3` | Diagnostic stop after a page-slot write (1), after the first record-sector write (2), or before the second record copy of a first-ever page (3) |
| `gta4l-store-verify=1` | Read every 4 KiB CMD23+CMD25 page slot back and compare it before its record commit; a mismatch latches all writes closed |
| `gta4l-emmc-scratch=1` | Retired. The legacy scratch LBA lies inside the 6 GiB store; the argument is logged and ignored |

`board.toml` keeps `gta4l-touch-hid=0` in the release argument list; the HID
path is enabled only in the diagnostic image above.
