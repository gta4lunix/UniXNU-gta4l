#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only host inventory of gta4l WCN3990 firmware files.

Pass one or more already-extracted directories or files. The script only opens
regular files read-only, hashes WLAN/modem-related names and prints one
deterministic line per file. It never mounts a partition, extracts an image,
writes a file or touches a device.

Known SM-T505N stock pins from docs/wifi-w0-audit.md are reported as PINNED,
UNPINNED or MISMATCH; --require-known also fails if a pin is missing.
"""
import argparse
import hashlib
import sys
from pathlib import Path

KNOWN = {
    'wlanmdsp.mbn': (3834560,
        'aa262bdc483997a0865041e191220e28de770ae07b9af15e491458c8acc8649d'),
    'bdwlan.bin': (26328,
        'a18a7fce954ca5b4e7758a4853844d1bdc48e9dbec793c54356e4667c44834e8'),
    'modemuw.jsn': (713,
        'e75d94b61df3e86c5b3f7a976d93f726cb85f2b897a8ea80a0924b9bb9c1a3bf'),
}
PREFIXES = (
    'wlanmdsp', 'bdwlan', 'bdwlant', 'bdwlanu', 'modem.mdt', 'modem.b',
    'modemuw', 'regdb', 'board-2', 'bdf',
)


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def wanted(name):
    lower = name.lower()
    return any(lower.startswith(prefix) for prefix in PREFIXES)


def collect(paths):
    found = []
    for given in paths:
        path = Path(given)
        if path.is_dir():
            files = sorted((p for p in path.rglob('*')
                            if p.is_file() and wanted(p.name)),
                           key=lambda p: str(p.relative_to(path)).lower())
            found.extend((str(p.relative_to(path)), p) for p in files)
        elif path.is_file():
            if wanted(path.name):
                found.append((path.name, path))
        else:
            raise SystemExit(f'not found: {given}')
    return sorted(found, key=lambda item: (item[0].lower(), item[0]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths', nargs='+',
                        help='extracted directory or firmware file')
    parser.add_argument('--require-known', action='store_true',
                        help='fail unless all three pinned files match')
    args = parser.parse_args()
    entries = collect(args.paths)
    seen = set()
    mismatches = 0
    for name, path in entries:
        size = path.stat().st_size
        digest = sha256_file(path)
        base = Path(name).name.lower()
        if base in KNOWN:
            expected_size, expected_hash = KNOWN[base]
            state = 'PINNED' if (size, digest) == (expected_size, expected_hash) \
                else 'MISMATCH'
            seen.add(base)
            if state == 'MISMATCH':
                mismatches += 1
        else:
            state = 'UNPINNED'
        print(f'{name}\t{size}\t{digest}\t{state}')
    if mismatches:
        raise SystemExit(f'{mismatches} pinned file(s) mismatched')
    if args.require_known:
        missing = sorted(set(KNOWN) - seen)
        if missing:
            raise SystemExit('missing pinned file(s): ' + ', '.join(missing))
    return 0


if __name__ == '__main__':
    sys.exit(main())
