#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only checks for the gta4l Data-store policy and layout audit.

The test compiles package/Gta4lEmmcStore.c against a command-line harness,
runs the accept and refuse cases, sweeps the store boundaries, compiles
source mutations that remove one check each, and drives the read-only layout
audit with a synthetic userdata report. It never touches a device, IOKit,
MMIO or a real image.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
STORE = ROOT / 'package' / 'Gta4lEmmcStore.c'
RING = ROOT / 'package' / 'Gta4lLogRing.c'
HEADER = ROOT / 'package' / 'Gta4lEmmcStore.h'
HARNESS = ROOT / 'scripts' / 'sim-gta4l-emmc-store' / 'harness.c'
AUDIT = ROOT / 'scripts' / 'audit-gta4l-emmc-data-store.py'
BOARD = ROOT / 'board.toml'
ADAPTER = ROOT / 'package' / 'Gta4lEmmcBlock.cpp'
SIM = ROOT / 'scripts' / 'sim-gta4l-emmc-block'

FIRST = 0xE7FC00
LAST = 0x3A3DFDE
ROOT_BYTES = 9_455_947_776
DISK = 1 << 30
RESERVE = 262_144
GUARD = 1_024
PARTITION = (LAST - FIRST + 1) * 512
STORE_BLOCKS = 1 + 2 * (((DISK // 4096) * 16 + 4095) // 4096) + 2 * (DISK // 4096)
STORE_FIRST_LBA = 54_763_472
STORE_LAST_LBA = 58_974_167

GEOMETRY = (FIRST, LAST, ROOT_BYTES, DISK, RESERVE, GUARD)
FAILURES = []


def check(condition, message):
    if not condition:
        FAILURES.append(message)


def compile_harness(compiler, temp, source=STORE, relaxed=False):
    binary = temp / ('harness-' + source.stem)
    command = [compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
               '-I', str(ROOT / 'package'), str(HARNESS), str(source),
               '-o', str(binary)]
    if relaxed:
        command[1:1] = ['-Wno-unused-parameter', '-Wno-unused-variable',
                        '-Wno-unused-function']
    built = subprocess.run(command, text=True, capture_output=True)
    if built.returncode:
        raise SystemExit('compile failed: ' + built.stderr)
    return binary


def run(binary, *args):
    result = subprocess.run([str(binary), *map(str, args)],
                            text=True, capture_output=True)
    if result.returncode:
        raise SystemExit(f'harness {args} failed: {result.stderr}')
    line = result.stdout.strip()
    if line.startswith('ok'):
        fields = dict(item.split('=', 1) for item in line.split()[1:])
        return ('ok', fields)
    if line.startswith('deny'):
        match = re.match(r'deny reason=(\d+) text=(.*)$', line)
        if match is None:
            raise SystemExit(f'harness {args}: unexpected output {line!r}')
        return ('deny', {'reason': match.group(1), 'text': match.group(2)})
    raise SystemExit(f'harness {args}: unexpected output {line!r}')


def expect(value, want, name):
    check(value == want, f'{name}: got {value}, want {want}')


def geometry(*extra):
    return (*GEOMETRY, *extra)


def plan_cases(binary):
    _, fields = run(binary, 'plan', *GEOMETRY)
    expect(fields.get('first_block'), str(4_945_018), 'plan first_block')
    expect(fields.get('blocks'), str(STORE_BLOCKS), 'plan blocks')
    expect(fields.get('first_lba'), str(STORE_FIRST_LBA), 'plan first_lba')
    expect(fields.get('last_lba'), str(STORE_LAST_LBA), 'plan last_lba')
    expect(fields.get('usable'), str(5_733_499), 'plan usable blocks')
    check(STORE_BLOCKS * 4096 == 2_155_876_352, 'store size constant')

    refuses = [
        ('empty partition', (FIRST, FIRST, ROOT_BYTES, DISK, RESERVE, GUARD),
         '2'),
        ('zero root', (FIRST, LAST, 0, DISK, RESERVE, GUARD), '2'),
        ('zero disk', (FIRST, LAST, ROOT_BYTES, 0, RESERVE, GUARD), '2'),
        ('zero guard', (FIRST, LAST, ROOT_BYTES, DISK, RESERVE, 0), '2'),
        ('unaligned partition', (FIRST + 1, LAST, ROOT_BYTES, DISK,
                                 RESERVE, GUARD), '3'),
        ('unaligned root', (FIRST, LAST, ROOT_BYTES + 512, DISK,
                            RESERVE, GUARD), '3'),
        ('unaligned disk', (FIRST, LAST, ROOT_BYTES, DISK + 512,
                            RESERVE, GUARD), '3'),
        ('no usable block', (FIRST, FIRST + 6, ROOT_BYTES, DISK,
                             RESERVE, GUARD), '5'),
        ('store does not fit', (FIRST, FIRST + 64, ROOT_BYTES, DISK,
                                RESERVE, GUARD), '5'),
        ('overflowing partition', (0, 2**64 - 1, ROOT_BYTES, DISK,
                                   RESERVE, GUARD), '4'),
        ('huge disk does not fit', (FIRST, LAST, ROOT_BYTES, 2**64 - 4096,
                                    RESERVE, GUARD), '5'),
        ('huge reserve', (FIRST, LAST, ROOT_BYTES, DISK, 2**32 - 1,
                          GUARD), '5'),
    ]
    for name, args, reason in refuses:
        kind, fields = run(binary, 'plan', *args)
        expect(kind, 'deny', name)
        expect(fields.get('reason'), reason, name + ' reason')

    kind, _ = run(binary, 'extent', *geometry(0, 1, 1))
    expect(kind, 'ok', 'read-only survey')

    total = 16 + 4 + 35 + 8
    exact = (8, 8 + total * 8 - 1, 16 * 4096, 16 * 4096, 8, 4)
    kind, fields = run(binary, 'plan', *exact)
    expect(kind, 'ok', 'exact-fit plan')
    expect(fields.get('first_block'), '20', 'exact-fit first block')

    tight = (8, 8 + (total - 1) * 8 - 1, 16 * 4096, 16 * 4096, 8, 4)
    kind, fields = run(binary, 'plan', *tight)
    expect(kind, 'deny', 'one-block-short plan')
    expect(fields.get('reason'), '5', 'one-block-short reason')


def extent_cases(binary):
    kind, fields = run(binary, 'extent', *geometry(0, 1, 2))
    expect(kind, 'ok', 'extent first block')
    expect(fields.get('first'), str(STORE_FIRST_LBA), 'extent first lba')
    expect(fields.get('last'), str(STORE_FIRST_LBA + 7), 'extent first end')

    kind, fields = run(binary, 'extent', *geometry(STORE_BLOCKS - 1, 1, 2))
    expect(kind, 'ok', 'extent last block')
    expect(fields.get('first'), str(STORE_LAST_LBA - 7), 'extent last start')
    expect(fields.get('last'), str(STORE_LAST_LBA), 'extent last lba')

    kind, fields = run(binary, 'extent', *geometry(0, STORE_BLOCKS, 2))
    expect(kind, 'ok', 'extent whole store')
    expect(fields.get('last'), str(STORE_LAST_LBA), 'extent whole end')

    refuses = [
        ('closed store', geometry(0, 1, 0), '7'),
        ('unknown mode', geometry(0, 1, 3), '7'),
        ('zero count', geometry(0, 0, 2), '1'),
        ('past last block', geometry(STORE_BLOCKS, 1, 2), '8'),
        ('crosses end', geometry(STORE_BLOCKS - 1, 2, 2), '8'),
        ('huge relative', geometry(2**64 - 1, 1, 2), '8'),
        ('huge count', geometry(0, 2**32 - 1, 2), '8'),
    ]
    for name, args, reason in refuses:
        kind, fields = run(binary, 'extent', *args)
        expect(kind, 'deny', name)
        expect(fields.get('reason'), reason, name + ' reason')


def pages_cases(binary):
    result = subprocess.run([str(binary), 'pages', str(STORE_BLOCKS)],
                            text=True, capture_output=True)
    expect(result.stdout.strip(), f'ok pages={DISK // 4096}',
           'pages reference')
    for blocks, pages in ((5, 1), (7, 2),
                          (1 + 32 + 8192, 4096),
                          (1 + 34 + 8194, 4097)):
        result = subprocess.run([str(binary), 'pages', str(blocks)],
                                text=True, capture_output=True)
        expect(result.stdout.strip(), f'ok pages={pages}',
               f'pages {blocks}')
    for blocks in (0, 1, 2, 3, 4, 6, 8228, 2**64 - 1):
        result = subprocess.run([str(binary), 'pages', str(blocks)],
                                text=True, capture_output=True)
        expect(result.stdout.strip(), 'deny', f'pages invalid {blocks}')


def header_cases(binary):
    cases = (
        (0, 2, 0), (0, 3, 1),
        (0, 0, 0), (0, 4, 0),
        (1, 1, 1), (1, 2, 1), (1, 3, 0),
        (2, 1, 1), (2, 2, 0), (2, 3, 0),
        (3, 1, 1), (3, 2, 0), (3, 3, 0),
        (4, 1, 1), (4, 2, 0), (4, 3, 0),
        (5, 1, 1), (5, 2, 0), (5, 3, 0),
    )
    states = {0: 0, 1: 1, 2: 2, 3: 3, 4: 3, 5: 4}
    for kind, mode, allow in cases:
        result, fields = run(binary, 'header', kind, mode)
        expect(result, 'ok', f'header {kind}/{mode}')
        expect(fields.get('state'), str(states[kind]),
               f'header {kind}/{mode} state')
        expect(fields.get('allow'), str(allow),
               f'header {kind}/{mode} allow')


def sector_cases(binary):
    for name, args in (
            ('first sector', geometry(STORE_FIRST_LBA, 1, 2)),
            ('last sector', geometry(STORE_LAST_LBA, 1, 2)),
            ('last block', geometry(STORE_LAST_LBA - 7, 8, 2))):
        kind, _ = run(binary, 'sector', *args)
        expect(kind, 'ok', name)

    refuses = [
        ('before store', geometry(STORE_FIRST_LBA - 1, 1, 2), '8'),
        ('after store', geometry(STORE_LAST_LBA + 1, 1, 2), '8'),
        ('crosses end', geometry(STORE_LAST_LBA, 2, 2), '8'),
        ('closed store', geometry(STORE_FIRST_LBA, 1, 0), '7'),
        ('zero sectors', geometry(STORE_FIRST_LBA, 0, 2), '1'),
        ('sector overflow', geometry(2**64 - 1, 2, 2), '4'),
    ]
    for name, args, reason in refuses:
        kind, fields = run(binary, 'sector', *args)
        expect(kind, 'deny', name)
        expect(fields.get('reason'), reason, name + ' reason')


def reason_cases(binary):
    texts = ['ok', 'bad argument', 'geometry', 'alignment', 'overflow',
             'size', 'guard', 'not writable', 'out of range', 'unknown']
    for index, text in enumerate(texts):
        value = index if index < 9 else 99
        result = subprocess.run([str(binary), 'reason', str(value)],
                                text=True, capture_output=True)
        check(result.returncode == 0, f'reason {value}: exit')
        expect(result.stdout.strip(), text, f'reason {value}')


def sweep(binary):
    pages = 16
    blocks = 1 + 2 * ((pages * 16 + 4095) // 4096) + 2 * pages
    guard = 4
    reserve = 8
    first = 8
    total = pages + guard + blocks + reserve + 3
    last = first + total * 8 - 1
    args = (first, last, pages * 4096, pages * 4096, reserve, guard)
    _, head = run(binary, 'plan', *args)
    base = int(head['first_block'])
    for relative in (0, 1, blocks - 2, blocks - 1, blocks, blocks + 1):
        for count in (0, 1, 2, blocks - 1, blocks, blocks + 1):
            kind, fields = run(binary, 'extent', *args, relative, count, 2)
            inside = 0 < count and relative < blocks and \
                count <= blocks - relative
            if inside:
                expect(kind, 'ok', f'sweep {relative}/{count}')
                expect(fields.get('first'),
                       str(first + (base + relative) * 8), 'sweep first')
                expect(fields.get('last'),
                       str(first + (base + relative + count) * 8 - 1),
                       'sweep last')
            else:
                expect(kind, 'deny', f'sweep {relative}/{count}')
                reason = '1' if count == 0 else '8'
                expect(fields.get('reason'), reason,
                       f'sweep {relative}/{count} reason')


def policy():
    source = STORE.read_text()
    header = HEADER.read_text()
    forbidden = ['read32', 'write32', 'send_command', 'IOMalloc', 'IODelay',
                 'mmio', 'gta4l_emmc_read', 'gta4l_emmc_write']
    for token in forbidden:
        check(token not in source,
              f'policy: {STORE.name} must not contain {token}')
    for include in ('<stddef.h>', '<string.h>'):
        check(include in source, f'policy: missing {include}')
    check('<stdint.h>' in header, 'policy: header includes stdint')
    check('GTA4L_EMMC_STORE_H' in header, 'policy: header guard')
    check('#include <stdint.h>' in header, 'policy: header uses stdint')
    check('ROOT' not in source and 'cmd' not in source,
          'policy: no root or command constant')
    check('media_command' not in source, 'policy: no media command')
    check('guard_blocks' in source and 'reserve_blocks' in source,
          'policy: guard and reserve are enforced')
    adapter = ADAPTER.read_text()
    start = adapter.index('Gta4lEmmcBlock::discoverUserdata(')
    end = adapter.index('Gta4lEmmcBlock::storeVerifyGpt(', start)
    body = adapter[start:end]
    check('GTA4L_EMMC_BLOCK_USERDATA_NAME' in body,
          'policy: GPT gate finds userdata by name')
    check('gta4l_emmc_block_gpt_find_named' in body,
          'policy: GPT gate requires one named entry')
    check('gpt->last_usable' in body,
          'policy: GPT gate anchors userdata on the last usable sector')
    check('GTA4L_EMMC_BLOCK_USERDATA_BASE_BYTES' not in body,
          'policy: GPT gate must not compile the base in')
    check('GTA4L_EMMC_BLOCK_USERDATA_SIZE_BYTES' not in body,
          'policy: GPT gate must not compile the size in')
    check('return discoverUserdata();' in adapter,
          'policy: storeVerifyGpt must delegate to the live discovery')
    header = (ROOT / 'package' / 'Gta4lEmmcBlock.h').read_text()
    scratch = 0x03000000
    check(scratch % 8 == 0, 'policy: scratch page is 4 KiB aligned')
    check(FIRST <= scratch < STORE_FIRST_LBA,
          'policy: scratch page is in the userdata gap')
    check(scratch >= (FIRST * 512 + ROOT_BYTES) // 512,
          'policy: scratch page is beyond the padded root image')
    check('GTA4L_EMMC_SCRATCH_LBA 0x03000000u' in header,
          'policy: scratch LBA constant')
    check('gta4l_emmc_write_sector' in ADAPTER.read_text(),
          'policy: scratch uses the CMD24 transport')
    check('GTA4L-EMMC SCRATCH: rc=%u st=%u' in
          ADAPTER.read_text(),
          'policy: scratch reports stage and result')
    check('(GTA4L_EMMC_BLOCK_BYTES * 8u) / 4u' in adapter,
          'policy: scratch pattern covers all eight sectors')
    check('sok=' in adapter and 'flba=' in adapter,
          'policy: scratch reports confirmed sectors and the failed LBA')
    check('ph=%u fed=%u' in adapter,
          'policy: scratch reports the failed phase and buffer words')
    check('c13a=%u c13t=%u' in adapter and 't13a=%u t13t=%u' in adapter,
          'policy: scratch reports CMD13 attempts/timeouts and totals')
    check('(value > 3u)' in adapter,
          'policy: data-persist parses initialize and resume')
    check('(mode == 3u) ? 2u : mode' in adapter,
          'policy: resume maps to the RamBlock read-write path')
    check('gta4l_emmc_store_header_state(header,' in adapter and
          'GTA4L_EMMC_STORE_BLOCK_BYTES, pages' in adapter and
          'native_ram_block_seed_sha256' in adapter,
          'policy: storeOpen classifies the exact overlay header')
    check('header = (uint8_t *)IOMallocAligned(' in adapter and
          'IOFreeAligned(header,' in adapter and
          'uint8_t header[GTA4L_EMMC_STORE_BLOCK_BYTES]' not in adapter,
          'policy: storeOpen keeps the header off the kernel stack')
    check('gta4l_emmc_store_mode_allows(mode, headerState)' in adapter,
          'policy: storeOpen enforces the initialize/resume policy')
    check('reset not allowed' in adapter,
          'policy: resume refuses sheng-data-reset')
    core = (ROOT / 'package' / 'Gta4lEmmc.c').read_text()
    check('GTA4L_EMMC_PRESENT_BUFFER_WRITE_READY' in core,
          'policy: CMD24 waits for live buffer space')
    check(AUDIT.is_file(), 'policy: audit script exists')


MUTATIONS = [
    ('extent mode gate',
     'if ((mode != 1u) && (mode != 2u)) {\n\t\treturn gta4l_emmc_store_fail(reason,\n'
     '\t\t    GTA4L_EMMC_STORE_NOT_WRITABLE);\n\t}\n\tif (relative_block',
     'if (0) {\n\t\treturn gta4l_emmc_store_fail(reason,\n'
     '\t\t    GTA4L_EMMC_STORE_NOT_WRITABLE);\n\t}\n\tif (relative_block',
     ('extent', 0, 1, 0)),
    ('extent bounds', None, None, ('extent', STORE_BLOCKS, 1, 1)),
    ('sector end bound',
     '\tif (last > plan->last_lba) {\n\t\treturn gta4l_emmc_store_fail('
     'reason,\n\t\t    GTA4L_EMMC_STORE_OUT_OF_RANGE);\n\t}\n\treturn 1;\n}\n\n'
     'const char *',
     '\tif (0) {\n\t\treturn gta4l_emmc_store_fail('
     'reason,\n\t\t    GTA4L_EMMC_STORE_OUT_OF_RANGE);\n\t}\n\treturn 1;\n}\n\n'
     'const char *',
     ('sector', STORE_LAST_LBA + 1, 1, 1)),
    ('root alignment',
     '((geometry->root_image_bytes %\n\t    GTA4L_EMMC_STORE_BLOCK_BYTES) != 0u)',
     '0',
     ('plan', None)),
    ('pages exact window',
     '\t    (used != blocks)) {',
     '\t    (0)) {',
     ('pages', 8228)),
    ('size check',
     '\tif (needed > usable) {\n\t\treturn gta4l_emmc_store_fail(reason, GTA4L_EMMC_STORE_SIZE);',
     '\tif (0) {\n\t\treturn gta4l_emmc_store_fail(reason, GTA4L_EMMC_STORE_SIZE);',
     ('plan-small', None)),
    ('header init gate',
     '\tcase 2u:\n\t\treturn header_state == '
     'GTA4L_EMMC_STORE_HEADER_BLANK;',
     '\tcase 2u:\n\t\treturn 1;',
     ('header', 0, 2)),
    ('header resume gate',
     '\tcase 3u:\n\t\treturn header_state == '
     'GTA4L_EMMC_STORE_HEADER_VALID;',
     '\tcase 3u:\n\t\treturn 1;',
     ('header', 1, 3)),
    ('header crc',
     '\t    (gta4l_emmc_store_get32(block +\n'
     '\t    GTA4L_EMMC_STORE_HEADER_CRC_OFF) !=\n'
     '\t    gta4l_emmc_store_crc32(block,\n'
     '\t    GTA4L_EMMC_STORE_HEADER_CRC_BYTES))) {',
     '\t    0) {',
     ('header', 2, 3)),
    ('header pages',
     '\tif ((gta4l_emmc_store_get64(block +\n'
     '\t    GTA4L_EMMC_STORE_HEADER_PAGES_OFF) != pages) ||',
     '\tif (0 ||',
     ('header', 4, 3)),
    ('header seed',
     '\t    (memcmp(block + GTA4L_EMMC_STORE_HEADER_SEED_OFF, seed,\n'
     '\t    32u) != 0)) {',
     '\t    0) {',
     ('header', 3, 3)),
    ('header foreign',
     '\t\tfor (index = 0u; index < bytes; index++) {\n'
     '\t\t\tif (block[index] != 0u) {\n'
     '\t\t\t\treturn GTA4L_EMMC_STORE_HEADER_FOREIGN;\n'
     '\t\t\t}\n'
     '\t\t}\n'
     '\t\treturn GTA4L_EMMC_STORE_HEADER_BLANK;',
     '\t\treturn GTA4L_EMMC_STORE_HEADER_BLANK;',
     ('header', 5, 2)),
]


def mutation_cases(compiler, temp):
    original = STORE.read_text()
    for name, old, new, case in MUTATIONS:
        if name == 'extent bounds':
            start = original.index('\tif (relative_block >= plan->blocks) {')
            end = original.index('\t*first_lba = first;', start)
            body = ('\toffset = relative_block * 8u;\n'
                    '\trun = (uint64_t)block_count * 8u;\n'
                    '\tfirst = plan->first_lba + offset;\n'
                    '\tlast = first + run - 1u;\n')
            text = original[:start] + body + original[end:]
        else:
            check(original.count(old) == 1, f'mutation {name}: anchor count')
            if original.count(old) != 1:
                continue
            text = original.replace(old, new)
        mutated = temp / (name.replace(' ', '-') + '.c')
        mutated.write_text(text)
        binary = compile_harness(compiler, temp, mutated, relaxed=True)
        if case[0] == 'pages':
            args = ('pages', case[1])
        elif case[0] == 'header':
            args = ('header', case[1], case[2])
        elif case[0] == 'plan-small':
            args = ('plan', 8, 8 + 44 * 8 - 1, 16 * 4096, 16 * 4096, 8, 4)
        elif case[0] == 'plan':
            args = ('plan', FIRST, LAST, ROOT_BYTES + 512, DISK,
                    RESERVE, GUARD)
        else:
            args = (case[0], *GEOMETRY, *case[1:])
        kind, fields = run(binary, *args)
        if case[0] == 'header':
            expect(kind, 'ok', f'mutation {name} detected')
            expect(fields.get('allow'), '1', f'mutation {name} allow')
        elif name == 'size check':
            expect(kind, 'deny', f'mutation {name} detected')
            expect(fields.get('reason'), '6', f'mutation {name} reason')
        else:
            expect(kind, 'ok', f'mutation {name} detected')


def backend(temp):
    cxx = shutil.which('g++') or shutil.which('clang++')
    nm = shutil.which('nm')
    if cxx is None or nm is None:
        print('SKIP: no C++ compiler or nm; backend not compiled')
        return
    obj = temp / 'block-store.o'
    command = [cxx, '-std=c++17', '-Wall', '-Wextra', '-Werror',
               '-DGTA4L_EMMC_BLOCK_HOST_TEST', '-DXNU_NATIVE_RAM_BLOCK=1',
               '-DXNU_OWNER_ROOT_AUDIT=1', '-I', str(ROOT / 'package'),
               '-I', str(SIM), '-c', str(ADAPTER), '-o', str(obj)]
    built = subprocess.run(command, text=True, capture_output=True)
    check(built.returncode == 0,
          'backend compile: ' + built.stderr[-300:])
    if built.returncode != 0:
        return
    defined = subprocess.run([nm, '--defined-only', '-C', str(obj)],
                             text=True, capture_output=True).stdout
    for name in ('native_ufs_store_mode', 'native_ufs_store_open',
                 'native_ufs_store_read', 'native_ufs_store_write',
                 'native_ufs_store_sync', 'native_ufs_store_gpt_check',
                 'Gta4lEmmcBlock::storeWrite'):
        check(name in defined, f'backend symbol {name}')
    undefined = subprocess.run([nm, '-u', '-C', str(obj)], text=True,
                               capture_output=True).stdout
    check('gta4l_emmc_write_sector' in undefined,
          'backend calls the CMD24 transport')
    check('gta4l_emmc_read_ext_csd' in undefined,
          'backend reads EXT_CSD for the cache gate')


def owner_handshake(temp):
    """Run the store-owner scenario with the persistent store compiled in.

    The default adapter harness does not enable XNU_NATIVE_RAM_BLOCK. This
    build adds the real store layout code and host link stubs for controller
    paths the scenario never reaches.
    """
    gcc = shutil.which('cc') or shutil.which('clang')
    cxx = shutil.which('g++') or shutil.which('clang++')
    if gcc is None or cxx is None:
        print('SKIP: no host C/C++ compiler; store-owner handshake not run')
        return
    policy = ROOT / 'package' / 'Gta4lEmmcBlock.c'
    core = ROOT / 'package' / 'Gta4lEmmcBlockCore.c'
    support = SIM / 'adapter_support.cpp'
    harness = SIM / 'adapter_harness.cpp'
    stubs = SIM / 'store_owner_link_stubs.cpp'
    common = ['-std=c11', '-Wall', '-Wextra', '-Werror',
              '-DGTA4L_EMMC_BLOCK_HOST_TEST', '-I', str(ROOT / 'package')]
    objects = []
    for source in (policy, core, STORE, RING):
        target = temp / (source.stem + '-owner.o')
        built = subprocess.run([gcc] + common + ['-c', str(source), '-o',
                               str(target)], text=True, capture_output=True)
        check(built.returncode == 0,
              'store-owner compile (' + source.name + '): ' +
              built.stderr[-300:])
        if built.returncode != 0:
            return
        objects.append(str(target))
    cxx_common = ['-std=c++17', '-Wall', '-Wextra', '-Werror',
                  '-DGTA4L_EMMC_BLOCK_HOST_TEST',
                  '-DXNU_NATIVE_RAM_BLOCK=1', '-DXNU_OWNER_ROOT_AUDIT=1',
                  '-I', str(ROOT / 'package'), '-I', str(SIM)]
    for source in (support, harness, stubs):
        target = temp / (source.stem + '-owner.o')
        built = subprocess.run([cxx] + cxx_common + ['-c', str(source), '-o',
                               str(target)], text=True, capture_output=True)
        check(built.returncode == 0,
              'store-owner compile (' + source.name + '): ' +
              built.stderr[-300:])
        if built.returncode != 0:
            return
        objects.append(str(target))
    binary = temp / 'store-owner-test'
    linked = subprocess.run([cxx] + objects + ['-o', str(binary)],
                            text=True, capture_output=True)
    check(linked.returncode == 0,
          'store-owner link: ' + linked.stderr[-300:])
    if linked.returncode != 0:
        return
    for scenario in ('store-owner-handshake', 'store-adma-write',
                     'store-stats-freeze', 'store-stats-records'):
        result = subprocess.run([str(binary), scenario],
                                text=True, capture_output=True)
        check(result.returncode == 0,
              scenario + ': ' + result.stdout + result.stderr)

    adapter = ADAPTER.read_text()
    start = adapter.index('gta4l_stats_run(void)')
    freeze = adapter.index('gta4l_stats_freeze();', start)
    sample = adapter.index('gta4l_stats_sample(g_stats_deadline_s);', start)
    header = adapter.index('rk=%llu lk=%u', start)
    check(freeze < sample < header,
          'stats must freeze before the final sample and header')


def audit_cases(temp):
    report = {
        'manifest_version': 2,
        'image_bytes': ROOT_BYTES,
        'userdata_bytes': PARTITION,
        'windows': [
            {'name': 'OS', 'offset': 1_048_576, 'size': 6_077_580_800},
            {'name': 'SystemOS', 'offset': 6_079_643_648,
             'size': 3_303_014_400},
        ],
        'objects': [
            {'name': 'OS.vroot', 'offset': 9_382_658_048,
             'size': 47_481_120},
            {'name': 'SystemOS.vroot', 'offset': 9_430_142_976,
             'size': 25_804_800},
        ],
    }
    report_path = temp / 'userdata-root.json'
    report_path.write_text(json.dumps(report))
    result = subprocess.run(
        [sys.executable, '-B', str(AUDIT), '--board', str(BOARD),
         '--report', str(report_path), '--json'],
        text=True, capture_output=True)
    check(result.returncode == 0,
          'audit reference report: ' + result.stdout + result.stderr)
    if result.returncode == 0:
        data = json.loads(result.stdout)
        expect(data['authorizes_media_writes'], False, 'audit no writes')
        expect(data['blocks'], STORE_BLOCKS, 'audit store blocks')
        expect(data['first_lba'], STORE_FIRST_LBA, 'audit store first')
        expect(data['last_lba'], STORE_LAST_LBA, 'audit store last')
        expect(data['partition_bytes'], PARTITION, 'audit partition bytes')

    broken = [
        ('capacity', {'userdata_bytes': 31_268_536_320}, 'userdata_bytes'),
        ('entry', {'objects': [{'name': 'OS.vroot', 'offset': ROOT_BYTES,
                                'size': 4096},
                               {'name': 'SystemOS.vroot',
                                'offset': 9_430_142_976,
                                'size': 25_804_800}]}, 'outside'),
        ('version', {'manifest_version': 1}, 'manifest_version'),
        ('image', {'image_bytes': 21_474_836_480}, 'needs'),
    ]
    for name, change, needle in broken:
        candidate = dict(report)
        candidate.update(change)
        path = temp / ('broken-' + name + '.json')
        path.write_text(json.dumps(candidate))
        result = subprocess.run(
            [sys.executable, '-B', str(AUDIT), '--board', str(BOARD),
             '--report', str(path), '--json'],
            text=True, capture_output=True)
        check(result.returncode != 0, f'audit {name}: must fail')
        check(needle in (result.stdout + result.stderr),
              f'audit {name}: missing {needle!r}')

    result = subprocess.run(
        [sys.executable, '-B', str(AUDIT), '--board', str(BOARD)],
        text=True, capture_output=True)
    check(result.returncode != 0, 'audit without image must fail')


def main():
    compiler = shutil.which('cc') or shutil.which('clang')
    if compiler is None:
        print('FAIL: no host C compiler')
        return 1
    policy()
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)
        binary = compile_harness(compiler, temp)
        plan_cases(binary)
        extent_cases(binary)
        sector_cases(binary)
        reason_cases(binary)
        pages_cases(binary)
        header_cases(binary)
        sweep(binary)
        mutation_cases(compiler, temp)
        backend(temp)
        owner_handshake(temp)
        audit_cases(temp)
    if FAILURES:
        for failure in FAILURES:
            print('FAIL: ' + failure)
        return 1
    print('PASS: store policy, boundaries, owner handshake, backend and '
          'layout audit')
    return 0


if __name__ == '__main__':
    sys.exit(main())
