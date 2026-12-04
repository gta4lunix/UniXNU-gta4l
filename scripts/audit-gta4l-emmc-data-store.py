#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Audit the fixed gta4l Data-store placement inside userdata.

The audit is read-only and host-only. It reads `board.toml [userdata]` and,
when given, the `userdata-root.json` report of an installed SHNGROOT image.
It checks the partition capacity, the manifest extents and the padded root
image, then computes the store interval the kernel policy would use: one
4096-byte header, two commit records per page, two page slots and the Data seed pages,
placed below a fixed reserve at the end of the partition, clear of the root
image by a fixed guard.

It never opens the image, talks to a device, or authorizes a media write.
A successful report still requires the owner to confirm that the exact live
extent is unused before any write path is enabled.
"""
import argparse
import json
import math
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BLOCK = 4096
SECTOR = 512
SECTORS_PER_BLOCK = BLOCK // SECTOR
RECORD_BYTES = 16
WINDOWS = {'OS', 'SystemOS'}
OBJECTS = {'OS.vroot', 'SystemOS.vroot'}


def fail(message):
    raise ValueError(message)


def load_board(path):
    data = tomllib.loads(Path(path).read_text())
    section = data.get('userdata')
    if not isinstance(section, dict):
        fail(f'{path}: no [userdata] section')
    first = int(section['first_lba'])
    last = int(section['last_lba'])
    lba = int(section.get('lba_bytes', 512))
    if lba != SECTOR:
        fail(f'{path}: lba_bytes {lba} is not {SECTOR}')
    if first >= last:
        fail(f'{path}: empty userdata window')
    if first % SECTORS_PER_BLOCK:
        fail(f'{path}: first_lba {first:#x} is not 4 KiB aligned')
    capacity = (last - first + 1) * lba
    return first, last, capacity


def load_report(path, capacity):
    report = json.loads(Path(path).read_text())
    version = int(report.get('manifest_version', 0))
    if version != 2:
        fail(f'{path}: manifest_version {version} has no data objects')
    image = int(report.get('image_bytes', 0))
    if image <= 0 or image % BLOCK:
        fail(f'{path}: image_bytes {image} is not a positive 4 KiB multiple')
    if int(report.get('userdata_bytes', -1)) != capacity:
        fail(f'{path}: userdata_bytes does not match board.toml capacity')
    if image > capacity:
        fail(f'{path}: image is larger than the partition')
    windows = report.get('windows')
    objects = report.get('objects')
    if not isinstance(windows, list) or not isinstance(objects, list):
        fail(f'{path}: missing windows or objects')
    if {entry.get('name') for entry in windows} != WINDOWS:
        fail(f'{path}: windows are not exactly {sorted(WINDOWS)}')
    if {entry.get('name') for entry in objects} != OBJECTS:
        fail(f'{path}: objects are not exactly {sorted(OBJECTS)}')
    for entry in windows:
        if int(entry.get('offset', 0)) < 1 << 20:
            fail(f'{path}: window {entry.get("name")} overlaps the manifest')
    combined = sorted(
        ((int(entry['offset']), int(entry['size']), entry['name'])
         for entry in windows + objects))
    expected = 0
    for offset, size, name in combined:
        if offset < expected:
            fail(f'{path}: entry {name} overlaps a previous entry')
        if offset > image or size > image - offset:
            fail(f'{path}: entry {name} is outside the image')
        expected = offset + size
    return image


def plan(first, last, image, disk, reserve_blocks, guard_blocks):
    if disk <= 0 or disk % BLOCK:
        fail('disk bytes must be a positive 4 KiB multiple')
    if guard_blocks < 1:
        fail('guard must be at least one block')
    sectors = last - first + 1
    usable = sectors // SECTORS_PER_BLOCK
    pages = disk // BLOCK
    record_area = math.ceil(pages * RECORD_BYTES / BLOCK)
    blocks = 1 + 2 * record_area + 2 * pages
    root_blocks = image // BLOCK
    if image % BLOCK or image <= 0:
        fail('image bytes must be a positive 4 KiB multiple')
    needed = root_blocks + guard_blocks + blocks + reserve_blocks
    if needed > usable:
        fail(f'root + guard + store + reserve needs {needed} blocks of '
             f'{usable}')
    first_block = usable - reserve_blocks - blocks
    if first_block < root_blocks + guard_blocks:
        fail('store starts inside the root image guard')
    first_lba = first + first_block * SECTORS_PER_BLOCK
    last_lba = first + (first_block + blocks) * SECTORS_PER_BLOCK - 1
    if last_lba > last:
        fail('store ends outside the partition')
    return {
        'usable_blocks': usable,
        'first_block': first_block,
        'blocks': blocks,
        'first_lba': first_lba,
        'last_lba': last_lba,
        'bytes': blocks * BLOCK,
        'root_blocks': root_blocks,
        'root_end_lba': first + root_blocks * SECTORS_PER_BLOCK,
        'guard_lba': first_lba - (first + root_blocks * SECTORS_PER_BLOCK),
        'reserve_last_lba': last,
        'reserve_blocks': reserve_blocks,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--board', default=str(ROOT / 'board.toml'))
    parser.add_argument('--report',
                        help='userdata-root.json of the installed image')
    parser.add_argument('--image-bytes', type=int,
                        help='manifest image_bytes when there is no report')
    parser.add_argument('--disk-bytes', type=int, default=1 << 30,
                        help='logical Data seed size (default: 1 GiB)')
    parser.add_argument('--reserve-mib', type=int, default=1024)
    parser.add_argument('--guard-mib', type=int, default=4)
    parser.add_argument('--json', action='store_true')
    args = parser.parse_args()

    try:
        first, last, capacity = load_board(args.board)
        if args.report:
            image = load_report(args.report, capacity)
        elif args.image_bytes:
            image = args.image_bytes
        else:
            fail('pass --report or --image-bytes')
        result = plan(first, last, image, args.disk_bytes,
                      args.reserve_mib * (1 << 20) // BLOCK,
                      args.guard_mib * (1 << 20) // BLOCK)
    except (OSError, ValueError, tomllib.TOMLDecodeError,
            json.JSONDecodeError) as error:
        print(f'FAIL: {error}')
        return 1
    result.update({
        'partition_first_lba': first,
        'partition_last_lba': last,
        'partition_bytes': capacity,
        'image_bytes': image,
        'disk_bytes': args.disk_bytes,
        'reserve_mib': args.reserve_mib,
        'guard_mib': args.guard_mib,
        'authorizes_media_writes': False,
        'requires_live_confirmation': [
            'the exact extent is owner-designated as unused',
            'both GPT copies still match the recorded layout',
            'the installed manifest and VerifiedRoot objects match the '
            'expected installation',
        ],
    })
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        print(f'partition LBA {first:#x}..{last:#x} '
              f'({capacity} bytes)')
        print(f'root image {image} bytes; store {result["blocks"]} blocks '
              f'({result["bytes"]} bytes)')
        print(f'store LBA {result["first_lba"]}..{result["last_lba"]}, '
              f'guard {result["guard_lba"]} sectors to the root image')
        print(f'reserve {args.reserve_mib} MiB at the end of userdata')
        print('PASS: arithmetic is consistent; media writes NOT authorized')
        print('confirm on the live unit: ' +
              '; '.join(result['requires_live_confirmation']))
    return 0


if __name__ == '__main__':
    sys.exit(main())
