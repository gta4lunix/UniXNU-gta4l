#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Read the gta4l eMMC log window through TWRP and decode it.
#
# The window is the last 4096 4 KiB blocks of userdata, inside the Data
# store's tail reserve. This script only reads: it verifies the device and
# the TWRP build, unmounts Data, dd's the window to /tmp, pulls it and runs
# the host decoder. Nothing is written to the tablet outside /tmp.
#
# usage: scripts/pull-gta4l-log.sh [--out DIR] [--adb PATH]

set -eu

out=""
adb=${ADB:-adb}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

while [ $# -gt 0 ]; do
	case "$1" in
	--out) out=$2; shift 2 ;;
	--adb) adb=$2; shift 2 ;;
	*) echo "usage: $0 [--out DIR] [--adb PATH]" >&2; exit 2 ;;
	esac
done

device=$("$adb" shell getprop ro.product.device | tr -d '\r')
twrp=$("$adb" shell getprop ro.twrp.version | tr -d '\r')
if [ "$device" != "gta4l" ]; then
	echo "refusing: device is '$device', want gta4l" >&2
	exit 1
fi
case "$twrp" in
*gta4lunix*) ;;
*) echo "refusing: TWRP is '$twrp', want *-gta4lunix" >&2; exit 1 ;;
esac

"$adb" shell umount /sdcard /data 2>/dev/null || true

size=$("$adb" shell blockdev --getsize64 /dev/block/by-name/userdata |
	tr -d '\r')
blocks=$((size / 4096))
if [ "$blocks" -le 4096 ]; then
	echo "refusing: userdata is only $blocks blocks" >&2
	exit 1
fi
skip=$((blocks - 4096))

if [ -z "$out" ]; then
	out="out/logs/$(date -u +%Y%m%dT%H%M%SZ)"
fi
mkdir -p "$out"

"$adb" shell "dd if=/dev/block/by-name/userdata of=/tmp/gta4l-log.bin bs=4096 skip=$skip count=4096 2>/dev/null"
"$adb" pull /tmp/gta4l-log.bin "$out/log.bin" >/dev/null
"$adb" shell rm -f /tmp/gta4l-log.bin

sha256sum "$out/log.bin" | tee "$out/log.sha256"
python3 "$here/decode-gta4l-log.py" "$out/log.bin"
echo "window $out/log.bin (userdata blocks $skip..$((skip + 4095)))"
