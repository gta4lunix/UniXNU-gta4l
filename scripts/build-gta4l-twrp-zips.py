#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build flashable TWRP zip installers for gta4l iPadOS 18.7.12 (22H390).

Produces two TWRP flashable zip packages:
  1. gta4l-ipados18-first-boot-and-userdata.zip
     - Streams the compressed SHNGROOT v2 userdata-root.img directly to
       /dev/block/by-name/userdata without staging 10 GiB in /tmp RAM.
     - Verifies the written SHNGROOT manifest and both VerifiedRoot tables
       (OS.vroot and SystemOS.vroot) by readback SHA-256.
     - Computes the exact Gta4lEmmcStore.c Data-store offset from the live
       userdata partition size (supporting SM-T505N and SM-T500 32/64 GB)
       and zeroes the 4 KiB store header plus the dual commit-record area
       so gta4l-data-persist=2 initializes cleanly even after Android.
     - Flashes boot-first.img (gta4l-data-persist=2) to /dev/block/by-name/boot
       and verifies exact readback SHA-256.
  2. gta4l-ipados18-second-boot.zip
     - Verifies SHNGROOT and initialized SHNGDATA on userdata.
     - Flashes boot-second.img (gta4l-data-persist=3) to /dev/block/by-name/boot
       with exact readback SHA-256, leaving userdata completely untouched.

All binary payload members inside the zips are stored uncompressed (ZIP_STORED)
at 4096-byte-aligned offsets (ZIP64-capable), and update-binary reads them by
4 KiB block offset via dd. This avoids both 3 GiB /tmp exhaustion and busybox
unzip 4 GiB ZIP64 bugs while remaining a standard zip that passes testzip().
"""
import argparse
import gzip
import hashlib
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

BLOCK_BYTES = 4096
BOOT_PARTITION_MAX_BYTES = 100_663_296
DEFAULT_DATA_BYTES = 5_733_728_256
GUARD_BLOCKS = 4 * (1 << 20) // BLOCK_BYTES       # 4 MiB
RESERVE_BLOCKS = 1024 * (1 << 20) // BLOCK_BYTES  # 1024 MiB
ZERO_4K_SHA256 = hashlib.sha256(b'\x00' * BLOCK_BYTES).hexdigest()

FIRST_ZIP_NAME = 'gta4l-ipados18-first-boot-and-userdata.zip'
SECOND_ZIP_NAME = 'gta4l-ipados18-second-boot.zip'
UPDATER_SCRIPT_BODY = b'# Dummy file; installation is performed by update-binary.\n'


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as handle:
        for chunk in iter(lambda: handle.read(4 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def parse_shngroot_header(userdata_path: Path) -> dict:
    size = userdata_path.stat().st_size
    if size < BLOCK_BYTES or size % BLOCK_BYTES != 0:
        raise SystemExit(f'{userdata_path}: size {size} is not a positive 4 KiB multiple')
    with userdata_path.open('rb') as handle:
        header = handle.read(BLOCK_BYTES)
    if header[:8] != b'SHNGROOT':
        raise SystemExit(f'{userdata_path}: missing SHNGROOT magic')
    version, count = struct.unpack_from('<II', header, 8)
    image_bytes = struct.unpack_from('<Q', header, 16)[0]
    if version != 2 or not 2 <= count <= 8:
        raise SystemExit(f'{userdata_path}: expected SHNGROOT v2 with objects (got v{version} count={count})')
    if header[4064:4096] != hashlib.sha256(header[:4064]).digest():
        raise SystemExit(f'{userdata_path}: SHNGROOT manifest digest mismatch')
    if image_bytes != size:
        raise SystemExit(f'{userdata_path}: manifest image_bytes {image_bytes} != file size {size}')
    entries = {}
    for index in range(count):
        rec = header[24 + 128 * index:24 + 128 * (index + 1)]
        name = rec[:32].split(b'\0', 1)[0].decode('ascii')
        offset, esize, block_size, flags = struct.unpack_from('<QQII', rec, 32)
        digest = rec[56:88].hex()
        entries[name] = {
            'name': name,
            'offset': offset,
            'size': esize,
            'block_size': block_size,
            'flags': flags,
            'sha256': digest,
        }
    for required in ('OS', 'SystemOS', 'OS.vroot', 'SystemOS.vroot'):
        if required not in entries:
            raise SystemExit(f'{userdata_path}: missing required entry {required}')
    for obj in ('OS.vroot', 'SystemOS.vroot'):
        if entries[obj]['offset'] % BLOCK_BYTES != 0 or entries[obj]['size'] % BLOCK_BYTES != 0:
            raise SystemExit(f'{userdata_path}: {obj} is not 4 KiB aligned')
    return {
        'image_bytes': image_bytes,
        'manifest_sha256': hashlib.sha256(header).hexdigest(),
        'entries': entries,
    }


def validate_boot_image(path: Path, label: str) -> dict:
    size = path.stat().st_size
    if size < BLOCK_BYTES or size % BLOCK_BYTES != 0:
        raise SystemExit(f'{label} ({path}): size {size} is not a positive 4 KiB multiple')
    if size > BOOT_PARTITION_MAX_BYTES:
        raise SystemExit(f'{label} ({path}): {size} B exceeds {BOOT_PARTITION_MAX_BYTES} B BOOT partition')
    header = path.open('rb').read(BLOCK_BYTES)
    if header[:8] != b'ANDROID!':
        raise SystemExit(f'{label} ({path}): missing ANDROID! boot header')
    return {
        'bytes': size,
        'blocks_4k': size // BLOCK_BYTES,
        'sha256': sha256_file(path),
    }


def store_layout_constants(data_bytes: int) -> dict:
    if data_bytes <= 0 or data_bytes % BLOCK_BYTES != 0:
        raise SystemExit(f'data_bytes {data_bytes} must be a positive 4 KiB multiple')
    pages = data_bytes // BLOCK_BYTES
    record_area = math.ceil(pages * 16 / BLOCK_BYTES)
    record_blocks = record_area * 2
    store_blocks = 1 + record_blocks + pages * 2
    return {
        'data_bytes': data_bytes,
        'pages': pages,
        'record_area_blocks': record_area,
        'record_blocks': record_blocks,
        'zero_blocks': 1 + record_blocks,
        'store_blocks': store_blocks,
        'guard_blocks': GUARD_BLOCKS,
        'reserve_blocks': RESERVE_BLOCKS,
    }


def write_aligned_stored_entry(zf: zipfile.ZipFile, arcname: str, src_path: Path,
                               date_time=(2026, 12, 29, 0, 0, 0)) -> dict:
    """Write a ZIP_STORED entry whose payload starts at a 4096-byte boundary."""
    file_size = src_path.stat().st_size
    name_bytes = arcname.encode('utf-8')
    pos = zf.fp.tell()
    # Python zipfile writes a 20-byte ZIP64 extra field on the local header when
    # force_zip64=True (or size >= ZIP64_LIMIT). Never force ZIP64 on entries
    # under 4 GiB unless needed, so the local header size is exact and known.
    force_zip64 = file_size >= zipfile.ZIP64_LIMIT
    zip64_extra = 20 if force_zip64 else 0
    base_hdr = 30 + len(name_bytes) + zip64_extra
    rem = (pos + base_hdr) % BLOCK_BYTES
    pad = (BLOCK_BYTES - rem) % BLOCK_BYTES
    if 0 < pad < 4:
        pad += BLOCK_BYTES
    extra = struct.pack('<HH', 0x4754, pad - 4) + (b'\x00' * (pad - 4)) if pad else b''

    zi = zipfile.ZipInfo(filename=arcname, date_time=date_time)
    zi.compress_type = zipfile.ZIP_STORED
    zi.extra = extra
    zi.file_size = file_size

    digest = hashlib.sha256()
    with zf.open(zi, 'w', force_zip64=force_zip64) as dest, src_path.open('rb') as src:
        while chunk := src.read(4 << 20):
            dest.write(chunk)
            digest.update(chunk)

    # Confirm actual local header layout on disk.
    end_pos = zf.fp.tell()
    zf.fp.seek(zi.header_offset)
    lh = zf.fp.read(30)
    if lh[:4] != b'PK\x03\x04':
        raise RuntimeError(f'{arcname}: bad local file header signature')
    nlen, elen = struct.unpack_from('<HH', lh, 26)
    data_offset = zi.header_offset + 30 + nlen + elen
    zf.fp.seek(end_pos)
    if data_offset % BLOCK_BYTES != 0:
        raise RuntimeError(f'{arcname}: data offset {data_offset} is not 4096-byte aligned')
    if data_offset + file_size != end_pos:
        raise RuntimeError(f'{arcname}: unexpected end offset {end_pos} vs {data_offset + file_size}')
    return {
        'name': arcname,
        'data_offset': data_offset,
        'skip_4k': data_offset // BLOCK_BYTES,
        'size': file_size,
        'sha256': digest.hexdigest(),
    }


def compress_and_split_userdata(userdata: Path, work: Path, chunk_bytes: int,
                                gzip_level: int) -> list[Path]:
    """Compress userdata-root.img with gzip into <= chunk_bytes part files."""
    if chunk_bytes < BLOCK_BYTES or chunk_bytes % BLOCK_BYTES != 0:
        raise SystemExit('chunk_bytes must be a positive 4 KiB multiple')
    parts_dir = work / 'parts'
    parts_dir.mkdir(parents=True, exist_ok=True)
    pigz = shutil.which('pigz')

    parts: list[Path] = []
    part_index = 0
    written_in_part = 0
    current = None

    def open_next():
        nonlocal part_index, written_in_part, current
        if current is not None:
            current.close()
        path = parts_dir / f'part.{part_index:03d}'
        parts.append(path)
        part_index += 1
        written_in_part = 0
        current = path.open('wb')

    def emit(data: bytes):
        nonlocal written_in_part
        mv = memoryview(data)
        pos = 0
        while pos < len(mv):
            if current is None or written_in_part >= chunk_bytes:
                open_next()
            space = chunk_bytes - written_in_part
            take = min(space, len(mv) - pos)
            current.write(mv[pos:pos + take])
            written_in_part += take
            pos += take

    try:
        if pigz:
            proc = subprocess.Popen(
                [pigz, f'-{gzip_level}', '-c', str(userdata)],
                stdout=subprocess.PIPE,
            )
            assert proc.stdout is not None
            while chunk := proc.stdout.read(4 << 20):
                emit(chunk)
            if proc.wait() != 0:
                raise SystemExit(f'pigz failed with exit code {proc.returncode}')
        else:
            import zlib
            comp = zlib.compressobj(level=gzip_level, method=zlib.DEFLATED, wbits=31)
            with userdata.open('rb') as src:
                while raw := src.read(4 << 20):
                    out = comp.compress(raw)
                    if out:
                        emit(out)
                tail = comp.flush()
                if tail:
                    emit(tail)
    finally:
        if current is not None:
            current.close()
    if not parts:
        raise SystemExit('compressed userdata produced zero parts')
    return parts


def common_shell_header(title: str) -> str:
    return f"""#!/sbin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# TWRP flashable installer for {title}
set -eu

OUTFD="$2"
ZIPFILE="$3"

ui_print() {{
  # Android mksh only accepts a single digit in a descriptor duplication.
  case "$OUTFD" in
    ''|0|*[!0-9]*) echo "$1" ;;
    1) printf 'ui_print %s\\nui_print\\n' "$1" ;;
    *) printf 'ui_print %s\\nui_print\\n' "$1" >>"/proc/self/fd/$OUTFD" || echo "$1" ;;
  esac
}}

abort() {{
  ui_print "ERROR: $1"
  exit 1
}}

check_device() {{
  if [ "${{GTA4L_SKIP_DEVICE_CHECK:-0}}" = "1" ]; then
    return 0
  fi
  dev=""
  for prop in ro.product.device ro.build.product ro.product.vendor.device ro.product.system.device; do
    val="$(getprop "$prop" 2>/dev/null || true)"
    case "$val" in
      gta4l|gta4lwifi|gta4lxx|gta4lwifixx|gta4lve|gta4lvewifi)
        dev="$val"
        break
        ;;
    esac
  done
  if [ -z "$dev" ]; then
    got="$(getprop ro.product.device 2>/dev/null || echo unknown)"
    abort "Unsupported device '$got'. Expected Samsung Tab A7 (gta4l / gta4lwifi)."
  fi
  ui_print "Device verified: $dev"
}}

check_battery() {{
  cap_file="${{GTA4L_BATTERY_PATH:-/sys/class/power_supply/battery/capacity}}"
  if [ -r "$cap_file" ]; then
    cap="$(cat "$cap_file" 2>/dev/null || echo 100)"
    cap="$(printf '%s' "$cap" | tr -cd '0-9')"
    if [ -n "$cap" ] && [ "$cap" -lt 20 ]; then
      abort "Battery too low ($cap%). Charge to at least 20% before flashing."
    fi
    ui_print "Battery level: ${{cap}}%"
  fi
}}

resolve_block() {{
  name="$1"
  override="$2"
  if [ -n "$override" ]; then
    [ -e "$override" ] || abort "Override device missing: $override"
    printf '%s' "$override"
    return 0
  fi
  for base in /dev/block/by-name /dev/block/bootdevice/by-name /dev/block/platform/soc/4744000.sdhci/by-name; do
    if [ -e "$base/$name" ]; then
      readlink -f "$base/$name" 2>/dev/null || printf '%s' "$base/$name"
      return 0
    fi
  done
  abort "Cannot locate $name partition under /dev/block/by-name."
}}

block_size_bytes() {{
  dev="$1"
  if [ -b "$dev" ]; then
    blockdev --getsize64 "$dev" 2>/dev/null && return 0
  fi
  if [ -f "$dev" ]; then
    wc -c < "$dev" | tr -d ' '
    return 0
  fi
  blockdev --getsize64 "$dev"
}}

userdata_blocks() {{
  # Keep the byte count out of mksh's signed 32-bit arithmetic. Round down
  # before printing and require the block count to fit signed 32 bits.
  printf '%s\\n' "$1" | awk '
    /^[0-9]+$/ && $1 / 4096 < 2147483648 {{ printf "%.0f", int($1 / 4096); next }}
    {{ exit 1 }}'
}}

sha256_stdin() {{
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum | awk '{{print $1}}'
  else
    shasum -a 256 | awk '{{print $1}}'
  fi
}}

read_aligned_part() {{
  skip_4k="$1"
  size_bytes="$2"
  full_4k=$((size_bytes / 4096))
  rem_bytes=$((size_bytes % 4096))
  if [ "$full_4k" -gt 0 ]; then
    dd if="$ZIPFILE" bs=4096 skip="$skip_4k" count="$full_4k" 2>/dev/null
  fi
  if [ "$rem_bytes" -gt 0 ]; then
    dd if="$ZIPFILE" bs=4096 skip=$((skip_4k + full_4k)) count=1 2>/dev/null | dd bs=1 count="$rem_bytes" 2>/dev/null
  fi
}}
"""


def render_first_boot_updater(version_label: str, boot_info: dict, boot_entry: dict,
                              userdata_info: dict, part_entries: list[dict],
                              store: dict) -> str:
    os_vroot = userdata_info['entries']['OS.vroot']
    sys_vroot = userdata_info['entries']['SystemOS.vroot']
    part_lines = '\n'.join(
        f'  read_aligned_part {p["skip_4k"]} {p["size"]}'
        for p in part_entries
    )
    return common_shell_header(f'gta4l {version_label} First Boot + Userdata') + f"""
VERSION_LABEL="{version_label}"
BOOT_SKIP_4K={boot_entry['skip_4k']}
BOOT_BLOCKS_4K={boot_info['blocks_4k']}
BOOT_BYTES={boot_info['bytes']}
BOOT_SHA256="{boot_info['sha256']}"

USERDATA_IMG_BYTES={userdata_info['image_bytes']}
USERDATA_ROOT_4K={userdata_info['image_bytes'] // BLOCK_BYTES}
MANIFEST_SHA256="{userdata_info['manifest_sha256']}"
OS_VROOT_SKIP_4K={os_vroot['offset'] // BLOCK_BYTES}
OS_VROOT_BLOCKS_4K={os_vroot['size'] // BLOCK_BYTES}
OS_VROOT_SHA256="{os_vroot['sha256']}"
SYS_VROOT_SKIP_4K={sys_vroot['offset'] // BLOCK_BYTES}
SYS_VROOT_BLOCKS_4K={sys_vroot['size'] // BLOCK_BYTES}
SYS_VROOT_SHA256="{sys_vroot['sha256']}"

DATA_PAGES={store['pages']}
STORE_BLOCKS={store['store_blocks']}
ZERO_BLOCKS={store['zero_blocks']}
GUARD_BLOCKS={store['guard_blocks']}
RESERVE_BLOCKS={store['reserve_blocks']}
ZERO_4K_SHA256="{ZERO_4K_SHA256}"

ui_print "=============================================="
ui_print " UniXNU gta4l - $VERSION_LABEL"
ui_print " FIRST BOOT + USERDATA INSTALLER"
ui_print " (7 Apple apps + Sileo + TrollStore Lite + JB)"
ui_print "=============================================="

check_device
check_battery

zip_real="$(readlink -f "$ZIPFILE" 2>/dev/null || printf '%s' "$ZIPFILE")"
case "$zip_real" in
  /data/*|/sdcard/*|/storage/emulated/*)
    abort "Cannot flash userdata from internal storage ($zip_real). Copy the zip to MicroSD (/external_sd) or USB-OTG (/usb-otg) and flash from there."
    ;;
esac

ui_print "Unmounting /data and internal storage..."
umount /sdcard 2>/dev/null || true
umount /data/media 2>/dev/null || true
umount /data 2>/dev/null || true

check_userdata_unmounted() {{
  if grep -Eq '[[:space:]](/data|/sdcard|/data/media)[[:space:]]' /proc/mounts; then
    abort "Userdata remains mounted; refusing to overwrite it."
  else
    [ "$?" -eq 1 ] || abort "Cannot verify userdata mounts; refusing to overwrite it."
  fi
}}
check_userdata_unmounted

BOOT_DEV="$(resolve_block boot "${{GTA4L_BOOT_DEV:-}}")"
USERDATA_DEV="$(resolve_block userdata "${{GTA4L_USERDATA_DEV:-}}")"
ui_print "BOOT:     $BOOT_DEV"
ui_print "USERDATA: $USERDATA_DEV"

BOOT_PART_BYTES="$(block_size_bytes "$BOOT_DEV")"
USERDATA_PART_BYTES="$(block_size_bytes "$USERDATA_DEV")"
[ "$BOOT_PART_BYTES" -ge "$BOOT_BYTES" ] || abort "BOOT partition ($BOOT_PART_BYTES B) smaller than boot image ($BOOT_BYTES B)."

USABLE_4K="$(userdata_blocks "$USERDATA_PART_BYTES")" || abort "Invalid userdata partition size."
NEEDED_4K=$((USERDATA_ROOT_4K + GUARD_BLOCKS + STORE_BLOCKS + RESERVE_BLOCKS))
[ "$USABLE_4K" -ge "$NEEDED_4K" ] || abort "userdata partition ($USABLE_4K 4K blocks) is too small (needs $NEEDED_4K 4K blocks)."
STORE_FIRST_4K=$((USABLE_4K - RESERVE_BLOCKS - STORE_BLOCKS))
ui_print "Data store window: 4K block $STORE_FIRST_4K (+$STORE_BLOCKS blocks, zeroing $ZERO_BLOCKS header+record blocks)"

confirm_wipe() {{
  case "${{GTA4L_CONFIRM_WIPE:-}}" in
    yes|YES|1)
      ui_print "Wipe confirmation accepted via GTA4L_CONFIRM_WIPE."
      return 0
      ;;
    no|NO|0)
      abort "Cancelled via GTA4L_CONFIRM_WIPE. No partitions were modified."
      ;;
  esac
  ui_print "=============================================="
  ui_print " WARNING: THIS WILL WIPE ALL DATA ON USERDATA!"
  ui_print " (Android /data, /sdcard, and any prior OS)"
  ui_print " Press VOLUME UP within 15s to WIPE & FLASH."
  ui_print " Press VOLUME DOWN (or wait) to CANCEL safely."
  ui_print "=============================================="
  command -v getevent >/dev/null 2>&1 || abort "getevent not found; cannot confirm userdata wipe safely."
  if command -v timeout >/dev/null 2>&1; then
    key_hit="$(timeout 15 getevent -l 2>/dev/null | grep -m 1 -E 'KEY_VOLUME(UP|DOWN).*DOWN|007[23].*00000001' || true)"
  else
    key_hit="$(getevent -l 2>/dev/null | grep -m 1 -E 'KEY_VOLUME(UP|DOWN).*DOWN|007[23].*00000001' || true)"
  fi
  case "$key_hit" in
    *KEY_VOLUMEUP*|*0073*)
      ui_print "Volume Up detected - confirmed! Wiping userdata..."
      return 0
      ;;
    *KEY_VOLUMEDOWN*|*0072*)
      abort "Cancelled by user (Volume Down pressed). No partitions were modified."
      ;;
    *)
      abort "Confirmation timed out (15s). No partitions were modified."
      ;;
  esac
}}

wipe_userdata() {{
  ui_print "Wiping userdata partition beforehand..."
  if [ -b "$USERDATA_DEV" ] && command -v blkdiscard >/dev/null 2>&1; then
    if blkdiscard "$USERDATA_DEV" 2>/dev/null; then
      sync
      ui_print "Userdata wiped via hardware blkdiscard."
      return 0
    fi
  fi
  # Fallback when blkdiscard is unavailable: clear leading/trailing metadata
  # (4 MiB at start and end) plus the Data store header and commit-record area.
  dd if=/dev/zero of="$USERDATA_DEV" bs=4096 count=1024 conv=notrunc 2>/dev/null
  if [ "$USABLE_4K" -gt 1024 ]; then
    dd if=/dev/zero of="$USERDATA_DEV" bs=4096 seek=$((USABLE_4K - 1024)) count=1024 conv=notrunc 2>/dev/null
  fi
  sync
  ui_print "Userdata metadata wiped."
}}

confirm_wipe
check_userdata_unmounted
wipe_userdata

ui_print "Writing iPadOS 18.7.12 SHNGROOT userdata image (~10.15 GiB, takes several minutes)..."
stream_userdata() {{
{part_lines}
}}
stream_userdata | gzip -dc | dd of="$USERDATA_DEV" bs=4096 conv=notrunc 2>/dev/null
sync

ui_print "Verifying SHNGROOT manifest and VerifiedRoot tables..."
got_manifest="$(dd if="$USERDATA_DEV" bs=4096 count=1 2>/dev/null | sha256_stdin)"
[ "$got_manifest" = "$MANIFEST_SHA256" ] || abort "SHNGROOT manifest readback mismatch ($got_manifest != $MANIFEST_SHA256)"

got_os_vroot="$(dd if="$USERDATA_DEV" bs=4096 skip="$OS_VROOT_SKIP_4K" count="$OS_VROOT_BLOCKS_4K" 2>/dev/null | sha256_stdin)"
[ "$got_os_vroot" = "$OS_VROOT_SHA256" ] || abort "OS.vroot readback mismatch ($got_os_vroot != $OS_VROOT_SHA256)"

got_sys_vroot="$(dd if="$USERDATA_DEV" bs=4096 skip="$SYS_VROOT_SKIP_4K" count="$SYS_VROOT_BLOCKS_4K" 2>/dev/null | sha256_stdin)"
[ "$got_sys_vroot" = "$SYS_VROOT_SHA256" ] || abort "SystemOS.vroot readback mismatch ($got_sys_vroot != $SYS_VROOT_SHA256)"
ui_print "Userdata manifest and VerifiedRoot tables OK."

ui_print "Zeroing persistent Data store header and commit-record area..."
dd if=/dev/zero of="$USERDATA_DEV" bs=4096 seek="$STORE_FIRST_4K" count="$ZERO_BLOCKS" conv=notrunc 2>/dev/null
sync
got_zero="$(dd if="$USERDATA_DEV" bs=4096 skip="$STORE_FIRST_4K" count=1 2>/dev/null | sha256_stdin)"
[ "$got_zero" = "$ZERO_4K_SHA256" ] || abort "Data store header did not read back as all zeroes."
ui_print "Data store header cleared for gta4l-data-persist=2."

ui_print "Flashing first-boot image (gta4l-data-persist=2) to BOOT..."
dd if="$ZIPFILE" of="$BOOT_DEV" bs=4096 skip="$BOOT_SKIP_4K" count="$BOOT_BLOCKS_4K" conv=notrunc 2>/dev/null
sync
got_boot="$(dd if="$BOOT_DEV" bs=4096 count="$BOOT_BLOCKS_4K" 2>/dev/null | sha256_stdin)"
[ "$got_boot" = "$BOOT_SHA256" ] || abort "BOOT readback mismatch ($got_boot != $BOOT_SHA256)"

ui_print "=============================================="
ui_print " SUCCESS! First-boot + userdata installed."
ui_print " Next steps:"
ui_print " 1. Reboot to System for FIRST BOOT (~4-6 min)."
ui_print " 2. Wait for the iPadOS home screen with the"
ui_print "    7 Apple apps, Sileo & TrollStore Lite."
ui_print " 3. Return to TWRP (VolUp, VolDown, hold Power 3s)"
ui_print "    and flash gta4l-ipados18-second-boot.zip."
ui_print "=============================================="
"""


def render_second_boot_updater(version_label: str, boot_info: dict, boot_entry: dict,
                               userdata_info: dict, store: dict) -> str:
    return common_shell_header(f'gta4l {version_label} Second Boot (Daily)') + f"""
VERSION_LABEL="{version_label}"
BOOT_SKIP_4K={boot_entry['skip_4k']}
BOOT_BLOCKS_4K={boot_info['blocks_4k']}
BOOT_BYTES={boot_info['bytes']}
BOOT_SHA256="{boot_info['sha256']}"

USERDATA_ROOT_4K={userdata_info['image_bytes'] // BLOCK_BYTES}
STORE_BLOCKS={store['store_blocks']}
GUARD_BLOCKS={store['guard_blocks']}
RESERVE_BLOCKS={store['reserve_blocks']}

ui_print "=============================================="
ui_print " UniXNU gta4l - $VERSION_LABEL"
ui_print " SECOND BOOT (DAILY PERSISTENT) INSTALLER"
ui_print "=============================================="

check_device
check_battery

BOOT_DEV="$(resolve_block boot "${{GTA4L_BOOT_DEV:-}}")"
USERDATA_DEV="$(resolve_block userdata "${{GTA4L_USERDATA_DEV:-}}")"
ui_print "BOOT:     $BOOT_DEV"
ui_print "USERDATA: $USERDATA_DEV (read-only check; untouched)"

BOOT_PART_BYTES="$(block_size_bytes "$BOOT_DEV")"
USERDATA_PART_BYTES="$(block_size_bytes "$USERDATA_DEV")"
[ "$BOOT_PART_BYTES" -ge "$BOOT_BYTES" ] || abort "BOOT partition ($BOOT_PART_BYTES B) smaller than boot image ($BOOT_BYTES B)."

magic="$(dd if="$USERDATA_DEV" bs=8 count=1 2>/dev/null || true)"
[ "$magic" = "SHNGROOT" ] || abort "userdata does not carry SHNGROOT. Flash gta4l-ipados18-first-boot-and-userdata.zip first."
ui_print "Verified SHNGROOT on userdata."

USABLE_4K="$(userdata_blocks "$USERDATA_PART_BYTES")" || abort "Invalid userdata partition size."
NEEDED_4K=$((USERDATA_ROOT_4K + GUARD_BLOCKS + STORE_BLOCKS + RESERVE_BLOCKS))
[ "$USABLE_4K" -ge "$NEEDED_4K" ] || abort "userdata partition ($USABLE_4K 4K blocks) is too small."
STORE_FIRST_4K=$((USABLE_4K - RESERVE_BLOCKS - STORE_BLOCKS))
store_magic="$(dd if="$USERDATA_DEV" bs=4096 skip="$STORE_FIRST_4K" count=1 2>/dev/null | dd bs=8 count=1 2>/dev/null || true)"
if [ "$store_magic" != "SHNGDATA" ]; then
  if [ "${{GTA4L_FORCE_SECOND_BOOT:-0}}" != "1" ]; then
    abort "Persistent Data store is not initialized yet (no SHNGDATA header). Boot First Boot once into iPadOS before flashing Second Boot."
  fi
  ui_print "WARNING: SHNGDATA header absent; continuing because GTA4L_FORCE_SECOND_BOOT=1."
else
  ui_print "Verified initialized Data store (SHNGDATA)."
fi

ui_print "Flashing second-boot image (gta4l-data-persist=3) to BOOT..."
dd if="$ZIPFILE" of="$BOOT_DEV" bs=4096 skip="$BOOT_SKIP_4K" count="$BOOT_BLOCKS_4K" conv=notrunc 2>/dev/null
sync
got_boot="$(dd if="$BOOT_DEV" bs=4096 count="$BOOT_BLOCKS_4K" 2>/dev/null | sha256_stdin)"
[ "$got_boot" = "$BOOT_SHA256" ] || abort "BOOT readback mismatch ($got_boot != $BOOT_SHA256)"

ui_print "=============================================="
ui_print " SUCCESS! Second-boot (daily) image installed."
ui_print " Reboot to System to resume your persistent"
ui_print " iPadOS 18.7.12 + jailbreak environment."
ui_print "=============================================="
"""


def verify_zip_entries(zip_path: Path, expected_entries: list[dict]) -> None:
    with zipfile.ZipFile(zip_path, 'r') as zf:
        bad = zf.testzip()
        if bad is not None:
            raise SystemExit(f'{zip_path}: corrupt zip member {bad}')
    with zip_path.open('rb') as handle:
        for entry in expected_entries:
            handle.seek(entry['data_offset'])
            digest = hashlib.sha256()
            remaining = entry['size']
            while remaining > 0:
                chunk = handle.read(min(4 << 20, remaining))
                if not chunk:
                    raise SystemExit(f'{zip_path}: truncated at {entry["name"]}')
                digest.update(chunk)
                remaining -= len(chunk)
            if digest.hexdigest() != entry['sha256']:
                raise SystemExit(f'{zip_path}: direct-offset SHA-256 mismatch for {entry["name"]}')


def build_zips(first_boot: Path, second_boot: Path, userdata: Path,
               output_dir: Path, data_bytes: int, version_label: str,
               chunk_bytes: int, gzip_level: int) -> dict:
    boot1 = validate_boot_image(first_boot, 'first-boot')
    boot2 = validate_boot_image(second_boot, 'second-boot')
    ud = parse_shngroot_header(userdata)
    store = store_layout_constants(data_bytes)

    output_dir.mkdir(parents=True, exist_ok=True)
    first_zip = output_dir / FIRST_ZIP_NAME
    second_zip = output_dir / SECOND_ZIP_NAME

    with tempfile.TemporaryDirectory(prefix='gta4l-twrp-zips-', dir=output_dir) as tmp:
        work = Path(tmp)
        parts = compress_and_split_userdata(userdata, work, chunk_bytes, gzip_level)

        # 1. Build First Boot + Userdata TWRP zip.
        part_entries = []
        with zipfile.ZipFile(first_zip, 'w', compression=zipfile.ZIP_STORED, allowZip64=True) as zf:
            boot1_entry = write_aligned_stored_entry(zf, 'boot-first.img', first_boot)
            for idx, part_path in enumerate(parts):
                part_entries.append(
                    write_aligned_stored_entry(zf, f'userdata/part.{idx:03d}', part_path))
            updater1 = render_first_boot_updater(
                version_label, boot1, boot1_entry, ud, part_entries, store)
            manifest1 = {
                'kind': 'gta4l-twrp-first-boot-userdata',
                'version': version_label,
                'boot_first': boot1,
                'userdata': {
                    'image_bytes': ud['image_bytes'],
                    'manifest_sha256': ud['manifest_sha256'],
                    'os_vroot_sha256': ud['entries']['OS.vroot']['sha256'],
                    'systemos_vroot_sha256': ud['entries']['SystemOS.vroot']['sha256'],
                    'compressed_parts': len(part_entries),
                    'compressed_bytes': sum(p['size'] for p in part_entries),
                },
                'data_store': store,
            }
            zi_bin = zipfile.ZipInfo('META-INF/com/google/android/update-binary',
                                     date_time=(2026, 12, 29, 0, 0, 0))
            zi_bin.external_attr = 0o755 << 16
            zf.writestr(zi_bin, updater1.encode('utf-8'), compress_type=zipfile.ZIP_DEFLATED)
            zf.writestr(
                zipfile.ZipInfo('META-INF/com/google/android/updater-script',
                                date_time=(2026, 12, 29, 0, 0, 0)),
                UPDATER_SCRIPT_BODY,
                compress_type=zipfile.ZIP_DEFLATED,
            )
            zf.writestr(
                zipfile.ZipInfo('manifest.json', date_time=(2026, 12, 29, 0, 0, 0)),
                (json.dumps(manifest1, indent=2) + '\n').encode('utf-8'),
                compress_type=zipfile.ZIP_DEFLATED,
            )

        verify_zip_entries(first_zip, [boot1_entry, *part_entries])

        # 2. Build Second Boot TWRP zip.
        with zipfile.ZipFile(second_zip, 'w', compression=zipfile.ZIP_STORED, allowZip64=True) as zf:
            boot2_entry = write_aligned_stored_entry(zf, 'boot-second.img', second_boot)
            updater2 = render_second_boot_updater(
                version_label, boot2, boot2_entry, ud, store)
            manifest2 = {
                'kind': 'gta4l-twrp-second-boot',
                'version': version_label,
                'boot_second': boot2,
                'userdata_image_bytes': ud['image_bytes'],
                'data_store': store,
            }
            zi_bin = zipfile.ZipInfo('META-INF/com/google/android/update-binary',
                                     date_time=(2026, 12, 29, 0, 0, 0))
            zi_bin.external_attr = 0o755 << 16
            zf.writestr(zi_bin, updater2.encode('utf-8'), compress_type=zipfile.ZIP_DEFLATED)
            zf.writestr(
                zipfile.ZipInfo('META-INF/com/google/android/updater-script',
                                date_time=(2026, 12, 29, 0, 0, 0)),
                UPDATER_SCRIPT_BODY,
                compress_type=zipfile.ZIP_DEFLATED,
            )
            zf.writestr(
                zipfile.ZipInfo('manifest.json', date_time=(2026, 12, 29, 0, 0, 0)),
                (json.dumps(manifest2, indent=2) + '\n').encode('utf-8'),
                compress_type=zipfile.ZIP_DEFLATED,
            )

        verify_zip_entries(second_zip, [boot2_entry])

    summary = {
        'version': version_label,
        'first_boot_zip': {
            'file': first_zip.name,
            'bytes': first_zip.stat().st_size,
            'sha256': sha256_file(first_zip),
            'boot_sha256': boot1['sha256'],
            'userdata_manifest_sha256': ud['manifest_sha256'],
            'userdata_parts': len(part_entries),
        },
        'second_boot_zip': {
            'file': second_zip.name,
            'bytes': second_zip.stat().st_size,
            'sha256': sha256_file(second_zip),
            'boot_sha256': boot2['sha256'],
        },
        'data_store': store,
    }
    (output_dir / 'twrp-zips-manifest.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary, indent=2))
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--first-boot', type=Path, required=True,
                        help='first-boot Android boot.img (gta4l-data-persist=2)')
    parser.add_argument('--second-boot', type=Path, required=True,
                        help='second-boot Android boot.img (gta4l-data-persist=3)')
    parser.add_argument('--userdata', type=Path, required=True,
                        help='SHNGROOT v2 userdata-root.img')
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--data-bytes', type=int, default=DEFAULT_DATA_BYTES,
                        help=f'logical Data seed size in bytes (default: {DEFAULT_DATA_BYTES})')
    parser.add_argument('--version-label', default='iPadOS 18.7.12 (22H390) Beta 1')
    parser.add_argument('--chunk-mib', type=int, default=512,
                        help='max MiB per stored gzip chunk inside the first-boot zip (default: 512)')
    parser.add_argument('--gzip-level', type=int, default=1, choices=range(1, 10),
                        help='gzip compression level for userdata (default: 1)')
    args = parser.parse_args()
    build_zips(
        args.first_boot, args.second_boot, args.userdata, args.output_dir,
        args.data_bytes, args.version_label, args.chunk_mib * (1 << 20),
        args.gzip_level,
    )
    return 0


if __name__ == '__main__':
    sys.exit(main())
