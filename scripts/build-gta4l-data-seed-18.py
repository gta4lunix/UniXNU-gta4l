#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Create a clean 18.7.12 (22H390) APFS Data seed (DBRDISK1) on macOS.

Builds the persistent-Data seed directly from the decrypted 22H390 OS disk
image using macOS hdiutil and diskutil, with:
  - /private/var copied from OS (excluding staged_system_apps)
  - Skip-Setup preferences for build 22H390
  - SpringBoard sleep-off keys (SBDisableAutoDim, SBDisableIdleSleep,
    SBDontDimOrLockOnAC) so the display does not blank after first frame
  - CoreAnimation plain-framebuffer preferences for root and mobile
  - PersonaVolumes, keybags, keybags/backup, mobile/tmp and container dirs
  - APFS container grown to the exact SM-T505N/SM-T500 32 GB max extent
    (5,733,728,256 bytes = 1,399,836 4 KiB pages = 5.34 GiB)

Writes the packed DBRDISK1 seed and a privacy-safe JSON metadata report (no
host paths). Optionally updates CONFIG_XNU_OWNER_DATA_VOLUME_UUID in a target
defconfig copy so the kernel matches the new seed's volume UUID.
"""
import argparse
import hashlib
import importlib.util
import json
import math
import os
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_UNIXNU = ROOT.parent / 'UniXNU'
BLOCK_BYTES = 4096
# Exact verified 22H390 max persistent Data size for 32 GB SM-T505N / SM-T500:
#   userdata_bytes = 23,484,415,488 B (5,733,499 usable 4 KiB blocks)
#   root_image     = 10,894,213,120 B (2,659,720 blocks) + 1,024 guard blocks
#   tail reserve   = 1,024 MiB (262,144 blocks)
#   store_blocks   = 1 + 2 * ceil(1399836 * 16 / 4096) + 2 * 1399836 = 2,810,611
#   total          = 2,659,720 + 1,024 + 2,810,611 + 262,144 = 5,733,499 blocks
DEFAULT_DATA_BYTES = 5733728256
DEFAULT_BUILD = '22H390'

PLAIN_FB_PREFS = {
    'CAEnableDeepFramebuffer': False,
    'CAEnableFramebufferCompression': False,
    'CAEnableIOSurfaceCompression': False,
}


def skip_setup_plists(build: str) -> dict[str, dict]:
    return {
        'com.apple.purplebuddy': {
            'SetupDone': True,
            'SetupFinishedAllSteps': True,
            'SetupVersion': 11,
            'daemonizeNeedsToRun': False,
        },
        'com.apple.purplebuddy.notbackedup': {
            name: False for name in (
                'ShouldRunDiagnosticsMiniBuddy',
                'ShouldRunHSA2MiniBuddy',
                'ShouldRunKeychainSyncMiniBuddy',
                'ShouldRunMesaMiniBuddy',
                'ShouldRunPaymentMiniBuddy',
                'ShouldRunStandardMiniBuddy',
                'SilentICDPUpgrade',
            )
        },
        'com.apple.managedconfiguration.notbackedup': {
            'LockdownActivationIndicatesCloudConfigurationAvailable': False,
        },
        'com.apple.springboard': {
            'BKNoWatchdogs': True,
            'FBLaunchWatchdogExceptions': {'com.apple.purplebuddy': 100.0},
            'MCForceShowCloudConfigurationUI': False,
            # Gen 49: required on 22H390 so backboardd does not power-blank
            # the panel 15 s after first frame.
            'SBDisableAutoDim': True,
            'SBDisableIdleSleep': True,
            'SBDontDimOrLockOnAC': True,
        },
        'com.apple.migration': {
            'LastSystemVersion': build,
            'DMUserDataDisposition': {
                'SyntheticDidUpgrade': False,
                'buildVersion': build,
            },
        },
    }


def store_blocks_for_bytes(disk_bytes: int) -> int:
    if disk_bytes <= 0 or disk_bytes % BLOCK_BYTES:
        raise ValueError(f'disk_bytes must be a positive 4 KiB multiple: {disk_bytes}')
    pages = disk_bytes // BLOCK_BYTES
    record_area = math.ceil(pages * 16 / BLOCK_BYTES)
    return 1 + 2 * record_area + 2 * pages


def extract_apfs_volume_uuid(extents) -> str:
    identities = set()
    for _, data in extents:
        for at in range(0, len(data), BLOCK_BYTES):
            block = data[at:at + BLOCK_BYTES]
            if len(block) == BLOCK_BYTES and block[32:36] == b'APSB':
                identities.add(str(uuid.UUID(bytes=bytes(block[240:256]))).upper())
    if len(identities) != 1:
        raise SystemExit(f'expected exactly one APFS volume UUID, found {sorted(identities)}')
    return identities.pop()


def update_defconfig_uuid(defconfig: Path, volume_uuid: str) -> None:
    text = defconfig.read_text()
    updated, count = re.subn(
        r'^CONFIG_XNU_OWNER_DATA_VOLUME_UUID=.*$',
        f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{volume_uuid}"',
        text,
        flags=re.M,
    )
    if count != 1:
        raise SystemExit(f'{defconfig}: expected exactly one CONFIG_XNU_OWNER_DATA_VOLUME_UUID line')
    defconfig.write_text(updated)


def load_packed_ramdisk(unixnu: Path):
    path = unixnu / 'drivers/DarwinBoot/Test/packed_ramdisk.py'
    if not path.is_file():
        raise SystemExit(f'missing packed_ramdisk.py at {path}')
    spec = importlib.util.spec_from_file_location('gta4l_packed_ramdisk', path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run_out(*args):
    result = subprocess.run([str(a) for a in args], check=True,
                            capture_output=True, text=True)
    return result.stdout


def merge_plist(mount: Path, home: str, name: str, values: dict, mode: int) -> None:
    path = mount / home / 'Library/Preferences' / f'{name}.plist'
    path.parent.mkdir(parents=True, exist_ok=True)
    content = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    content.update(values)
    path.write_bytes(plistlib.dumps(content, fmt=plistlib.FMT_BINARY))
    path.chmod(mode)


def attached_raw_devices(attached: dict) -> tuple[str, str | None]:
    container_hint = 'EF57347C-0000-11AA-AA11-00306543ECAC'
    physical, containers = set(), set()
    for entry in attached.get('system-entities', []):
        device = entry.get('dev-entry', '')
        if not re.fullmatch(r'/dev/disk\d+', device):
            continue
        if entry.get('content-hint', '').upper() == container_hint:
            containers.add(device.removeprefix('/dev/'))
        else:
            physical.add(device.removeprefix('/dev/'))
    if len(physical) != 1 or len(containers) > 1:
        raise SystemExit(f'unexpected raw attachment: physical={sorted(physical)} containers={sorted(containers)}')
    return physical.pop(), next(iter(containers), None)


def wait_for_container(store: str, expected_uuid: str, timeout: float = 30.0,
                       reference: str | None = None) -> str:
    deadline = time.monotonic() + timeout
    while True:
        try:
            listing = plistlib.loads(subprocess.check_output(
                ['diskutil', 'apfs', 'list', '-plist', reference or store],
                timeout=min(10.0, max(0.1, deadline - time.monotonic()))))
            matches = [
                entry for entry in listing.get('Containers', [])
                if any(p.get('DeviceIdentifier') == store for p in entry.get('PhysicalStores', []))
            ]
            if len(matches) == 1:
                entry = matches[0]
                if entry.get('APFSContainerUUID', '').lower() != expected_uuid.lower():
                    raise SystemExit('APFS container UUID mismatch')
                return entry['ContainerReference']
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            pass
        if time.monotonic() >= deadline:
            raise SystemExit(f'APFS container did not appear on {store} within {timeout}s')
        time.sleep(0.5)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as handle:
        for chunk in iter(lambda: handle.read(4 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def build_seed(os_dmg: Path, output: Path, unixnu: Path, target_bytes: int,
               build: str, report_path: Path | None, defconfig: Path | None) -> dict:
    if sys.platform != 'darwin':
        raise SystemExit('building an APFS Data seed requires macOS (hdiutil + diskutil)')
    if target_bytes < 64 << 20 or target_bytes % BLOCK_BYTES != 0:
        raise SystemExit(f'invalid target_bytes {target_bytes}: must be >= 64 MiB and 4 KiB aligned')
    packed_ramdisk = load_packed_ramdisk(unixnu)
    output = output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix='gta4l-seed-18-') as tmp:
        work = Path(tmp)
        os_mount = work / 'os'
        os_mount.mkdir()
        os_attached = plistlib.loads(subprocess.check_output([
            'hdiutil', 'attach', '-readonly', '-nobrowse', '-noverify', '-noautofsck',
            '-mountpoint', str(os_mount), '-plist', str(os_dmg),
        ]))
        os_dev = next(e['dev-entry'] for e in os_attached.get('system-entities', []) if e.get('dev-entry'))
        try:
            source = os_mount / 'private/var'
            if not (os_mount / 'sbin/launchd').is_file() or not source.is_dir():
                raise SystemExit(f'{os_dmg}: not a valid iPadOS OS volume')

            seed_cdr = work / 'seed.cdr'
            subprocess.run(['hdiutil', 'create', '-size', '64m', '-layout', 'NONE',
                            '-fs', 'APFS', '-volname', 'Data', '-type', 'UDTO',
                            str(seed_cdr)], check=True)
            data_mount = work / 'data'
            data_mount.mkdir()
            data_attached = plistlib.loads(subprocess.check_output([
                'hdiutil', 'attach', '-nobrowse', '-owners', 'off',
                '-mountpoint', str(data_mount), '-plist', str(seed_cdr),
            ]))
            data_dev = data_attached['system-entities'][0]['dev-entry']
            try:
                for current, dirs, files in os.walk(source, followlinks=False):
                    dirs[:] = [name for name in dirs if name != 'staged_system_apps']
                    dest = data_mount / Path(current).relative_to(source)
                    dest.mkdir(exist_ok=True)
                    dest.chmod(stat.S_IMODE(Path(current).stat().st_mode))
                    for name in list(dirs) + files:
                        src, dst = Path(current) / name, dest / name
                        if src.is_symlink():
                            dst.symlink_to(os.readlink(src))
                            if name in dirs:
                                dirs.remove(name)
                        elif src.is_file():
                            shutil.copy2(src, dst)
                for dirname in (
                    'keybags', 'keybags/backup', 'PersonaVolumes',
                    'mobile/tmp', 'tmp', 'run',
                    'containers', 'containers/Bundle', 'containers/Data',
                    'containers/Data/System', 'containers/Shared',
                    'containers/Shared/SystemGroup', 'containers/Temp',
                ):
                    (data_mount / dirname).mkdir(parents=True, exist_ok=True)
                (data_mount / 'tmp').chmod(0o1777)
                for plist_name, values in skip_setup_plists(build).items():
                    merge_plist(data_mount, 'mobile', plist_name, values, 0o600)
                for home, mode in (('root', 0o644), ('mobile', 0o600)):
                    for plist_name in ('backboardd', '.GlobalPreferences'):
                        merge_plist(data_mount, home, plist_name, PLAIN_FB_PREFS, mode)
            finally:
                subprocess.run(['hdiutil', 'detach', data_dev, '-force'], check=True)
        finally:
            subprocess.run(['hdiutil', 'detach', os_dev, '-force'], capture_output=True)

        # Grow APFS container to exact target_bytes.
        raw_img = work / 'seed-grown.raw'
        shutil.copyfile(seed_cdr, raw_img)
        with raw_img.open('r+b') as handle:
            handle.truncate(target_bytes)
            handle.seek(0)
            header = handle.read(BLOCK_BYTES)
        if header[32:36] != b'NXSB':
            raise SystemExit('seed image does not start with an APFS NXSB superblock')
        container_uuid = str(uuid.UUID(bytes=header[72:88]))
        attached = plistlib.loads(run_out(
            'hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage',
            '-nomount', '-nobrowse', '-plist', str(raw_img)).encode())
        store, reference = attached_raw_devices(attached)
        try:
            container = wait_for_container(store, container_uuid, reference=reference)
            run_out('diskutil', 'apfs', 'resizeContainer', container, '0')
        finally:
            subprocess.run(['hdiutil', 'detach', store, '-force'], capture_output=True, check=True)

        with raw_img.open('rb') as handle:
            header = handle.read(BLOCK_BYTES)
        block_size = int.from_bytes(header[36:40], 'little')
        blocks = int.from_bytes(header[40:48], 'little')
        if header[32:36] != b'NXSB' or block_size != BLOCK_BYTES or blocks * block_size != target_bytes:
            raise SystemExit(
                f'grown APFS container is {blocks * block_size} B, expected {target_bytes} B')

        raw_sha = sha256_file(raw_img)
        tmp_dbr = work / 'seed.dbr'
        meta = packed_ramdisk.pack(raw_img, tmp_dbr)
        logical, extents = packed_ramdisk.regions(tmp_dbr.read_bytes())
        if logical != target_bytes:
            raise SystemExit(f'packed logical size {logical} != {target_bytes}')
        vol_uuid = extract_apfs_volume_uuid(extents)
        shutil.copyfile(tmp_dbr, output)

    if defconfig is not None:
        update_defconfig_uuid(defconfig, vol_uuid)

    report = {
        'build': build,
        'output': output.name,
        'logical_bytes': target_bytes,
        'pages': target_bytes // BLOCK_BYTES,
        'store_blocks': store_blocks_for_bytes(target_bytes),
        'volume_uuid': vol_uuid,
        'container_uuid': container_uuid.upper(),
        'raw_sha256': raw_sha,
        'dbr_bytes': output.stat().st_size,
        'dbr_sha256': sha256_file(output),
        'packed_meta': {k: v for k, v in meta.items() if k not in ('source', 'output')},
    }
    if report_path is not None:
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))
    return report


def self_test() -> None:
    plists = skip_setup_plists(DEFAULT_BUILD)
    sb = plists['com.apple.springboard']
    assert sb['SBDisableAutoDim'] is True
    assert sb['SBDisableIdleSleep'] is True
    assert sb['SBDontDimOrLockOnAC'] is True
    assert plists['com.apple.migration']['LastSystemVersion'] == DEFAULT_BUILD
    assert store_blocks_for_bytes(DEFAULT_DATA_BYTES) == 2810611
    # Verify exact fit on 32 GB SM-T505N (23,484,415,488 B -> 5,733,499 blocks).
    usable = 23484415488 // BLOCK_BYTES
    root_blocks = 10894213120 // BLOCK_BYTES
    guard_blocks = 4 * (1 << 20) // BLOCK_BYTES
    reserve_blocks = 1024 * (1 << 20) // BLOCK_BYTES
    assert root_blocks + guard_blocks + store_blocks_for_bytes(DEFAULT_DATA_BYTES) + reserve_blocks == usable
    # Verify APSB UUID extraction.
    test_uuid = uuid.UUID('11564716-D2C0-4EE6-AF18-B4D5F2B68DA5')
    block = bytearray(BLOCK_BYTES)
    block[32:36] = b'APSB'
    block[240:256] = test_uuid.bytes
    assert extract_apfs_volume_uuid([(0, bytes(block))]) == str(test_uuid).upper()
    with tempfile.TemporaryDirectory() as tmp:
        cfg = Path(tmp) / 'defconfig'
        cfg.write_text('CONFIG_A=y\nCONFIG_XNU_OWNER_DATA_VOLUME_UUID="OLD"\n')
        update_defconfig_uuid(cfg, str(test_uuid).upper())
        assert f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{str(test_uuid).upper()}"' in cfg.read_text()
    print('PASS gta4l 22H390 Data seed builder self-test')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--os-dmg', type=Path, help='decrypted 22H390 OS disk image')
    parser.add_argument('--output', type=Path, help='output packed DBRDISK1 seed (.dbr)')
    parser.add_argument('--unixnu', type=Path, default=DEFAULT_UNIXNU)
    parser.add_argument('--bytes', type=int, default=DEFAULT_DATA_BYTES,
                        help=f'logical Data container size in bytes (default: {DEFAULT_DATA_BYTES})')
    parser.add_argument('--build', default=DEFAULT_BUILD)
    parser.add_argument('--report', type=Path, help='optional JSON report path')
    parser.add_argument('--update-defconfig', type=Path,
                        help='update CONFIG_XNU_OWNER_DATA_VOLUME_UUID in this defconfig copy')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    if not args.os_dmg or not args.output:
        parser.error('--os-dmg and --output are required unless --self-test is used')
    build_seed(args.os_dmg, args.output, args.unixnu, args.bytes, args.build,
               args.report, args.update_defconfig)
    return 0


if __name__ == '__main__':
    sys.exit(main())
