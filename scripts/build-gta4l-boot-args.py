#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the built-in gta4l 18.7.12 boot-argument defaults archive."""
import os
import re
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
device = Path(os.environ["UNIXNU_DEVICE"])
out = root / "build/gta4l-boot-args"
out.mkdir(parents=True, exist_ok=True)
profile = os.environ.get("UNIXNU_OS_PROFILE", "")
is18 = (os.environ.get("UNIXNU_IPSW_BUILD") == "22H390" or
        "ipados-18.7.12-22H390" in profile)
minimum = "18.0" if is18 else "17.0"

# Only the 18.7.12 profile has built-in defaults; the 17.7.11 kernel does not
# list this archive. Should it ever be listed there, the string is empty.
args = []
if is18:
    source = device / "configs/gta4l_18_bootargs"
    for number, line in enumerate(source.read_text().splitlines(), 1):
        text = line.split("#", 1)[0].strip()
        if not text:
            continue
        if not re.fullmatch(r"[A-Za-z0-9_.\-]+(=[A-Za-z0-9_.,/\-:=]+)?", text):
            raise SystemExit(f"{source}:{number}: unsupported boot argument: {text}")
        if text.startswith("-"):
            raise SystemExit(f"{source}:{number}: dash flags are not defaults: {text}")
        if "=" not in text:
            raise SystemExit(f"{source}:{number}: default needs key=value: {text}")
        args.append(text)
    keys = [argument.split("=", 1)[0] for argument in args]
    if len(set(keys)) != len(keys):
        raise SystemExit(f"{source}: duplicate default argument keys")
    if any(argument.split("=", 1)[0] in
           ("gta4l-cpufreq", "gta4l-log", "gta4l-data-persist",
            "gta4l-boot-logo") for argument in args):
        raise SystemExit(
            f"{source}: confirmed hardware defaults live in code; "
            "gta4l-log, gta4l-data-persist and gta4l-boot-logo stay on the command line")
line = " ".join(args)
if len(line) > 1000:
    raise SystemExit(f"boot-argument defaults are {len(line)} bytes; limit is 1000")

header = out / "Gta4lBootArgsData.h"
header.write_text(
    "#define GTA4L_BOOT_ARGS_DEFAULTS \"" + line + "\"\n"
    f"#define GTA4L_BOOT_ARGS_COUNT {len(args)}\n")
obj = out / "Gta4lBootArgs.o"
archive = out / "libGta4lBootArgs.a"
subprocess.run([
    "xcrun", "--sdk", "iphoneos", "clang", "-arch", "arm64",
    "-mkernel", f"-miphoneos-version-min={minimum}", "-ffreestanding", "-Os",
    "-Wall", "-Wextra", "-Werror", "-I", str(out),
    "-c", str(device / "package/Gta4lBootArgs.c"), "-o", str(obj),
], check=True)
archive.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(archive), str(obj)], check=True)
print(f"gta4l boot defaults: {len(args)} args, {len(line)} bytes")
