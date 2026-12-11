# Optional iPadOS boot splash

The `gta4l-boot-logo=1` argument lets the iPadOS entry draw a local
alpha-mask logo after confirmation. DarwinBoot keeps it through the
firmware handoff. The 21H461 kernel restores it during initial graphics
console setup and acquisition. GopFramebuffer keeps it through empty
startup swaps and releases it when a surface reaches scanout. Panic
reporting continues to work.

This requires the companion UniXNU picker and payload changes,
DarwinBoot splash handoff, and GopFramebuffer startup-swap handling.

To prepare an Apple logo for local builds, obtain the white SVG and
install CairoSVG and Pillow in a local Python environment. Generate the
header into UniXNU's public package include directory, then point the
board archive build at the same directory.

```sh
export GTA4L_BOOT_SPLASH_DIR="$UNIXNU_SOURCE/package/UniXNUPkg/Include"
python scripts/generate-gta4l-boot-logo.py apple.svg \
  "$GTA4L_BOOT_SPLASH_DIR/Gta4lBootLogoData.h"
```

Build firmware and XNU with the local header present. For the diagnostic
payload builder, add `--quiet-boot --no-entry-bars` together with
`--kernel-arg=serial=0 --kernel-arg=gta4l-boot-logo=1` to your normal
boot configuration. For a release payload, remove `-v`, set
`entry_probe_no_bars = true` in `[payload]`, replace `serial=3` with
`serial=0`, and add `gta4l-boot-logo=1` there. Default payloads keep
their current boot behavior.

[White Apple logo artwork](https://commons.wikimedia.org/wiki/File:Apple_logo_white.svg)
