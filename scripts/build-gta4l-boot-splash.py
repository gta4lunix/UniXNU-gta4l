#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the opt-in gta4l graphics-console splash archive."""
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
device = Path(os.environ["UNIXNU_DEVICE"])
out = root / "build/gta4l-boot-splash"
out.mkdir(parents=True, exist_ok=True)
obj = out / "Gta4lBootSplash.o"
archive = out / "libGta4lBootSplash.a"
art = os.environ.get("GTA4L_BOOT_SPLASH_DIR")
includes = ["-I", art] if art else []
subprocess.run([
    "xcrun", "--sdk", "iphoneos", "clang", "-arch", "arm64",
    "-mkernel", "-miphoneos-version-min=17.0", "-ffreestanding", "-Os",
    "-Wall", "-Wextra", "-Werror", *includes,
    "-c", str(device / "package/Gta4lBootSplash.c"), "-o", str(obj),
], check=True)
archive.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(archive), str(obj)], check=True)
