#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only checks for the gta4l eMMC log-window policy and codecs.

The test compiles package/Gta4lLogRing.c against a command-line harness,
checks the window plan against the reference userdata geometry, sweeps the
ring chunk arithmetic, round-trips the header and data-block codecs, builds
a synthetic 16 MiB window and requires scripts/decode-gta4l-log.py to
reproduce the text and report the hole and the torn block. It then compiles
source mutations that remove one check each and requires the corresponding
case to flip. It never touches a device, IOKit, MMIO or a real image.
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
RING = ROOT / 'package' / 'Gta4lLogRing.c'
HEADER = ROOT / 'package' / 'Gta4lLogRing.h'
HARNESS = ROOT / 'scripts' / 'sim-gta4l-log-ring' / 'harness.c'
DECODER = ROOT / 'scripts' / 'decode-gta4l-log.py'

FIRST = 0xE7FC00
LAST = 0x3A3DFDE
ROOT_BYTES = 9_455_947_776
RESERVE = 262_144
GUARD = 1_024
WINDOW = 4096
USABLE = 5_733_499
FIRST_BLOCK = 5_729_403
FIRST_LBA = 61_038_552
LAST_LBA = 61_071_319

GEOMETRY = (FIRST, LAST, ROOT_BYTES, RESERVE, GUARD)
FAILURES = []


def check(condition, message):
    if not condition:
        FAILURES.append(message)


def compile_harness(compiler, temp, source=RING, relaxed=False):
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
    if line == 'none':
        return ('none', {})
    raise SystemExit(f'harness {args}: unexpected output {line!r}')


def expect(value, want, name):
    check(value == want, f'{name}: got {value}, want {want}')


def plan_cases(binary):
    _, fields = run(binary, 'plan', *GEOMETRY)
    expect(fields.get('usable'), str(USABLE), 'plan usable')
    expect(fields.get('first_block'), str(FIRST_BLOCK), 'plan first_block')
    expect(fields.get('window'), str(WINDOW), 'plan window')
    expect(fields.get('first_lba'), str(FIRST_LBA), 'plan first_lba')
    expect(fields.get('last_lba'), str(LAST_LBA), 'plan last_lba')
    check(FIRST_LBA + WINDOW * 8 - 1 == LAST_LBA, 'plan window size')
    check(LAST == LAST_LBA + 7, 'plan leaves the partial tail')

    refuses = [
        ('one-sector partition', (FIRST, FIRST, ROOT_BYTES, RESERVE,
                                  GUARD), '2'),
        ('zero root', (FIRST, LAST, 0, RESERVE, GUARD), '2'),
        ('zero reserve', (FIRST, LAST, ROOT_BYTES, 0, GUARD), '2'),
        ('zero guard', (FIRST, LAST, ROOT_BYTES, RESERVE, 0), '2'),
        ('unaligned partition', (FIRST + 1, LAST, ROOT_BYTES, RESERVE,
                                 GUARD), '3'),
        ('unaligned root', (FIRST, LAST, ROOT_BYTES + 512, RESERVE,
                            GUARD), '3'),
        ('window exceeds reserve', (FIRST, LAST, ROOT_BYTES, WINDOW - 1,
                                    GUARD), '5'),
        ('reserve exceeds usable', (FIRST, LAST, ROOT_BYTES, 2**32 - 1,
                                    GUARD), '5'),
        ('tiny partition', (FIRST, FIRST + 7, ROOT_BYTES, RESERVE,
                            GUARD), '5'),
        ('root reaches the window', (FIRST, LAST,
                                     (FIRST_BLOCK + 1) * 4096, RESERVE,
                                     GUARD), '6'),
        ('overflowing partition', (FIRST, 2**64 - 1, ROOT_BYTES,
                                   RESERVE, GUARD), '4'),
    ]
    for name, args, reason in refuses:
        kind, fields = run(binary, 'plan', *args)
        expect(kind, 'deny', name)
        expect(fields.get('reason'), reason, name + ' reason')


def sector_cases(binary):
    for name, lba, sectors in (
            ('first sector', FIRST_LBA, 1),
            ('last sector', LAST_LBA, 1),
            ('first block', FIRST_LBA, 8),
            ('last block', LAST_LBA - 7, 8)):
        kind, _ = run(binary, 'sector', *GEOMETRY, lba, sectors)
        expect(kind, 'ok', name)

    refuses = [
        ('before window', FIRST_LBA - 1, 1, '8'),
        ('after window', LAST_LBA + 1, 1, '8'),
        ('crosses end', LAST_LBA, 2, '8'),
        ('zero sectors', FIRST_LBA, 0, '1'),
        ('sector overflow', 2**64 - 1, 2, '4'),
        ('huge sector count', FIRST_LBA, 2**32 - 1, '8'),
    ]
    for name, lba, sectors, reason in refuses:
        kind, fields = run(binary, 'sector', *GEOMETRY, lba, sectors)
        expect(kind, 'deny', name)
        expect(fields.get('reason'), reason, name + ' reason')


def chunk_cases(binary):
    cases = [
        ((100, 10, 10, 32), ('none', {})),
        ((100, 10, 20, 32), ('ok', {'offset': '10', 'bytes': '10'})),
        ((100, 95, 5, 32), ('ok', {'offset': '95', 'bytes': '5'})),
        ((100, 95, 10, 32), ('ok', {'offset': '95', 'bytes': '5'})),
        ((100, 0, 99, 10), ('ok', {'offset': '0', 'bytes': '10'})),
        ((100, 90, 5, 4096), ('ok', {'offset': '90', 'bytes': '10'})),
        ((100, 99, 0, 32), ('ok', {'offset': '99', 'bytes': '1'})),
        ((0, 0, 0, 32), ('none', {})),
        ((100, 0, 5, 0), ('none', {})),
        ((100, 100, 5, 32), ('none', {})),
        ((100, 0, 100, 32), ('none', {})),
    ]
    for args, (kind_want, fields_want) in cases:
        kind, fields = run(binary, 'chunk', *args)
        expect(kind, kind_want, f'chunk {args}')
        for key, want in fields_want.items():
            expect(fields.get(key), want, f'chunk {args} {key}')


def text_start_cases(binary):
    cases = [
        ((16, 4, 2), '3'),
        ((16, 4, 15), '0'),
        ((16, 0, 0), '1'),
        ((16, 4, 0xFFFFFFFF), '4'),
        ((16, 4, 3), '4'),
        ((16, 4, 15), '0'),
        ((64, 63, 62), '63'),
    ]
    for args, want in cases:
        kind, fields = run(binary, 'text-start', *args)
        expect(kind, 'ok', f'text-start {args}')
        expect(fields.get('start'), want, f'text-start {args}')


def header_cases(binary, temp):
    kind, fields = run(binary, 'header', 1, 0x3A00000, 0)
    expect(kind, 'ok', 'header generation 1')
    expect(fields.get('slot'), '1', 'header odd generation slot')
    expect(fields.get('generation'), '1', 'header generation')
    expect(fields.get('first_lba'), str(0x3A00000), 'header lba')

    kind, fields = run(binary, 'header', 2, 0x3A00000, 9)
    expect(fields.get('slot'), '0', 'header even generation slot')
    expect(fields.get('seq'), '9', 'header seq')

    kind, _ = run(binary, 'header', 0, 0x3A00000, 0)
    expect(kind, 'deny', 'header blank generation refused')

    kind, fields = run(binary, 'newest', 1, 2)
    expect(kind, 'ok', 'newest')
    expect(fields.get('generation'), '2', 'newest picks higher')
    expect(fields.get('slot'), '1', 'newest slot')

    kind, _ = run(binary, 'newest', 0, 0)
    expect(kind, 'none', 'newest with two blanks')

    window = temp / 'window'
    window.mkdir()
    kind, _ = run(binary, 'window', window, 7)
    expect(kind, 'ok', 'window build')
    data = bytearray((window / 'log.bin').read_bytes())
    kind, _ = run(binary, 'header-file', window / 'log.bin', 1)
    expect(kind, 'ok', 'header-file valid')
    data[4096 + 20] ^= 0x40
    (window / 'bad-header.bin').write_bytes(data)
    kind, _ = run(binary, 'header-file', window / 'bad-header.bin', 1)
    expect(kind, 'deny', 'header-file crc mutation refused')
    # A corrupted newest header falls back to the older valid slot.
    older = bytearray(data)
    older[4096:8192] = bytes(4096)
    (window / 'one-header.bin').write_bytes(older)
    kind, _ = run(binary, 'header-file', window / 'one-header.bin', 1)
    expect(kind, 'deny', 'one-header: corrupted slot refused')
    kind, fields = run(binary, 'newest', 1, 0)
    expect(fields.get('generation'), '1', 'newest survives one blank')


def block_cases(binary, temp):
    kind, fields = run(binary, 'block', 1, 0, 512, 16)
    expect(kind, 'ok', 'block roundtrip')
    expect(fields.get('seq'), '0', 'block seq')
    expect(fields.get('offset'), '512', 'block offset')
    expect(fields.get('bytes'), '16', 'block bytes')

    kind, fields = run(binary, 'block', 1, 0, 0, 4064)
    expect(kind, 'ok', 'block maximum payload')

    kind, _ = run(binary, 'block', 1, 0, 0, 4065)
    expect(kind, 'deny', 'block oversize payload refused')
    kind, _ = run(binary, 'block', 0, 0, 0, 16)
    expect(kind, 'deny', 'block blank generation refused')

    for seq, want in ((0, 2), (4093, 4095), (4094, 2), (4095, 3)):
        kind, fields = run(binary, 'slot', seq)
        expect(kind, 'ok', f'slot {seq}')
        expect(fields.get('slot'), str(want), f'slot {seq}')

    window = temp / 'window'
    data = bytearray((window / 'log.bin').read_bytes())
    kind, _ = run(binary, 'block-file', window / 'log.bin', 2)
    expect(kind, 'ok', 'block-file valid')
    kind, _ = run(binary, 'block-file', window / 'log.bin', 7)
    expect(kind, 'deny', 'block-file torn refused')


def decode_cases(binary, temp):
    window = temp / 'window'
    result = subprocess.run([sys.executable, str(DECODER),
                             str(window / 'log.bin')],
                            text=True, capture_output=True)
    check(result.returncode == 0, 'decoder: ' + result.stderr[-300:])
    summary = (window / 'log.json').read_text()
    text = (window / 'log.log').read_text()
    for needle in ('"generation": 7', '"header_seq": 52', '"blocks": 6',
                   '"missing_count": 2', '"torn_blocks": 1',
                   '"first_seq": 0', '"last_seq": 7'):
        check(needle in summary, f'decoder summary: {needle}')
    for seq in (0, 1, 2, 4, 6, 7):
        check(f'gta4l log block {seq}\n' in text,
              f'decoder text block {seq}')
    for seq in (3, 5):
        check(f'gta4l log block {seq}\n' not in text,
              f'decoder text skips block {seq}')

    # A corrupt block from an older generation is stale, not torn for this
    # boot: flip seq 0's generation to 6 and break its CRC.
    older = bytearray((window / 'log.bin').read_bytes())
    offset = (2 + 0) * 4096
    older[offset + 8:offset + 12] = (6).to_bytes(4, 'little')
    older[offset + 32] ^= 0x01
    (window / 'older.bin').write_bytes(older)
    result = subprocess.run([sys.executable, str(DECODER),
                             str(window / 'older.bin')],
                            text=True, capture_output=True)
    check(result.returncode == 0, 'decoder older generation: ' +
          result.stderr[-300:])
    older_summary = json.loads((window / 'older.json').read_text())
    check(older_summary['blocks'] == 5, 'older block filtered')
    check(older_summary['torn_blocks'] == 1,
          'older corrupt block is not torn')

    blank = bytearray(4096 * 4096)
    (temp / 'blank.bin').write_bytes(blank)
    result = subprocess.run([sys.executable, str(DECODER),
                             str(temp / 'blank.bin')],
                            text=True, capture_output=True)
    check(result.returncode != 0, 'decoder refuses a blank window')

    short = temp / 'short.bin'
    short.write_bytes(bytes(4096))
    result = subprocess.run([sys.executable, str(DECODER), str(short)],
                            text=True, capture_output=True)
    check(result.returncode != 0, 'decoder refuses a short window')


def constants():
    header = HEADER.read_text()
    wanted = {
        'GTA4L_LOG_BLOCK_BYTES': 4096,
        'GTA4L_LOG_WINDOW_BLOCKS': 4096,
        'GTA4L_LOG_HEADER_BLOCKS': 2,
        'GTA4L_LOG_HEADER_BYTES': 64,
        'GTA4L_LOG_BLOCK_HEADER_BYTES': 32,
    }
    for name, value in wanted.items():
        match = re.search(rf'#define {name} {value}u', header)
        check(match is not None, f'constant {name}={value}')
    decoder = DECODER.read_text()
    check('BLOCK_BYTES = 4096' in decoder, 'decoder block size')
    check('WINDOW_BLOCKS = 4096' in decoder, 'decoder window blocks')
    check('HEADER_BLOCKS = 2' in decoder, 'decoder header blocks')
    check('BLOCK_HEADER_BYTES = 32' in decoder, 'decoder block header')
    check('HEADER_MAGIC = 0x484C3447' in decoder, 'decoder header magic')
    check('BLOCK_MAGIC = 0x424C3447' in decoder, 'decoder block magic')

    # The storage.md header table must match the C defines; the decoder bug
    # this test caught (seq at 12 instead of 32) started as a doc/code drift.
    storage = (ROOT / 'docs' / 'storage.md').read_text()
    section = storage.split('Header slot (little-endian', 1)[1].split(
        'Data block (little-endian', 1)[0]
    rows = re.findall(r'\| `0x([0-9A-F]{2})` \| `u(?:16|32|64)` (.+?) \|', section)
    doc = {label.strip(): int(offset, 16) for offset, label in rows}
    want = {
        'generation': 8,
        'window first LBA': 16,
        'window blocks `4096`': 24,
        'data blocks `4094`': 28,
        'sequence hint (currently `0`)': 32,
        'block bytes `4096`': 36,
        'payload bytes `4064`': 40,
        'CRC32 over `0x00..0x3B`': 60,
    }
    for label, offset in want.items():
        check(doc.get(label) == offset,
              f'storage.md {label} at 0x{offset:02x}, got {doc.get(label)}')


def backend(compiler, temp):
    obj = temp / 'ring.o'
    built = subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-I', str(ROOT / 'package'), '-c',
                            str(RING), '-o', str(obj)],
                           text=True, capture_output=True)
    check(built.returncode == 0, 'backend compile: ' + built.stderr[-300:])
    if built.returncode != 0:
        return
    nm = shutil.which('nm')
    if nm is None:
        print('SKIP: no nm; symbol check not run')
        return
    defined = subprocess.run([nm, '--defined-only', str(obj)],
                             text=True, capture_output=True).stdout
    for symbol in ('gta4l_log_plan_build', 'gta4l_log_sector',
                   'gta4l_log_chunk_next', 'gta4l_log_text_start',
                   'gta4l_log_header_encode', 'gta4l_log_block_decode'):
        check(symbol in defined, f'backend symbol {symbol}')
    undefined = subprocess.run([nm, '--undefined-only', str(obj)],
                               text=True, capture_output=True).stdout
    for banned in ('read', 'write', 'IORead', 'IOWrite'):
        check(banned not in undefined.split(),
              f'backend has no I/O symbol {banned}')


MUTATIONS = [
    ('plan reserve check',
     '(((uint64_t)geometry->reserve_blocks > usable) ||\n'
     '\t    (window > (uint64_t)geometry->reserve_blocks) ||\n'
     '\t    (window > usable)) {',
     '(((uint64_t)geometry->reserve_blocks > usable) ||\n'
     '\t    0 ||\n'
     '\t    (window > usable)) {',
     ('plan', FIRST, LAST, ROOT_BYTES, WINDOW - 1, GUARD), 'ok'),
    ('plan guard check',
     '\tif (first_block < needed) {',
     '\tif (0) {',
     ('plan', FIRST, LAST, (FIRST_BLOCK + 1) * 4096, RESERVE, GUARD),
     'ok'),
    ('sector end bound',
     '\tif (last > plan->last_lba) {\n'
     '\t\treturn gta4l_log_fail(reason, GTA4L_LOG_OUT_OF_RANGE);\n'
     '\t}\n\treturn 1;',
     '\tif (0) {\n'
     '\t\treturn gta4l_log_fail(reason, GTA4L_LOG_OUT_OF_RANGE);\n'
     '\t}\n\treturn 1;',
     ('sector', *GEOMETRY, LAST_LBA + 1, 1), 'ok'),
    ('header crc',
     '\t    (gta4l_log_get32(block + GTA4L_LOG_HEADER_CRC_OFF) !=\n'
     '\t    gta4l_log_crc32(block, GTA4L_LOG_HEADER_CRC_BYTES))) {',
     '\t    0) {',
     ('header-file', None, 1), 'ok'),
    ('block crc',
     '\tif (gta4l_log_get32(block + GTA4L_LOG_BLOCK_SLOT_CRC) !=\n'
     '\t    gta4l_log_crc32(block + GTA4L_LOG_BLOCK_HEADER_BYTES, '
     'bytes)) {\n\t\treturn 0;\n\t}',
     '\tif (0) {\n\t\treturn 0;\n\t}',
     ('block-file', None, 7), 'ok'),
]


def mutation_cases(compiler, temp):
    original = RING.read_text()
    window = temp / 'window'
    for name, old, new, case, want in MUTATIONS:
        check(original.count(old) == 1, f'mutation {name}: anchor count')
        if original.count(old) != 1:
            continue
        mutated = temp / (name.replace(' ', '-') + '.c')
        mutated.write_text(original.replace(old, new))
        binary = compile_harness(compiler, temp, mutated, relaxed=True)
        args = list(case)
        if case[0] == 'header-file':
            args[1] = window / 'bad-header.bin'
        elif case[0] == 'block-file':
            args[1] = window / 'log.bin'
        kind, fields = run(binary, *args)
        expect(kind, want, f'mutation {name} detected')
        if want == 'ok' and fields.get('first_lba') is not None:
            pass


def main():
    compiler = shutil.which('clang') or shutil.which('cc')
    if compiler is None:
        raise SystemExit('no C compiler')
    temp = Path(tempfile.mkdtemp(prefix='gta4l-log-ring-'))
    try:
        binary = compile_harness(compiler, temp)
        plan_cases(binary)
        sector_cases(binary)
        chunk_cases(binary)
        text_start_cases(binary)
        header_cases(binary, temp)
        block_cases(binary, temp)
        decode_cases(binary, temp)
        constants()
        backend(compiler, temp)
        mutation_cases(compiler, temp)
    finally:
        shutil.rmtree(temp)

    if FAILURES:
        print(f'FAIL: {len(FAILURES)} check(s)')
        for failure in FAILURES:
            print('  ' + failure)
        return 1
    print('ok: log-window plan, ring, codecs, decoder and mutations pass')
    return 0


if __name__ == '__main__':
    sys.exit(main())
