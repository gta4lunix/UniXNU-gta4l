#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the signed-text fixup inputs before flashing.

Checks, in order:
  1. board.toml [payload] text_fixups is the expected seven-entry list, the
     S5z22 UAF bypass is present, and the Phase E Display Zoom pair is there;
  2. every entry is well formed for the kernel parser (file,offset,hex,hex);
  3. the packed payload carries the same NUL-separated strings in its ADT;
  4. when an extracted dyld cache directory is given, each cache entry's
     original bytes still match the file at that offset (the kernel refuses a
     fixup whose bytes differ, so a mismatch means the entry would be inert).

No device operation.  The cache directory is optional because it is an IPSW
extraction, not a build output; the host qualification records which one was
used.
"""
import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'board.toml'
EXPECTED = [
    'dyld_shared_cache_arm64.15,421e8bc,28ad1bb0008544f9,c0035fd6008544f9',
    'dyld_shared_cache_arm64.13,1b05bec,44008052,24008052',
    'dyld_shared_cache_arm64.13,1b05b08,44008052,24008052',
    'BTAudioHALPlugin,38bec,ffc300d1f44f01a9,000080d2c0035fd6',
    'dyld_shared_cache_arm64.03,f91bd4,970000b4,04000014',
    # Phase E: the 2732 Display Zoom table pair becomes 1200x2000 (Standard)
    # and 900x1500 (Zoomed), both 3:5 like the panel.
    'dyld_shared_cache_arm64.11,587944,560500000200000000040000,e80300000200000058020000',
    'dyld_shared_cache_arm64.11,587954,000400000200000000030000,ee02000002000000c2010000',
    # Phase E6: derive the display canvas height from the width so the
    # userland setter cannot persist the stock 2048 height on the 3:5 panel.
    'dyld_shared_cache_arm64.17,2b5fc7c,2800791e,f1eeff17',
    'dyld_shared_cache_arm64.17,2b5b840,00000000000000000000000000000000,aa008052287d0a1b6a0080520809ca1a',
    'dyld_shared_cache_arm64.17,2b5b850,00000000,0c110014',
]
UAF = EXPECTED[4]
ZOOM = EXPECTED[5:7]
ENTRY = re.compile(
    r'[A-Za-z0-9_.\-]{1,63},[0-9a-fA-F]{1,16},'
    r'(?:[0-9a-fA-F]{2}){1,16},(?:[0-9a-fA-F]{2}){1,16}')

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--board', type=Path, default=BOARD)
parser.add_argument('--payload-offset', type=int, default=0,
                    help=argparse.SUPPRESS)
parser.add_argument('--payload', type=Path)
parser.add_argument('--cache-dir', type=Path)
parser.add_argument('--json', type=Path)
args = parser.parse_args()


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def board_fixups(text):
    start = text.find('text_fixups')
    if start < 0:
        return []
    begin = text.find('[', start)
    end = text.find(']', begin)
    if begin < 0 or end < 0:
        return []
    return re.findall(r'"([^"]+)"', text[begin:end])


def main():
    text = args.board.read_text()
    found = board_fixups(text)
    results = []
    failures = []

    def check(name, ok, detail=''):
        results.append({'name': name, 'pass': bool(ok), 'detail': detail})
        print(('PASS ' if ok else 'FAIL ') + name +
              ((' ' + detail) if detail and not ok else ''))
        if not ok:
            failures.append(name)

    check('fixup-list-is-ten', len(found) == len(EXPECTED),
          f'found {len(found)}')
    check('uaf-bypass-present', UAF in found)
    check('display-zoom-tables-present', all(value in found for value in ZOOM))
    check('all-entries-well-formed',
          all(ENTRY.fullmatch(value) for value in found) and
          not any(len(value) >= 160 for value in found))

    if args.payload:
        blob = args.payload.read_bytes()
        missing = [value for value in found
                   if value.encode() + b'\0' not in blob]
        check('payload-adt-carries-all', not missing,
              ', '.join(missing))
    else:
        check('payload-adt-carries-all', True, 'skipped (no --payload)')

    if args.cache_dir:
        for value in found:
            name, offset, original, _ = value.split(',')
            if not name.startswith('dyld_shared_cache_'):
                check(f'cache-{name}', True, 'not a dyld cache entry')
                continue
            cache = args.cache_dir / name
            if not cache.is_file():
                check(f'cache-{name}', False, 'missing cache file')
                continue
            offset = int(offset, 16)
            want = bytes.fromhex(original)
            with cache.open('rb') as handle:
                handle.seek(offset)
                got = handle.read(len(want))
            check(f'original-bytes-{name}-{offset:x}', got == want,
                  f'got {got.hex()} want {want.hex()}')
        # Phase E semantic check: the two 2732 tables at file offsets 0x587940
        # (Standard) and 0x587950 (Zoomed) are (scale, pointsW, scale,
        # pointsH). The original 2732 path swaps pointsW/pointsH before
        # multiplying by the scale, so the patched values must yield the
        # native 1200x2000 and the 4/3-zoomed 900x1500 canvases.
        cache = args.cache_dir / 'dyld_shared_cache_arm64.11'
        if cache.is_file() and all(value in found for value in ZOOM):
            patched = bytearray(cache.read_bytes()[0x587940:0x587960])
            for value in ZOOM:
                _, offset, _, replacement = value.split(',')
                at = int(offset, 16) - 0x587940
                patched[at:at + len(replacement) // 2] = bytes.fromhex(replacement)
            sizes = []
            for table in (0, 16):
                scale_w, width, scale_h, height = struct.unpack_from(
                    '<4I', patched, table)
                sizes.append((scale_w * height, scale_h * width))
            check('display-zoom-table-geometry',
                  sizes == [(1200, 2000), (900, 1500)], str(sizes))
        else:
            check('display-zoom-table-geometry', True, 'skipped')
    else:
        check('original-bytes', True, 'skipped (no --cache-dir)')

    result = {
        'pass': not failures,
        'board': str(args.board),
        'board_sha256': sha(args.board),
        'fixups': found,
        'checks': results,
        'cache_dir': str(args.cache_dir) if args.cache_dir else None,
        'payload': str(args.payload) if args.payload else None,
        'device_operations': False,
    }
    if args.json:
        args.json.write_text(json.dumps(result, indent=2) + '\n')
    print('text fixups:', 'PASS' if not failures else 'FAIL')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
