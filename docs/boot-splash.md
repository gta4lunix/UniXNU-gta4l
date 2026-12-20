# Optional iPadOS boot splash

The `gta4l-boot-logo=1` argument lets the iPadOS entry draw a local
alpha-mask logo after confirmation. DarwinBoot keeps it through the
firmware handoff. The kernel restores it during initial graphics console
setup and acquisition. Panic reporting continues to work.

The 22H390 (`18.7.12`) profile enables it in `board.toml`: the 18 payload
args carry `gta4l-boot-logo=1`, use `serial=0`, drop `-v`, and set
`entry_probe_no_bars = true`; `patches/xnu/series-18` and `series-18-core`
apply `gta4l-boot-splash.patch`, the 18 kernel archives build
`build-gta4l-boot-splash.py`, and `configs/gta4l_18_defconfig` force-loads
`libGta4lBootSplash.a`. Keep `gta4l-boot-logo=1` on the explicit payload
command line: the UniXNU boot menu (`BootSplashRequested`) and DarwinBoot
(`DrawBootLogo`) scan only the command line they receive, so a token placed
only in the compiled `configs/gta4l_18_bootargs` defaults never draws the
firmware splash. The kernel appends the 10 shared system-routing defaults
(246 bytes) into the hard 1,024-byte `GTA4L_BOOT_LINE_LENGTH` buffer; the
command line plus defaults is 335 bytes, and confirmed gta4l hardware services
default on in their drivers instead of carrying boot-argument tokens. A
diagnostic payload stays below 457 bytes including the live panel suffix. The 21H461 (`17.7.11`) profile remains opt-in: its default payload args are
unchanged and it still needs the companion GopFramebuffer startup-swap pin
for a full splash handoff.

To prepare the logo for local builds, obtain the white SVG and install
CairoSVG and Pillow in a local Python environment. The generator renders
a 150 px wide logo by default (pass an optional `WIDTH` third argument to
change it), uses a pure black background (RGB 0,0,0), and adds transparent
padding so the apple body's ink centroid, not its outer box, is centred.
Generate the header into UniXNU's package include directory, then point
the board archive build at the same directory.

```sh
export GTA4L_BOOT_SPLASH_DIR="$UNIXNU_SOURCE/package/UniXNUPkg/Include"
python scripts/generate-gta4l-boot-logo.py apple.svg \
  "$GTA4L_BOOT_SPLASH_DIR/Gta4lBootLogoData.h"
```

The generated header is local input: it is ignored by git and must be
present in both the UniXNU package build (firmware) and the kernel archive
build (`GTA4L_BOOT_SPLASH_DIR`). Without it, the splash archive and the
UEFI drivers compile to stubs and keep the normal boot behavior.

For the diagnostic payload builder, add `--quiet-boot --no-entry-bars`
together with `--kernel-arg=serial=0 --kernel-arg=gta4l-boot-logo=1` to
your normal boot configuration. For a release payload, remove `-v`, set
`entry_probe_no_bars = true` in `[payload]`, replace `serial=3` with
`serial=0`, and add `gta4l-boot-logo=1` there.

[White Apple logo artwork](https://commons.wikimedia.org/wiki/File:Apple_logo_white.svg)
