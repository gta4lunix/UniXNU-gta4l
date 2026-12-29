#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l NativeMetal GPU addon and its owner trust bundle (iPadOS 18.7.12, 22H390).

usage: build-gta4l-gpu-addon.py OUT_DIR --bundle-dir DIR --trust BUNDLE [--clients NAME[,NAME...]] [--a610-3d [MODE]] [--air-cache-pack PATH]

--bundle-dir is build-gta4l-native-metal.py's output (NativeAdrenoMetal.bundle and bundle-receipt.json);
--trust is the original 22H390 static+system trust bundle (pinned by SHA-256). Writes:
  gpu.gpuaddon        NGPUADD2 (UniXNU scripts/make-gpu-addon.py layout): addons/NativeAdrenoMetal.bundle/...,
                      addons/NativeAdrenoMetal.publish and, with --clients, addons/NativeAdrenoMetal.clients
                      (one process name per line; "*" for every process, "!name" to keep one out), with --a610-3d
                      addons/NativeAdrenoMetal.a610-3d (the frontend then enables the A610 sysmem draw path,
                      NATIVE_METAL_A610_3D, in those processes; MODE 2 emits everything but the draw packets, a
                      bring-up bisection, and the default 1 the full path), and with --air-cache-pack
                      addons/NativeAdrenoMetal.air-cache.nmpack (NMAIRPK1 precompiled AIR shader cache sibling). The kernel unpacks it into
                      /private/var/ngpu and, with the default-on gpu-addon (gpu-addon=0 opts out), union-mounts
                      addons/ over /System/Library/Extensions (patches/xnu/zzy-native-gpu-addon-mount.patch plus
                      patches/xnu-11417/gta4l-default-gpu-addon-no-lc.patch), where Metal discovery finds the bundle by
                      the accelerator's MetalPluginName.
  gpu-trust.bundle    the original modules byte for byte plus one version-2 module with the bundle's CDHash
  gpu-addon-report.json
On 22H390 gta4l-gpu=6, gta4l-gpu-metal=1, gpu-addon=1 and no-lc=1 are the code defaults (=0 opts out); pass --gpu-addon / --owner-trust-cache to unixnu build payload.
"""
import argparse
import hashlib
import json
import struct
import uuid
import zlib
from pathlib import Path

TRUST_SHA256 = 'f88df9c3b2fe529b49097a143ca53969a2de188ffbce6f3e6688693bbd740b74'
BUNDLE = 'NativeAdrenoMetal.bundle'


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def code_directory_hash(binary: bytes) -> tuple[str, int]:
    """CDHash (truncated SHA-256) and page size of a thin arm64 Mach-O's embedded signature."""
    le = lambda at, n: int.from_bytes(binary[at:at + n], 'little')
    be = lambda d, at, n: int.from_bytes(d[at:at + n], 'big')
    assert binary[:4] == bytes.fromhex('cffaedfe') and le(4, 4) == 0x0100000c, 'not a thin arm64 Mach-O'
    at = 32
    for _ in range(le(16, 4)):
        if le(at, 4) == 0x1d:  # LC_CODE_SIGNATURE
            sig = binary[le(at + 8, 4):le(at + 8, 4) + le(at + 12, 4)]
            assert be(sig, 0, 4) == 0xfade0cc0
            for i in range(be(sig, 8, 4)):
                if be(sig, 12 + 8 * i, 4) == 0:
                    off = be(sig, 16 + 8 * i, 4)
                    cd = sig[off:off + be(sig, off + 4, 4)]
                    assert be(cd, 0, 4) == 0xfade0c02 and cd[37] == 2
                    return sha256(cd)[:40], 1 << cd[39]
        at += le(at + 4, 4)
    raise AssertionError('unsigned')


def addon(files, compressed_sizes=None):
    pad = lambda b: b + bytes(-len(b) % 8)
    out = b''
    for name, mode, body in files:
        raw = name.encode() + b'\0'
        assert len(raw) <= 160, name
        packed = zlib.compress(body, 9)
        if compressed_sizes is not None:
            compressed_sizes[name] = len(packed)
        out += struct.pack('<IIQQ', len(raw), mode, len(body), len(packed)) + pad(raw) + pad(packed)
    return b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(out)) + out


def trust_append(bundle: bytes, cdhashes):
    """UniXNU scripts/trust-append-module.py layout; refuses hashes the original modules carry."""
    count = struct.unpack_from('<I', bundle)[0]
    starts = list(struct.unpack_from(f'<{count}I', bundle, 4)) + [len(bundle)]
    modules = [bundle[starts[i]:starts[i + 1]] for i in range(count)]
    known = set()
    for module in modules:
        version, _, entries = struct.unpack_from('<I16sI', module)
        stride = {0: 20, 1: 22, 2: 24}[version]
        assert len(module) == 24 + entries * stride
        known.update(module[24 + i * stride:44 + i * stride].hex() for i in range(entries))
    assert not known & set(cdhashes), 'hash already trusted'
    hashes = sorted({bytes.fromhex(h) for h in cdhashes})
    ident = uuid.uuid5(uuid.NAMESPACE_URL, 'org.unixnu.owner:' + ''.join(h.hex() for h in hashes)).bytes
    modules.append(struct.pack('<I16sI', 2, ident, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes))
    cursor, offsets = 4 + 4 * len(modules), []
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('out', type=Path)
    parser.add_argument('--bundle-dir', type=Path, required=True)
    parser.add_argument('--trust', type=Path, required=True)
    parser.add_argument('--clients')
    parser.add_argument('--a610-3d', nargs='?', const='1', choices=('1', '2'))
    parser.add_argument('--air-cache-pack', type=Path)
    args = parser.parse_args()
    trust = args.trust.read_bytes()
    if sha256(trust) != TRUST_SHA256:
        raise SystemExit('trust bundle is not the pinned 22H390 original')
    bundle = args.bundle_dir / BUNDLE
    receipt = json.loads((args.bundle_dir / 'bundle-receipt.json').read_text())
    exe = (bundle / 'NativeAdrenoMetal').read_bytes()
    cdhash, page = code_directory_hash(exe)
    if page != 4096 or cdhash != receipt['cdhash'] or sha256(exe) != receipt['signed_executable_sha256']:
        raise SystemExit('bundle does not match its receipt')
    files = []
    for path in sorted(p for p in bundle.rglob('*') if p.is_file()):
        rel = path.relative_to(args.bundle_dir).as_posix()
        files.append((f'addons/{rel}', 0o755 if path.name == 'NativeAdrenoMetal' else 0o644, path.read_bytes()))
    files.append(('addons/NativeAdrenoMetal.publish', 0o644, b'gta4l\n'))
    clients = [c.strip() for c in (args.clients or '').split(',') if c.strip()]
    if clients:
        files.append(('addons/NativeAdrenoMetal.clients', 0o644, ('\n'.join(clients) + '\n').encode()))
    if args.a610_3d:
        files.append(('addons/NativeAdrenoMetal.a610-3d', 0o644, args.a610_3d.encode() + b'\n'))
    air_pack_bytes = None
    if args.air_cache_pack is not None:
        air_pack_bytes = args.air_cache_pack.read_bytes()
        if len(air_pack_bytes) < 16 or air_pack_bytes[:8] != b'NMAIRPK1':
            raise SystemExit('air cache pack does not start with NMAIRPK1 magic')
        if len(air_pack_bytes) > 256 * 1024 * 1024:
            raise SystemExit('air cache pack exceeds 256 MiB limit')
        files.append(('addons/NativeAdrenoMetal.air-cache.nmpack', 0o644, air_pack_bytes))
    compressed_sizes = {} if air_pack_bytes is not None else None
    blob = addon(files, compressed_sizes)
    new_trust = trust_append(trust, [cdhash])
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / 'gpu.gpuaddon').write_bytes(blob)
    (args.out / 'gpu-trust.bundle').write_bytes(new_trust)
    report = {
        'build': '22H390', 'bundle_cdhash': cdhash, 'bundle_executable_sha256': receipt['signed_executable_sha256'],
        'driver_rev': receipt.get('driver_rev'), 'clients': clients or ['(every process)'], 'a610_3d': args.a610_3d or False,
        'addon_files': [name for name, _, _ in files], 'addon_sha256': sha256(blob), 'addon_bytes': len(blob),
        'trust_source_sha256': TRUST_SHA256, 'trust_sha256': sha256(new_trust),
        'boot_args': [],  # 22H390 code defaults: gta4l-gpu=6, gta4l-gpu-metal=1, gpu-addon=1, no-lc=1
    }
    if air_pack_bytes is not None:
        pack_name = 'addons/NativeAdrenoMetal.air-cache.nmpack'
        report['air_cache_pack'] = {
            'addon_path': pack_name,
            'sha256': sha256(air_pack_bytes),
            'uncompressed_bytes': len(air_pack_bytes),
            'compressed_bytes': compressed_sizes[pack_name],
        }
    (args.out / 'gpu-addon-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({k: report[k] for k in ('bundle_cdhash', 'addon_sha256', 'addon_bytes', 'trust_sha256', 'clients')}))


if __name__ == '__main__':
    main()
