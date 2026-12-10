#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build or inspect the gta4l touch-firmware container.

The container lives in the first 4 MiB of the Data store's reserve (see
package/Gta4lTouchFirmware.h). It carries the panel blobs copied from a
tablet's own vendor partition, so boot images do not redistribute Samsung
firmware. The kernel accepts a blob only when its SHA-256 is pinned in
package/Gta4lTouchFirmware.c.

Usage:
    gta4l_touch_firmware.py build --panel hlt_auo --firmware DIR --out FILE
    gta4l_touch_firmware.py list --image FILE
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

MAGIC = 0x46543447
VERSION = 2
BLOCK = 4096
WINDOW_BLOCKS = 1024
WINDOW_BYTES = WINDOW_BLOCKS * BLOCK
NAME_BYTES = 40
PANEL_BYTES = 24
ENTRY_BYTES = NAME_BYTES + 4 + 4 + 32
HEADER_BYTES = 64
ENTRIES_OFF = 64
MAX_ENTRIES = 32
CRC_BYTES = BLOCK - 4
CRC_OFF = BLOCK - 4
MAX_BLOB = WINDOW_BYTES - BLOCK

# FocalTech has no driver yet; its blobs are not packed until one exists.
PREFIXES = ('novatek_ts_fw_', 'Himax_firmware_')


def crc32(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xedb88320 & (0 - (crc & 1)))
    return (~crc) & 0xffffffff


def collect(directory, names=None):
    """Blobs to pack: real firmware only, never the _mp_ factory-test files."""
    directory = Path(directory)
    found = []
    for path in sorted(directory.iterdir()):
        if not path.is_file() or not path.name.startswith(PREFIXES):
            continue
        if '_mp_' in path.name or path.suffix != '.bin':
            continue
        if names is not None and path.name not in names:
            continue
        found.append(path)
    return found


def build(panel, paths):
    if not panel or len(panel.encode()) >= PANEL_BYTES:
        raise ValueError(f'panel name {panel!r} does not fit {PANEL_BYTES} bytes')
    if not paths:
        raise ValueError('no firmware blobs to pack')
    if len(paths) > MAX_ENTRIES:
        raise ValueError(f'{len(paths)} blobs exceed the {MAX_ENTRIES}-entry table')

    entries = []
    offset = BLOCK
    used = BLOCK
    for path in paths:
        data = Path(path).read_bytes()
        name = Path(path).name
        if not name.startswith(PREFIXES) or '_mp_' in name:
            raise ValueError(f'{name}: not a firmware blob')
        if len(name.encode()) >= NAME_BYTES:
            raise ValueError(f'{name}: name is too long')
        if len(data) == 0 or len(data) > MAX_BLOB:
            raise ValueError(f'{name}: size {len(data)} is out of range')
        if len(data) % BLOCK:
            raise ValueError(f'{name}: size is not a multiple of {BLOCK}')
        if offset % BLOCK:
            raise ValueError(f'{name}: offset is not aligned')
        entries.append((name, offset, len(data), hashlib.sha256(data).digest(), data))
        offset += len(data)
        used = offset

    header = bytearray(BLOCK)
    struct.pack_into('<IIII', header, 0, MAGIC, VERSION, HEADER_BYTES, len(entries))
    header[16:16 + PANEL_BYTES] = panel.encode().ljust(PANEL_BYTES, b'\0')
    struct.pack_into('<I', header, 40, used)
    struct.pack_into('<I', header, 44, WINDOW_BLOCKS)
    for index, (name, at, length, digest, _) in enumerate(entries):
        slot = ENTRIES_OFF + index * ENTRY_BYTES
        header[slot:slot + NAME_BYTES] = name.encode().ljust(NAME_BYTES, b'\0')
        struct.pack_into('<II', header, slot + NAME_BYTES, at, length)
        header[slot + NAME_BYTES + 8:slot + NAME_BYTES + 8 + 32] = digest
    # The header block is written last, after the payload range is durable.
    struct.pack_into('<I', header, CRC_OFF, crc32(bytes(header[:CRC_BYTES])))

    image = bytearray(used)
    image[:BLOCK] = header
    for _, at, _, _, data in entries:
        image[at:at + len(data)] = data
    return bytes(image)


def read(image):
    """Parse a container; returns (panel, entries, used_bytes)."""
    block = image[:BLOCK]
    if len(block) < BLOCK:
        raise ValueError('image is shorter than one header block')
    magic, version, header_bytes, count = struct.unpack_from('<IIII', block, 0)
    if magic != MAGIC or version != VERSION or header_bytes != HEADER_BYTES:
        raise ValueError('not a gta4l touch-firmware container')
    if struct.unpack_from('<I', block, CRC_OFF)[0] != crc32(block[:CRC_BYTES]):
        raise ValueError('header CRC mismatch')
    if struct.unpack_from('<I', block, 44)[0] != WINDOW_BLOCKS:
        raise ValueError('unexpected window size')
    used = struct.unpack_from('<I', block, 40)[0]
    if used % BLOCK or used < BLOCK or used > WINDOW_BLOCKS * BLOCK:
        raise ValueError('used bytes out of range')
    panel = block[16:16 + PANEL_BYTES].split(b'\0', 1)[0].decode()
    entries = []
    for index in range(count):
        slot = ENTRIES_OFF + index * ENTRY_BYTES
        name = block[slot:slot + NAME_BYTES].split(b'\0', 1)[0].decode()
        at, length = struct.unpack_from('<II', block, slot + NAME_BYTES)
        digest = block[slot + NAME_BYTES + 8:slot + NAME_BYTES + 8 + 32]
        if not name or at < BLOCK or length == 0 or at + length > used or \
                at + length > len(image):
            raise ValueError(f'entry {index}: out of bounds')
        entries.append({'name': name, 'offset': at, 'bytes': length,
                        'sha256': digest.hex(), 'data': image[at:at + length]})
    return panel, entries, used


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    make = sub.add_parser('build')
    make.add_argument('--panel', required=True)
    make.add_argument('--firmware', required=True)
    make.add_argument('--out', required=True)
    make.add_argument('--keep', action='append', default=None,
                      help='only pack these file names')
    show = sub.add_parser('list')
    show.add_argument('--image', required=True)
    args = parser.parse_args()

    if args.command == 'build':
        paths = collect(args.firmware, args.keep)
        image = build(args.panel, paths)
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(image)
        print(f'{out}: {len(image)} bytes, panel {args.panel}, '
              f'{len(paths)} blobs')
        return 0

    panel, entries, used = read(Path(args.image).read_bytes())
    print(f'panel {panel}, {used} bytes used')
    for entry in entries:
        print(f"  {entry['name']:<40} {entry['bytes']:>8} "
              f"{entry['sha256'][:16]}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
