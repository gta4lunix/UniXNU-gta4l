#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the gta4l touch-firmware container.

The Python builder and the C parser must agree byte for byte, the parser must
reject a bad CRC and out-of-bounds entries, the pinned list must accept the
blobs this board has run and nothing else, and the 4 MiB window must stay
clear of the Data store and the log window on both GPT layouts and on a larger
disk.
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
OUT = ROOT / 'out' / 'gta4l'
sys.path.insert(0, str(ROOT / 'scripts'))

import gta4l_touch_firmware as container  # noqa: E402

PROGRAM = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "Gta4lTouchFirmware.h"
#include "Gta4lEmmcStore.h"
#include "Gta4lLogRing.h"

static unsigned char *load(const char *path, unsigned *bytes)
{
    FILE *f = fopen(path, "rb");
    long size;
    unsigned char *data;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
    size = ftell(f);
    if (size <= 0) { fclose(f); return NULL; }
    rewind(f);
    data = malloc((size_t)size);
    if (!data) { fclose(f); return NULL; }
    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data); fclose(f); return NULL;
    }
    fclose(f);
    *bytes = (unsigned)size;
    return data;
}

static int plans(void)
{
    static const uint64_t firsts[3] = { 15155200ull, 15203328ull, 15155200ull };
    static const uint64_t lasts[3] = { 61071326ull, 61071326ull, 122142638ull };
    unsigned index;

    for (index = 0; index < 3; index++) {
        struct gta4l_emmc_store_geometry store_geometry;
        struct gta4l_emmc_store_plan store;
        struct gta4l_log_geometry log_geometry;
        struct gta4l_log_plan log_plan;
        struct gta4l_touch_fw_geometry fw_geometry;
        struct gta4l_touch_fw_plan fw;
        uint32_t reason = 0;

        memset(&store_geometry, 0, sizeof(store_geometry));
        store_geometry.partition_first_lba = firsts[index];
        store_geometry.partition_last_lba = lasts[index];
        store_geometry.root_image_bytes = 9455947776ull;
        store_geometry.disk_bytes = 6442450944ull;
        store_geometry.reserve_blocks = GTA4L_EMMC_STORE_RESERVE_BLOCKS;
        store_geometry.guard_blocks = GTA4L_EMMC_STORE_GUARD_BLOCKS;
        if (!gta4l_emmc_store_plan_build(&store_geometry, &store, &reason))
            return 10 + (int)index;

        memset(&log_geometry, 0, sizeof(log_geometry));
        log_geometry.partition_first_lba = firsts[index];
        log_geometry.partition_last_lba = lasts[index];
        log_geometry.root_image_bytes = 9455947776ull;
        log_geometry.reserve_blocks = GTA4L_EMMC_STORE_RESERVE_BLOCKS;
        log_geometry.guard_blocks = GTA4L_EMMC_STORE_GUARD_BLOCKS;
        if (!gta4l_log_plan_build(&log_geometry, &log_plan, &reason))
            return 20 + (int)index;

        memset(&fw_geometry, 0, sizeof(fw_geometry));
        fw_geometry.partition_first_lba = firsts[index];
        fw_geometry.partition_last_lba = lasts[index];
        fw_geometry.reserve_blocks = GTA4L_EMMC_STORE_RESERVE_BLOCKS;
        if (!gta4l_touch_fw_plan_build(&fw_geometry, &fw, &reason))
            return 30 + (int)index;

        /* The window starts exactly where the store ends and stays below
         * the log window. */
        if (fw.first_lba != store.last_lba + 1u)
            return 40 + (int)index;
        if (fw.last_lba >= log_plan.first_lba)
            return 50 + (int)index;
        if (fw.window_blocks != GTA4L_TOUCH_FW_WINDOW_BLOCKS)
            return 60 + (int)index;
    }
    return 0;
}

int main(int argc, char **argv)
{
    unsigned char *image;
    unsigned bytes = 0;
    struct gta4l_touch_fw_header header;
    struct gta4l_touch_fw_entry entry;
    uint32_t reason = 0;
    int result;

    if (argc != 3) return 1;
    result = plans();
    if (result) return result;
    image = load(argv[1], &bytes);
    if (!image) return 2;

    if (strcmp(argv[2], "crc") == 0) {
        if (gta4l_touch_fw_header_parse(image, bytes, &header, &reason))
            return 3;
        if (reason != GTA4L_TOUCH_FW_CRC) return 4;
        free(image);
        return 0;
    }
    if (strcmp(argv[2], "bounds") == 0) {
        if (!gta4l_touch_fw_header_parse(image, bytes, &header, &reason))
            return 5;
        if (gta4l_touch_fw_entry_get(image, bytes, 0u, &entry, &reason))
            return 6;
        if (reason != GTA4L_TOUCH_FW_BOUNDS) return 7;
        free(image);
        return 0;
    }
    if (strcmp(argv[2], "badliteral") == 0) {
        if (!gta4l_touch_fw_header_parse(image, bytes, &header, &reason))
            return 8;
        if (gta4l_touch_fw_entry_get(image, bytes, 0u, &entry, &reason))
            return 9;
        free(image);
        return 0;
    }
    if (!gta4l_touch_fw_header_parse(image, bytes, &header, &reason))
        return 11;
    if (header.entries == 0u) return 12;
    if (!gta4l_touch_fw_entry_get(image, bytes, 0u, &entry, &reason))
        return 13;

    if (strcmp(header.panel, "hlt_auo") != 0) return 20;
    if (strcmp(argv[2], "synthetic") == 0) {
        if (gta4l_touch_fw_find(image, bytes, "novatek_ts_fw_test.bin",
            &entry, &reason) == 0) return 14;
        if (gta4l_touch_fw_hash_pinned("novatek_ts_fw_test.bin",
            entry.sha256) != 0) return 15;
    } else if (strcmp(argv[2], "real") == 0) {
        if (!gta4l_touch_fw_find(image, bytes, "novatek_ts_fw_hlt_auo.bin",
            &entry, &reason)) return 16;
        if (!gta4l_touch_fw_hash_pinned("novatek_ts_fw_hlt_auo.bin",
            entry.sha256)) return 17;
        if (gta4l_touch_fw_hash_pinned("novatek_ts_fw_hlt_auo.bin",
            NULL) != 0) return 18;
    } else {
        return 19;
    }
    free(image);
    return 0;
}
"""


def compile_harness(tmp):
    compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not compiler:
        return None, 'SKIP: no C compiler'
    source = Path(tmp) / 'fw.c'
    binary = Path(tmp) / 'fw'
    source.write_text(PROGRAM)
    built = subprocess.run(
        [compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
         '-I', str(PACKAGE), str(source),
         str(PACKAGE / 'Gta4lTouchFirmware.c'),
         str(PACKAGE / 'Gta4lEmmcStore.c'),
         str(PACKAGE / 'Gta4lLogRing.c'), '-o', str(binary)],
        text=True, capture_output=True)
    if built.returncode != 0:
        return None, 'harness compile failed:\n' + built.stderr
    return binary, None


def run(binary, image, mode):
    result = subprocess.run([str(binary), str(image), mode],
                            capture_output=True)
    return result.returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    problems = []
    with tempfile.TemporaryDirectory(prefix='gta4l-touch-fw-') as tmp:
        binary, error = compile_harness(tmp)
        if error:
            print(error)
            return 1 if 'compile failed' in error else 0

        synthetic = Path(tmp) / 'synthetic'
        synthetic.mkdir()
        for name, size, seed in (('novatek_ts_fw_test.bin', 4096, b'1'),
                                 ('Himax_firmware_test.bin', 8192, b'2')):
            (synthetic / name).write_bytes(seed * size)
        image = container.build('hlt_auo', container.collect(synthetic))
        path = Path(tmp) / 'synthetic.img'
        path.write_bytes(image)
        code = run(binary, path, 'synthetic')
        if code:
            problems.append(f'synthetic container: harness returned {code}')

        mutated = bytearray(image)
        mutated[container.CRC_OFF] ^= 0xff
        path = Path(tmp) / 'crc.img'
        path.write_bytes(mutated)
        code = run(binary, path, 'crc')
        if code:
            problems.append(f'corrupt header CRC: harness returned {code}')

        mutated = bytearray(image)
        # offset is a u32 after the name; push its top byte past the window
        # and repair the CRC so the bounds check itself is what refuses it
        mutated[container.ENTRIES_OFF + container.NAME_BYTES + 3] = 0xff
        struct.pack_into('<I', mutated, container.CRC_OFF,
                         container.crc32(bytes(mutated[:container.CRC_BYTES])))
        path = Path(tmp) / 'bounds.img'
        path.write_bytes(mutated)
        code = run(binary, path, 'bounds')
        if code:
            problems.append(f'out-of-window entry: harness returned {code}')

        aligned = bytearray(image)
        slot = container.ENTRIES_OFF + container.NAME_BYTES + 4
        struct.pack_into('<I', aligned, slot,
                         struct.unpack_from('<I', aligned, slot)[0] + 1)
        struct.pack_into('<I', aligned, container.CRC_OFF,
                         container.crc32(bytes(aligned[:container.CRC_BYTES])))
        path = Path(tmp) / 'align.img'
        path.write_bytes(aligned)
        code = run(binary, path, 'bounds')
        if code:
            problems.append(f'unaligned blob size: harness returned {code}')

        real_dir = OUT / 'firmware-novatek'
        himax = OUT / 'firmware-hx83102e' / 'Himax_firmware_djn_jdi.bin'
        if real_dir.is_dir():
            paths = container.collect(real_dir)
            if himax.is_file():
                paths.append(himax)
            image = container.build('hlt_auo', paths)
            path = Path(tmp) / 'real.img'
            path.write_bytes(image)
            code = run(binary, path, 'real')
            if code:
                problems.append(f'real blobs: harness returned {code}')
            try:
                panel, entries, used = container.read(image)
                if panel != 'hlt_auo' or used > container.WINDOW_BYTES:
                    problems.append('real container: panel or size mismatch')
                for entry in entries:
                    if hashlib.sha256(entry['data']).hexdigest() != entry['sha256']:
                        problems.append(f"real container: {entry['name']} hash")
            except ValueError as error:
                problems.append(f'real container: {error}')
        else:
            print('SKIP: no validated blobs under out/ for the pinned-hash check')

    if problems:
        for problem in problems:
            print('FAIL ' + problem)
        return 1
    print('PASS: touch-firmware container, pinned hashes and reserve layout')
    return 0


if __name__ == '__main__':
    sys.exit(main())
