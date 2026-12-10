#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the boot-time vendor reader.

Builds synthetic `super` images: the dynamic-partition metadata layout from the
tablet, plus ext4 filesystems made with mke2fs/debugfs. Cases:

- single-group ext4 (the stock layout that works on the SM-T505N);
- multi-group ext4 with /firmware in group 1 (fails without per-group inode
  tables, as on a vendor image whose inodes cross the first group);
- a 256-byte metadata header (liblp v10.2);
- vendor split into two linear extents;
- a file whose size is not a multiple of 4 KiB;
- a missing file, a broken magic, and an extent past the end of super.

Nothing from a real tablet enters the test.
"""
import argparse
import hashlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'package'

PROGRAM = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Gta4lTouchVendor.h"

static FILE *gImage;

static int io_read(void *context, uint64_t sector, uint32_t sectors,
    void *destination)
{
    (void)context;
    if (fseek(gImage, (long)(sector * 512u), SEEK_SET) != 0) return 0;
    return fread(destination, 1, (size_t)sectors * 512u, gImage) ==
        (size_t)sectors * 512u;
}

int main(int argc, char **argv)
{
    unsigned char *image;
    long size;
    struct gta4l_touch_vendor_map map;
    struct gta4l_touch_vendor_io io;
    unsigned char *out;
    unsigned bytes = 0;
    unsigned reason = 0;
    FILE *file;

    if (argc != 4) return 1;
    file = fopen(argv[1], "rb");
    if (!file) return 2;
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    rewind(file);
    image = malloc((size_t)size);
    if (!image || fread(image, 1, (size_t)size, file) != (size_t)size) return 3;
    fclose(file);
    if (!gta4l_touch_vendor_find_partition(image + 12288, 4096, 0,
        (uint64_t)size / 512u, "vendor", &map, &reason)) {
        printf("lp:%s\n", gta4l_touch_vendor_reason_string(reason));
        return 10;
    }
    io.context = 0;
    io.read = io_read;
    io.block = malloc(4096);
    io.block_bytes = 4096;
    gImage = fopen(argv[1], "rb");
    if (!gImage) return 4;
    out = malloc(256u * 1024u);
    if (strcmp(argv[2], "notfound") == 0) {
        if (gta4l_touch_vendor_read_file(&io, &map, "novatek_ts_fw_absent.bin",
            out, 256u * 1024u, &bytes, &reason)) return 11;
        if (reason != GTA4L_TOUCH_VENDOR_NOT_FOUND) {
            printf("reason:%s\n", gta4l_touch_vendor_reason_string(reason));
            return 12;
        }
        return 0;
    }
    if (!gta4l_touch_vendor_read_file(&io, &map, argv[2], out,
        256u * 1024u, &bytes, &reason)) {
        printf("read:%s\n", gta4l_touch_vendor_reason_string(reason));
        return 13;
    }
    file = fopen(argv[3], "wb");
    if (!file) return 5;
    fwrite(out, 1, bytes, file);
    fclose(file);
    printf("%u\n", bytes);
    return 0;
}
"""


def run(command, **kwargs):
    return subprocess.run(command, check=True, capture_output=True, **kwargs)


def make_ext4(work, files, fill=0, blocks_per_group=32768):
    image = work / 'vendor.img'
    with open(image, 'wb') as handle:
        handle.truncate(24 * 1024 * 1024)
    run(['mke2fs', '-q', '-F', '-t', 'ext4', '-b', '4096', '-I', '256',
         '-g', str(blocks_per_group), '-i', '16384',
         '-O', '^metadata_csum,^64bit', str(image)])
    filler = work / 'filler.bin'
    filler.write_bytes(b'\0')
    batch = work / 'fill.txt'
    lines = []
    for index in range(fill):
        lines.append(f'write {filler} /filler{index:04d}')
    if lines:
        batch.write_text('\n'.join(lines) + '\n')
        run(['debugfs', '-w', '-f', str(batch), str(image)])
    run(['debugfs', '-w', '-R', 'mkdir /firmware', str(image)])
    for index, (name, data) in enumerate(files.items()):
        local = work / f'blob{index}.bin'
        local.write_bytes(data)
        run(['debugfs', '-w', '-R', f'write {local} /firmware/{name}',
             str(image)])
    stat = run(['debugfs', '-R', 'stat /firmware', str(image)]).stdout.decode()
    match = re.search(r'Inode:\s*(\d+)', stat)
    firmware_inode = int(match.group(1)) if match else 0
    return image, firmware_inode


def ext4_inodes_per_group(image):
    data = image.read_bytes()
    return struct.unpack_from('<I', data, 1024 + 40)[0]


def build_super(work, ext4, header_size=128, split=False, vendor_extra=0):
    super_bytes = 64 * 1024 * 1024
    image = bytearray(super_bytes)
    data = ext4.read_bytes()
    half = (len(data) // 2) & ~4095
    if split:
        runs = [(half // 512, 8192), ((len(data) - half) // 512, 32768)]
    else:
        runs = [(len(data) // 512, 8192)]

    parts = [('system', 0, 1, 4096), ('vendor', 1, len(runs), runs[0][1])]
    extents = [(2048, 0, 4096, 0)]
    for index, (sectors, at) in enumerate(runs):
        extents.append((sectors, 0, at, 0))
        start = at * 512
        piece = data[(half * index) if split else 0:]
        piece = piece[:sectors * 512]
        image[start:start + len(piece)] = piece
    if vendor_extra:
        extents[1] = (extents[1][0] + vendor_extra, 0, extents[1][2], 0)

    tables = bytearray()
    for name, first, count, _ in parts:
        entry = bytearray(52)
        entry[:len(name)] = name.encode()
        struct.pack_into('<IIII', entry, 36, 0, first, count, 1)
        tables += entry
    partition_at = (0, len(parts), 52)
    extent_at = len(tables)
    for sectors, kind, at, source in extents:
        tables += struct.pack('<QIQI', sectors, kind, at, source)
    extent_at = (extent_at, len(extents), 24)
    group_at = len(tables)
    tables += struct.pack('<36sI', b'default', 0)
    group_at = (group_at, 1, 48)

    header = bytearray(header_size)
    struct.pack_into('<IHHII', header, 0, 0x414c5030, 10, 0, header_size, 0)
    struct.pack_into('<I', header, 44, len(tables))
    for index, key in enumerate((partition_at, extent_at, group_at)):
        offset, count, size = key
        struct.pack_into('<III', header, 80 + index * 12, offset, count, size)
    metadata = header + tables
    image[12288:12288 + len(metadata)] = metadata
    path = work / 'super.img'
    path.write_bytes(image)
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    problems = []
    with tempfile.TemporaryDirectory(prefix='gta4l-vendor-') as tmp:
        work = Path(tmp)
        compiler = shutil.which('cc') or shutil.which('gcc') or \
            shutil.which('clang')
        if not compiler:
            print('SKIP: no C compiler')
            return 0
        source = work / 'read.c'
        binary = work / 'read'
        source.write_text(PROGRAM)
        built = subprocess.run(
            [compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
             '-I', str(PACKAGE), str(source),
             str(PACKAGE / 'Gta4lTouchVendor.c'), '-o', str(binary)],
            text=True, capture_output=True)
        if built.returncode != 0:
            print('FAIL compile:\n' + built.stderr)
            return 1

        files = {
            'novatek_ts_fw_hlt_auo.bin': bytes(range(256)) * 768,
            'Himax_firmware_djn_jdi.bin': b'\x5a' * (128 * 1024),
            'short_blob.bin': bytes(range(200)) * 41 + b'tail',  # 8232 B
        }

        def check(image, name, expected):
            out = work / 'out.bin'
            result = subprocess.run([str(binary), str(image), name, str(out)],
                                    capture_output=True, text=True)
            if result.returncode != 0:
                problems.append(f'{name} on {image.name}: {result.returncode} '
                                f'{result.stdout.strip()}')
                return
            got = out.read_bytes()
            if hashlib.sha256(got).digest() != hashlib.sha256(expected).digest():
                problems.append(f'{name} on {image.name}: bytes differ')

        def expect_fail(image, needle):
            result = subprocess.run([str(binary), str(image), 'x', '-'],
                                    capture_output=True, text=True)
            if result.returncode != 10 or needle not in result.stdout:
                problems.append(f'{image.name}: expected {needle!r}, got '
                                f'{result.returncode} {result.stdout.strip()}')

        # 1. Stock-like single group.
        ext4, inode = make_ext4(work, files)
        single = build_super(work, ext4)
        for name, data in files.items():
            check(single, name, data)
        result = subprocess.run([str(binary), str(single), 'notfound', '-'],
                                capture_output=True, text=True)
        if result.returncode != 0:
            problems.append('missing file: ' + result.stdout.strip())

        # 2. Multi-group: /firmware must land beyond the first group.
        multi_dir = work / 'multi'
        multi_dir.mkdir()
        ext4, inode = make_ext4(multi_dir, files, fill=140,
                                blocks_per_group=512)
        per_group = ext4_inodes_per_group(ext4)
        if inode == 0 or inode <= per_group:
            problems.append(f'multi-group fixture failed: /firmware inode '
                            f'{inode}, {per_group} per group')
        multi = build_super(work, ext4)
        for name, data in files.items():
            check(multi, name, data)

        # 3. v10.2 header (256 bytes).
        ext4, inode = make_ext4(work, files)
        big_header = build_super(work, ext4, header_size=256)
        for name, data in files.items():
            check(big_header, name, data)

        # 4. Vendor split into two linear extents.
        ext4, inode = make_ext4(work, files)
        split = build_super(work, ext4, split=True)
        for name, data in files.items():
            check(split, name, data)

        # 5. Broken magic and an extent past the end of super.
        broken = bytearray((work / 'super.img').read_bytes())
        broken[12288] = 0
        path = work / 'badmagic.img'
        path.write_bytes(broken)
        expect_fail(path, 'lp magic')

        broken = bytearray(single.read_bytes())
        struct.pack_into('<Q', broken, 12288 + 128 + 52 * 2 + 24, 0xffffffffffff)
        path = work / 'badextent.img'
        path.write_bytes(broken)
        expect_fail(path, 'lp bounds')

    if problems:
        for problem in problems:
            print('FAIL ' + problem)
        return 1
    print('PASS: vendor metadata, multi-group ext4, extents and bounds')
    return 0


if __name__ == '__main__':
    sys.exit(main())
