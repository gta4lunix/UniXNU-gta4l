#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l 18.7.12 (22H390) Wi-Fi userspace supplicant addon on macOS.

Produces an NGPUADD2 addon containing:
  - wifi-bin/unixnu-wpa_supplicant (arm64-apple-ios18.0, ad-hoc 4K signed)
  - etc/wifi/wpa_supplicant.conf
  - xpc/launchd.plist (22H390 OS cache merged with org.unixnu.wifi.supplicant)
  - xpc/launchd.plist.sig (4K detached SHA-256 CodeDirectory signature)

All inputs are pinned public sources plus the 22H390 OS disk image (or an
already-extracted 22H390 launchd.plist). No personal directories or prebuilt
local binaries are used.
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / '.cache' / 'wifi-supplicant'

ATH12K_REPO = 'https://github.com/UniXNU/Ath12kWifi.git'
ATH12K_COMMIT = '61c3fac122ccfdc54c4adc70eae93c545918928c'
WPA_URL = 'https://w1.fi/releases/wpa_supplicant-2.12.tar.gz'
WPA_ARCHIVE = 'wpa_supplicant-2.12.tar.gz'
WPA_DIR = 'wpa_supplicant-2.12'
WPA_SHA256 = '08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6'

TRIPLE = 'arm64-apple-ios18.0'
SUPPLICANT_ID = 'org.unixnu.wifi.supplicant'
LAUNCHD_CACHE_ID = 'org.unixnu.wifi.launchd-cache'
LAUNCHD_JOB_KEY = '/System/Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist'
LAUNCHD_JOB = {
    'Label': SUPPLICANT_ID,
    'ProgramArguments': [
        '/usr/libexec/unixnu-wpa_supplicant',
        '-Dsheng',
        '-ien0',
        '-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf',
        '-q',
        '-s',
    ],
    'RunAtLoad': True,
    'KeepAlive': True,
    'UserName': 'root',
    'Umask': 63,
    'ThrottleInterval': 3,
    'ProcessType': 'Interactive',
}
WPA_CONF = b'# Networks arrive from the native Wi-Fi control channel.\nap_scan=1\n'


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run(cmd, **kwargs):
    return subprocess.run([str(c) for c in cmd], check=True, **kwargs)


def ensure_ath12k(explicit: Path | None) -> Path:
    path = explicit.resolve() if explicit else CACHE / 'Ath12kWifi'
    if not (path / '.git').exists():
        if explicit is not None:
            raise SystemExit(f'{path}: not a git checkout of Ath12kWifi')
        CACHE.mkdir(parents=True, exist_ok=True)
        run(['git', 'clone', '-q', ATH12K_REPO, path])
    head = subprocess.run(['git', '-C', str(path), 'rev-parse', 'HEAD'],
                          capture_output=True, text=True).stdout.strip()
    if head != ATH12K_COMMIT:
        if subprocess.run(['git', '-C', str(path), 'cat-file', '-e',
                           ATH12K_COMMIT + '^{commit}']).returncode:
            run(['git', '-C', str(path), 'fetch', '-q', 'origin', ATH12K_COMMIT])
        run(['git', '-C', str(path), '-c', 'advice.detachedHead=false',
             'checkout', '-q', '--force', ATH12K_COMMIT])
    head = subprocess.run(['git', '-C', str(path), 'rev-parse', 'HEAD'],
                          capture_output=True, text=True, check=True).stdout.strip()
    if head != ATH12K_COMMIT:
        raise SystemExit(f'Ath12kWifi is at {head}, expected {ATH12K_COMMIT}')
    return path


def ensure_wpa_tarball(explicit: Path | None) -> Path:
    path = explicit.resolve() if explicit else CACHE / WPA_ARCHIVE
    if not path.is_file():
        if explicit is not None:
            raise SystemExit(f'missing wpa_supplicant tarball: {path}')
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(path.suffix + '.partial')
        req = urllib.request.Request(
            WPA_URL, headers={'User-Agent': 'UniXNU-gta4l-builder/1.0'})
        try:
            with urllib.request.urlopen(req, timeout=180) as resp, tmp.open('wb') as out:
                while chunk := resp.read(1 << 20):
                    out.write(chunk)
            if sha256_bytes(tmp.read_bytes()) != WPA_SHA256:
                raise SystemExit('downloaded wpa_supplicant tarball SHA-256 mismatch')
            tmp.replace(path)
        finally:
            tmp.unlink(missing_ok=True)
    if sha256_bytes(path.read_bytes()) != WPA_SHA256:
        raise SystemExit(f'{path}: wpa_supplicant tarball SHA-256 mismatch')
    return path


def stage_wpa_source(tarball: Path, ath12k: Path, out: Path) -> Path:
    staged = {}
    with tarfile.open(tarball) as archive:
        for member in archive.getmembers():
            relative = Path(member.name).relative_to(WPA_DIR)
            target = out / relative
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                staged[str(relative)] = archive.extractfile(member).read()
            else:
                raise SystemExit(f'unsupported wpa_supplicant archive entry: {relative}')

    def replace(name: str, old: str, new: str) -> None:
        before = staged[name].decode()
        if before.count(old) != 1:
            raise SystemExit(f'wpa_supplicant context changed: {name}')
        staged[name] = before.replace(old, new).encode()

    replace('src/drivers/drivers.mak', '##### COMMON DRIVERS\n', """##### COMMON DRIVERS

ifdef CONFIG_DRIVER_SHENG
DRV_CFLAGS += -DCONFIG_DRIVER_SHENG
DRV_OBJS += ../src/drivers/driver_sheng.o
DRV_OBJS += ../src/drivers/nw_control_client.o
DRV_OBJS += ../src/drivers/nw_control_wire.o
DRV_OBJS += ../src/drivers/nw_crypto_ec.o
DRV_OBJS += ../src/drivers/nw_supplicant_frontend.o
DRV_OBJS += ../src/drivers/nw_wireless_event.o
NEED_SME=y
endif
""")
    replace('src/drivers/drivers.c', 'const struct wpa_driver_ops *const wpa_drivers[] =',
            'extern const struct wpa_driver_ops wpa_driver_sheng_ops;\n\n'
            'const struct wpa_driver_ops *const wpa_drivers[] =')
    replace('src/drivers/drivers.c', '#ifdef CONFIG_DRIVER_NL80211\n',
            '#ifdef CONFIG_DRIVER_SHENG\n\t&wpa_driver_sheng_ops,\n#endif\n#ifdef CONFIG_DRIVER_NL80211\n')
    replace('wpa_supplicant/wpa_supplicant.c', '\tssid->auth_failures++;',
            '#ifdef CONFIG_DRIVER_SHENG\n\tnw_supplicant_auth_failed(wpa_s, reason);\n#endif\n\n\tssid->auth_failures++;')
    replace('wpa_supplicant/wpa_supplicant.c', '#include "ctrl_iface.h"',
            '#include "ctrl_iface.h"\n#ifdef CONFIG_DRIVER_SHENG\n#include "nw_supplicant_frontend.h"\n#endif')
    replace('wpa_supplicant/notify.c', '#include "notify.h"',
            '#include "notify.h"\n#ifdef CONFIG_DRIVER_SHENG\n#include "nw_supplicant_frontend.h"\n#endif')
    replace('wpa_supplicant/notify.c', '\twpas_dbus_signal_sae_password_mismatch(wpa_s);',
            '#ifdef CONFIG_DRIVER_SHENG\n\tnw_supplicant_auth_failed(wpa_s, "WRONG_KEY");\n#endif\n'
            '\twpas_dbus_signal_sae_password_mismatch(wpa_s);')

    for name, data in staged.items():
        (out / name).write_bytes(data)

    mapping = {
        'src/drivers/driver_sheng.c': 'userspace/driver_sheng.c',
        'src/drivers/nw_control_client.c': 'userspace/nw_control_client.c',
        'src/drivers/nw_control_wire.c': 'src/nw_control_wire.c',
        'src/drivers/nw_crypto_ec.c': 'userspace/nw_crypto_ec.c',
        'src/drivers/nw_supplicant_frontend.c': 'userspace/nw_supplicant_frontend.c',
        'src/drivers/nw_wireless_event.c': 'userspace/nw_wireless_event.c',
        'src/l2_packet/l2_packet_sheng.c': 'userspace/l2_packet_sheng.c',
        'wpa_supplicant/.config': 'userspace/supplicant.config',
    }
    for relative, source in mapping.items():
        src_path = ath12k / source
        if not src_path.is_file():
            raise SystemExit(f'missing Ath12kWifi source: {src_path}')
        dst_path = out / relative
        dst_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_path, dst_path)
    return out


def compile_supplicant(wpa_src: Path, ath12k: Path, build_dir: Path, jobs: int) -> Path:
    if sys.platform != 'darwin':
        raise SystemExit('compiling arm64-apple-ios18.0 wpa_supplicant requires macOS with Xcode')
    sdk = subprocess.check_output(
        ['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    cc = subprocess.check_output(
        ['xcrun', '--sdk', 'iphoneos', '-f', 'clang'], text=True).strip()
    strip = subprocess.check_output(
        ['xcrun', '--sdk', 'iphoneos', '-f', 'strip'], text=True).strip()
    link = ['-target', TRIPLE, '-isysroot', sdk]
    flags = [
        '-O2', '-Wall', '-MMD', '-Werror=implicit-function-declaration',
        '-I' + str(ath12k / 'include'),
        '-I' + str(ath12k / 'userspace'),
        '-I' + str(wpa_src / 'wpa_supplicant'),
        *link,
    ]
    build_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        'make', f'-j{jobs}', 'wpa_supplicant', 'V=1',
        f'CC={cc}', f'BUILDDIR={build_dir}',
        f'EXTRA_CFLAGS={shlex.join(flags)}',
        f'LDFLAGS={shlex.join(link)}',
    ]
    log_path = build_dir / 'build.log'
    with log_path.open('w') as log:
        res = subprocess.run(cmd, cwd=wpa_src / 'wpa_supplicant',
                             stdout=log, stderr=subprocess.STDOUT)
    if res.returncode:
        tail = log_path.read_text()[-6000:]
        raise SystemExit(f'wpa_supplicant build failed ({res.returncode}):\n{tail}')
    binary = build_dir / 'unixnu-wpa_supplicant'
    shutil.copy2(wpa_src / 'wpa_supplicant' / 'wpa_supplicant', binary)
    run([strip, '-x', binary])
    run(['codesign', '--force', '--sign', '-', '--pagesize', '4096',
         '--identifier', SUPPLICANT_ID, binary])
    run(['codesign', '--verify', '--strict', binary])
    return binary


def codesign_cdhash(path: Path, detached: Path | None = None) -> str:
    opts = ['--detached', str(detached)] if detached else []
    detail = subprocess.run(
        ['codesign', '--display', '--verbose=4', *opts, str(path)],
        check=True, capture_output=True, text=True).stderr
    match = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)
    if not match:
        raise SystemExit(f'no CDHash for {path}')
    return match.group(1)


def merge_launchd_plist(source_bytes: bytes) -> tuple[bytes, int, int]:
    original = plistlib.loads(source_bytes)
    merged = plistlib.loads(source_bytes)
    jobs = merged.get('LaunchDaemons')
    if not isinstance(jobs, dict):
        raise SystemExit('launchd.plist lacks LaunchDaemons dict')
    orig_count = len(jobs)
    if LAUNCHD_JOB_KEY in jobs:
        raise SystemExit(f'launchd.plist already owns {LAUNCHD_JOB_KEY}')
    jobs[LAUNCHD_JOB_KEY] = dict(LAUNCHD_JOB)
    if sys.platform == 'darwin':
        with tempfile.TemporaryDirectory(prefix='gta4l-launchd-') as tmp:
            p = Path(tmp) / 'launchd.plist'
            p.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
            run(['plutil', '-convert', 'binary1', p])
            out = p.read_bytes()
    else:
        out = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
    if plistlib.loads(out) != merged:
        raise SystemExit('merged launchd.plist failed round-trip check')
    return out, orig_count, len(jobs)


def extract_launchd_plist_from_dmg(os_dmg: Path, work: Path) -> bytes:
    if sys.platform != 'darwin':
        raise SystemExit('mounting --os-dmg requires macOS hdiutil; pass --launchd-plist on Linux')
    mount = work / 'os-mount'
    mount.mkdir(parents=True, exist_ok=True)
    raw = subprocess.check_output(
        ['hdiutil', 'attach', '-readonly', '-nobrowse', '-noverify', '-noautofsck',
         '-mountpoint', str(mount), '-plist', str(os_dmg)])
    info = plistlib.loads(raw)
    device = next(e['dev-entry'] for e in info.get('system-entities', []) if e.get('dev-entry'))
    try:
        plist_path = mount / 'System' / 'Library' / 'xpc' / 'launchd.plist'
        if not plist_path.is_file():
            raise SystemExit(f'{plist_path}: missing from OS disk image')
        return plist_path.read_bytes()
    finally:
        subprocess.run(['hdiutil', 'detach', device, '-force'], capture_output=True)


def pack_addon_v2(files: list[tuple[str, int, bytes]]) -> bytes:
    def pad8(data: bytes) -> bytes:
        return data + bytes(-len(data) % 8)

    body = bytearray()
    for name, mode, content in files:
        raw_name = name.encode('ascii') + b'\0'
        if len(raw_name) > 160:
            raise SystemExit(f'addon path too long: {name}')
        packed = zlib.compress(content, 9)
        body += struct.pack('<IIQQ', len(raw_name), mode, len(content), len(packed))
        body += pad8(raw_name)
        body += pad8(packed)
    return b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(body)) + bytes(body)


def self_test() -> None:
    sample = plistlib.dumps({'LaunchDaemons': {'/System/Library/LaunchDaemons/com.apple.test.plist': {'Label': 'com.apple.test'}}}, fmt=plistlib.FMT_BINARY)
    merged_bytes, orig_n, new_n = merge_launchd_plist(sample)
    assert orig_n == 1 and new_n == 2
    parsed = plistlib.loads(merged_bytes)
    assert parsed['LaunchDaemons'][LAUNCHD_JOB_KEY] == LAUNCHD_JOB
    blob = pack_addon_v2([
        ('wifi-bin/unixnu-wpa_supplicant', 0o755, b'binary'),
        ('etc/wifi/wpa_supplicant.conf', 0o644, WPA_CONF),
        ('xpc/launchd.plist', 0o644, merged_bytes),
        ('xpc/launchd.plist.sig', 0o644, b'sig'),
    ])
    magic, count, flags, total = struct.unpack_from('<8sIIQ', blob, 0)
    assert magic == b'NGPUADD2' and count == 4 and flags == 0 and total == len(blob)
    print('PASS gta4l wifi-supplicant builder self-test')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('output_dir', type=Path, nargs='?')
    parser.add_argument('--os-dmg', type=Path, help='decrypted 22H390 OS disk image')
    parser.add_argument('--launchd-plist', type=Path, help='22H390 /System/Library/xpc/launchd.plist')
    parser.add_argument('--ath12k-dir', type=Path, help='existing Ath12kWifi checkout at pinned commit')
    parser.add_argument('--wpa-tarball', type=Path, help='existing wpa_supplicant-2.12.tar.gz')
    parser.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return 0
    if args.output_dir is None:
        parser.error('output_dir is required unless --self-test is used')
    if not args.os_dmg and not args.launchd_plist:
        parser.error('pass --os-dmg or --launchd-plist')

    out_dir = args.output_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    ath12k = ensure_ath12k(args.ath12k_dir)
    wpa_tarball = ensure_wpa_tarball(args.wpa_tarball)

    with tempfile.TemporaryDirectory(prefix='gta4l-wifi-supp-') as tmp:
        work = Path(tmp)
        wpa_src = stage_wpa_source(wpa_tarball, ath12k, work / 'wpa-src')
        binary_path = compile_supplicant(wpa_src, ath12k, work / 'build', args.jobs)
        binary_bytes = binary_path.read_bytes()
        binary_cdhash = codesign_cdhash(binary_path)

        if args.launchd_plist:
            orig_plist = args.launchd_plist.read_bytes()
        else:
            orig_plist = extract_launchd_plist_from_dmg(args.os_dmg, work)

        merged_plist, orig_jobs, merged_jobs = merge_launchd_plist(orig_plist)
        plist_out = work / 'launchd.plist'
        sig_out = work / 'launchd.plist.sig'
        plist_out.write_bytes(merged_plist)
        run(['codesign', '--force', '--sign', '-', '--pagesize', '4096',
             '--digest-algorithm', 'sha256', '--identifier', LAUNCHD_CACHE_ID,
             '--detached', sig_out, plist_out])
        run(['codesign', '--verify', '--strict', '--detached', sig_out, plist_out])
        plist_cdhash = codesign_cdhash(plist_out, sig_out)
        sig_bytes = sig_out.read_bytes()

    addon_bytes = pack_addon_v2([
        ('wifi-bin/unixnu-wpa_supplicant', 0o755, binary_bytes),
        ('etc/wifi/wpa_supplicant.conf', 0o644, WPA_CONF),
        ('xpc/launchd.plist', 0o644, merged_plist),
        ('xpc/launchd.plist.sig', 0o644, sig_bytes),
    ])
    (out_dir / 'unixnu-wpa_supplicant').write_bytes(binary_bytes)
    os.chmod(out_dir / 'unixnu-wpa_supplicant', 0o755)
    (out_dir / 'launchd.plist').write_bytes(merged_plist)
    (out_dir / 'launchd.plist.sig').write_bytes(sig_bytes)
    addon_path = out_dir / 'wifi-supplicant.gpuaddon'
    addon_path.write_bytes(addon_bytes)
    report = {
        'target': TRIPLE,
        'ath12k_commit': ATH12K_COMMIT,
        'wpa_supplicant_sha256': WPA_SHA256,
        'binary_bytes': len(binary_bytes),
        'binary_sha256': sha256_bytes(binary_bytes),
        'binary_cdhash': binary_cdhash,
        'launchd_orig_jobs': orig_jobs,
        'launchd_merged_jobs': merged_jobs,
        'launchd_plist_bytes': len(merged_plist),
        'launchd_plist_sha256': sha256_bytes(merged_plist),
        'launchd_plist_cdhash': plist_cdhash,
        'launchd_sig_bytes': len(sig_bytes),
        'launchd_sig_sha256': sha256_bytes(sig_bytes),
        'addon_bytes': len(addon_bytes),
        'addon_sha256': sha256_bytes(addon_bytes),
    }
    (out_dir / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
