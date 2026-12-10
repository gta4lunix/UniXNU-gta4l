#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the boot-time vendor reader.

Builds a synthetic `super`: the dynamic-partition metadata layout decoded from
the SM-T505N, plus an ext4 filesystem laid out with mke2fs and populated with
debugfs. Nothing from a real tablet enters the test. The C reader must find
/firmware/<name>, return the exact bytes, and refuse a missing file, a broken
magic, and an extent past the end of super.
"""
import argparse
import hashlib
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
    struct gta4l_touch_vendor_extent vendor;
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
        (uint64_t)size / 512u, "vendor", &vendor, &reason)) {
        printf("lp:%s\n", gta4l_touch_vendor_reason_string(reason));
        return 10;
    }
    if (strcmp(argv[2], "notfound") == 0) {
        io.context = 0;
        io.read = io_read;
        io.block = malloc(4096);
        io.block_bytes = 4096;
        gImage = fopen(argv[1], "rb");
        if (!gImage) return 4;
        out = malloc(256u * 1024u);
        if (gta4l_touch_vendor_read_file(&io, &vendor, "novatek_ts_fw_absent.bin",
            out, 256u * 1024u, &bytes, &reason)) return 11;
        if (reason != GTA4L_TOUCH_VENDOR_NOT_FOUND) {
            printf("reason:%s\n", gta4l_touch_vendor_reason_string(reason));
            return 12;
        }
        return 0;
    }
    io.context = 0;
    io.read = io_read;
    io.block = malloc(4096);
    io.block_bytes = 4096;
    gImage = fopen(argv[1], "rb");
    if (!gImage) return 5;
    out = malloc(256u * 1024u);
    if (!gta4l_touch_vendor_read_file(&io, &vendor, argv[2], out,
        256u * 1024u, &bytes, &reason)) {
        printf("read:%s\n", gta4l_touch_vendor_reason_string(reason));
        return 13;
    }
    file = fopen(argv[3], "wb");
    if (!file) return 6;
    fwrite(out, 1, bytes, file);
    fclose(file);
    printf("%u\n", bytes);
    return 0;
}
"""


def run(command, **kwargs):
    return subprocess.run(command, check=True, capture_output=True, **kwargs)


def make_ext4(work, files):
    image = work / 'vendor.img'
    with open(image, 'wb') as handle:
        handle.truncate(24 * 1024 * 1024)
    run(['mke2fs', '-q', '-F', '-t', 'ext4', '-b', '4096', '-I', '256',
         '-O', '^metadata_csum,^64bit', str(image)])
    run(['debugfs', '-w', '-R', 'mkdir /firmware', str(image)])
    for index, (name, data) in enumerate(files.items()):
        local = work / f'blob{index}.bin'
        local.write_bytes(data)
        run(['debugfs', '-w', '-R', f'write {local} /firmware/{name}',
             str(image)])
    return image


def build_super(work, ext4):
    super_bytes = 64 * 1024 * 1024
    image = bytearray(super_bytes)
    vendor_sector = 8192
    data = ext4.read_bytes()
    image[vendor_sector * 512:vendor_sector * 512 + len(data)] = data

    parts = [('system', 0, 2048, 4096), ('vendor', 1, len(data) // 512,
                                          vendor_sector)]
    extents = [(sectors, 0, at, 0) for _, _, sectors, at in parts]
    tables = bytearray()
    table_at = {}
    for name, first, _, _ in parts:
        entry = bytearray(52)
        entry[:len(name)] = name.encode()
        struct.pack_into('<IIII', entry, 36, 0, first, 1, 1)
        tables += entry
    table_at['partitions'] = (0, len(parts), 52)
    extent_at = len(tables)
    for sectors, kind, at, source in extents:
        tables += struct.pack('<QIQI', sectors, kind, at, source)
    table_at['extents'] = (extent_at, len(extents), 24)
    groups = struct.pack('<36sI', b'default', 0)
    table_at['groups'] = (len(tables), 1, 48)
    tables += groups

    header = bytearray(128)
    struct.pack_into('<IHHII', header, 0, 0x414c5030, 10, 0, 128, 0)
    struct.pack_into('<I', header, 44, len(tables))
    for index, key in enumerate(('partitions', 'extents', 'groups')):
        offset, count, size = table_at[key]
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
        compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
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
        }
        ext4 = make_ext4(work, files)
        super_image = build_super(work, ext4)

        for name, data in files.items():
            out = work / 'out.bin'
            result = subprocess.run([str(binary), str(super_image), name,
                                     str(out)], capture_output=True, text=True)
            if result.returncode != 0:
                problems.append(f'{name}: reader returned {result.returncode} '
                                f'{result.stdout.strip()}')
                continue
            got = out.read_bytes()
            if hashlib.sha256(got).digest() != hashlib.sha256(data).digest():
                problems.append(f'{name}: bytes differ')

        result = subprocess.run([str(binary), str(super_image), 'notfound',
                                 '-'], capture_output=True, text=True)
        if result.returncode != 0:
            problems.append(f'missing file: returned {result.returncode} '
                            f'{result.stdout.strip()}')

        broken = bytearray(super_image.read_bytes())
        broken[12288] = 0
        bad = work / 'bad.img'
        bad.write_bytes(broken)
        result = subprocess.run([str(binary), str(bad), 'x', '-'],
                                capture_output=True, text=True)
        if result.returncode != 10 or 'lp magic' not in result.stdout:
            problems.append(f'bad magic: returned {result.returncode} '
                            f'{result.stdout.strip()}')

        broken = bytearray(super_image.read_bytes())
        # second extent is vendor: its sector count runs past super
        struct.pack_into('<Q', broken, 12288 + 128 + 52 * 2 + 24,
                         0xffffffffffff)
        bad.write_bytes(broken)
        result = subprocess.run([str(binary), str(bad), 'x', '-'],
                                capture_output=True, text=True)
        if result.returncode != 10 or 'lp bounds' not in result.stdout:
            problems.append(f'extent past super: returned {result.returncode} '
                            f'{result.stdout.strip()}')

    if problems:
        for problem in problems:
            print('FAIL ' + problem)
        return 1
    print('PASS: vendor metadata, ext4 walk and bounds')
    return 0


if __name__ == '__main__':
    sys.exit(main())
