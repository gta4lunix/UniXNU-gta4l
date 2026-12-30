#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fail-closed privacy and build-directory leak scanner for release artifacts.

Scans built UEFI firmware (.fd), XNU kernels (.macho), FAT payloads, Android
boot images (including the gzipped BootShim+UEFI section), JSON/text reports
and TWRP zip archives (metadata/scripts/manifests and boot image entries) to
verify that no personal home directory, username, mount path or private build
root leaks into any release artifact.
"""
import argparse
import json
import os
import re
import struct
import sys
import tempfile
import zipfile
import zlib
from pathlib import Path

# Byte patterns that must never appear in any shipped binary, report or zip.
DEFAULT_FORBIDDEN_REGEX = (
    rb'/home/[A-Za-z0-9._-]+/',
    rb'/Users/(?!runner/)[A-Za-z0-9._-]+/',
    rb'/run/media/[A-Za-z0-9._-]+/',
    rb'C:\\Users\\[A-Za-z0-9._-]+\\',
)
# When --strict-no-runner is passed (neutral /tmp/gta4l-ci build), forbid even
# /Users/runner/ so no runner username appears anywhere.
STRICT_RUNNER_REGEX = (
    rb'/Users/[A-Za-z0-9._-]+/',
)

TEXT_SUFFIXES = ('.json', '.txt', '.sh', '.toml', '.md', '.env', '.cfg', '.plist')
ZIP_SKIP_PREFIXES = ('userdata/part.',)


def scan_bytes(data: bytes, label: str, patterns: list[re.Pattern]) -> list[dict]:
    hits = []
    for pattern in patterns:
        for match in pattern.finditer(data):
            start = max(0, match.start() - 24)
            end = min(len(data), match.end() + 48)
            snippet = data[start:end].decode('latin1', errors='replace')
            snippet = ''.join(ch if 32 <= ord(ch) < 127 else '.' for ch in snippet)
            hits.append({
                'target': label,
                'offset': match.start(),
                'pattern': pattern.pattern.decode('latin1'),
                'snippet': snippet,
            })
            if len(hits) >= 20:
                return hits
    return hits


def scan_boot_img(data: bytes, label: str, patterns: list[re.Pattern]) -> list[dict]:
    hits = scan_bytes(data, label, patterns)
    if len(data) < 4096 or data[:8] != b'ANDROID!':
        return hits
    kernel_size, _, ramdisk_size, _, _, _, _, page = struct.unpack_from('<8I', data, 8)
    if page != 4096:
        return hits
    k_start = page
    k_end = k_start + kernel_size
    if k_end <= len(data) and data[k_start:k_start + 2] == b'\x1f\x8b':
        try:
            decomp = zlib.decompressobj(31)
            unpacked = decomp.decompress(data[k_start:k_end])
            hits.extend(scan_bytes(unpacked, f'{label}:gzip-firmware', patterns))
            if decomp.unused_data:
                hits.extend(scan_bytes(decomp.unused_data, f'{label}:dtb', patterns))
        except zlib.error:
            pass
    r_start = page * (1 + (kernel_size + page - 1) // page)
    r_end = r_start + ramdisk_size
    if r_end <= len(data) and ramdisk_size:
        hits.extend(scan_bytes(data[r_start:r_end], f'{label}:ramdisk', patterns))
    return hits


def scan_path(path: Path, patterns: list[re.Pattern]) -> list[dict]:
    label = path.name
    if path.suffix.lower() == '.zip':
        hits = []
        with zipfile.ZipFile(path, 'r') as zf:
            for info in zf.infolist():
                if any(info.filename.startswith(p) for p in ZIP_SKIP_PREFIXES):
                    continue
                if info.is_dir():
                    continue
                member_label = f'{label}!{info.filename}'
                body = zf.read(info.filename)
                if info.filename.endswith('.img') and body[:8] == b'ANDROID!':
                    hits.extend(scan_boot_img(body, member_label, patterns))
                else:
                    hits.extend(scan_bytes(body, member_label, patterns))
        return hits
    data = path.read_bytes()
    if data[:8] == b'ANDROID!':
        return scan_boot_img(data, label, patterns)
    return scan_bytes(data, label, patterns)


def compile_patterns(extra_forbid: list[str], strict_no_runner: bool) -> list[re.Pattern]:
    raw = list(DEFAULT_FORBIDDEN_REGEX)
    if strict_no_runner:
        raw.extend(STRICT_RUNNER_REGEX)
    for token in extra_forbid:
        if token:
            raw.append(re.escape(token.encode('utf-8')))
    return [re.compile(p, re.IGNORECASE) for p in raw]


def self_test() -> None:
    patterns = compile_patterns(['secretuser'], strict_no_runner=True)
    with tempfile.TemporaryDirectory(prefix='gta4l-privacy-test-') as tmp:
        d = Path(tmp)
        clean = d / 'clean.bin'
        clean.write_bytes(b'/tmp/gta4l-ci/Mu-Silicium/Build/gta4lPkg/DEBUG/Module.pdb\x00')
        assert scan_path(clean, patterns) == []

        leaked = d / 'leaked.fd'
        leaked.write_bytes(b'header /home/alice/src/Mu-Silicium/foo.pdb trailer')
        hits = scan_path(leaked, patterns)
        assert hits and hits[0]['target'] == 'leaked.fd'

        # Gzipped firmware inside an Android boot.img must be scanned too.
        gz = zlib.compress(b'BootShim /Users/runner/work/repo/foo.pdb', wbits=31)
        boot = bytearray(4096 + 4096)
        boot[:8] = b'ANDROID!'
        struct.pack_into('<8I', boot, 8, len(gz), 0x40008000, 0, 0, 0, 0, 0x40000100, 4096)
        boot[4096:4096 + len(gz)] = gz
        boot_path = d / 'boot.img'
        boot_path.write_bytes(bytes(boot))
        boot_hits = scan_path(boot_path, patterns)
        assert any('gzip-firmware' in h['target'] for h in boot_hits)

        # Clean zip passes; leaked zip fails.
        zpath = d / 'test.zip'
        with zipfile.ZipFile(zpath, 'w') as zf:
            zf.writestr('META-INF/com/google/android/update-binary', '#!/sbin/sh\necho ok\n')
            zf.writestr('manifest.json', json.dumps({'ok': True}))
        assert scan_path(zpath, patterns) == []
        with zipfile.ZipFile(zpath, 'w') as zf:
            zf.writestr('manifest.json', json.dumps({'path': '/run/media/usb/build'}))
        assert len(scan_path(zpath, patterns)) == 1
    print('PASS gta4l release privacy scanner self-test')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('paths', nargs='*', type=Path)
    parser.add_argument('--forbid', action='append', default=[],
                        help='extra literal token to forbid (repeatable)')
    parser.add_argument('--strict-no-runner', action='store_true',
                        help='also forbid /Users/<any>/ (for neutral /tmp builds)')
    parser.add_argument('--json', action='store_true')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return 0
    if not args.paths:
        parser.error('pass at least one file to scan (or --self-test)')

    extra = list(args.forbid)
    user = os.environ.get('USER', '')
    if user and user not in ('root', 'runner', 'nobody', 'ci', 'builder'):
        extra.append(f'/{user}/')
    patterns = compile_patterns(extra, args.strict_no_runner)

    all_hits = []
    scanned = []
    for path in args.paths:
        if not path.is_file():
            raise SystemExit(f'missing artifact to scan: {path}')
        scanned.append(path.name)
        all_hits.extend(scan_path(path, patterns))

    result = {'pass': len(all_hits) == 0, 'scanned': scanned, 'hits': all_hits}
    if args.json:
        print(json.dumps(result, indent=2))
    elif all_hits:
        for hit in all_hits:
            print(f"FAIL privacy leak in {hit['target']} +{hit['offset']:#x}: "
                  f"{hit['snippet']!r} (matched {hit['pattern']})", file=sys.stderr)
    else:
        print(f'PASS release privacy scan: {len(scanned)} artifact(s) clean')
    return 0 if not all_hits else 1


if __name__ == '__main__':
    sys.exit(main())
