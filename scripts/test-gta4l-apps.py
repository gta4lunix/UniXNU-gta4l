#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static checks for the gta4l 18.7.12 seven-app addition.

The 18.7.12 kernel copies only the selected removable system app bundles
from the OS staged_system_apps directory into Data and overlays them
read-only over /Applications. No third-party app, addon or trust bundle is
part of the board; no kernel, image or device is touched.
"""
import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'patches' / 'xnu-11417' / 'gta4l-staged-apps.patch'
UNION = ROOT / 'patches' / 'xnu-11417' / 'gta4l-union-one-volume.patch'
SERIES18 = [ROOT / 'patches' / 'xnu' / 'series-18',
            ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = ROOT / 'patches' / 'xnu' / 'series'
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'
BOARD = ROOT / 'board.toml'
PREFLASH = ROOT / 'scripts' / 'check-gta4l-preflash.py'
ALLOWED = ['AppStore.app', 'Camera.app', 'Files.app', 'MobileSafari.app',
           'MobileSMS.app', 'Photos.app', 'VoiceMemos.app']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [PATCH, UNION, *SERIES18, SERIES17, DEFAULTS, BOARD, PREFLASH]
    for path in paths:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    patch = PATCH.read_text()
    for needle in (
            'native_staged_apps_allowed', 'AppStore.app', 'Camera.app',
            'Files.app', 'MobileSafari.app', 'MobileSMS.app', 'Photos.app',
            'VoiceMemos.app', 'staged_system_apps',
            'gta4l-apps-18-v1', 'gta4l-apps-18-ls-v7', 'GTA4L-APPS:',
            'native_gpu_addon_write', 'native_cryptex_os_view(p, scratch)',
            'native_staged_apps_migration_sentinel', '/private/var/datamigrator/migrate',
            'native_staged_apps_drop_ls_cache', 'com.apple.LaunchServices-',
            'cryptex=%d/%d', 'appsview=%d', 'placeholders=%d',
            'native_cryptex_os_bind(p, scratch, native_staged_apps_path, "/Applications", MNT_UNION)',
            'native_apps_view_mount', 'native_staged_apps_placeholders_status',
            '/private/var/ngpu/empty', '/System/Library/AppPlaceholders', 'GTA4L-UNION:',
            'NATIVE_STAGED_APPS_OWNER 501', 'top && !native_staged_apps_is_allowed'):
        assert needle in patch, needle
    added = '\n'.join(line[1:] for line in patch.splitlines()
                       if line.startswith('+') and not line.startswith('+++'))
    assert 'Compass.app' not in added
    assert 'Sileo' not in added and 'TrollStore' not in added
    assert 'SBShowNonDefaultSystemApps' not in added
    assert 'NGPUADD2' not in added and 'native_ram_block_gpu_addon' not in added
    assert 'native_staged_apps_addon' not in added
    assert 'native_staged_apps_bind' not in added
    assert 'mount(' not in added
    assert 'panic(' not in added
    union = UNION.read_text()
    for needle in ('bindfs_root_name', 'vfs_statfs(vnode_mount(vp))->f_mntonname',
                   'VATTR_IS_ACTIVE(args->a_vap, va_name)',
                   'VATTR_SET_SUPPORTED(vap, va_name)',
                   'bindfs_root_name(args->a_vap, args->a_vp)'):
        assert needle in union, needle
    def mountpoint_basename(path):
        end = len(path.rstrip('/'))
        start = path.rfind('/', 0, end) + 1
        return path[start:end] if end > start else None
    for path, expected in (('/Applications', 'Applications'),
                           ('/Applications/', 'Applications'),
                           ('/System/Library/AppPlaceholders', 'AppPlaceholders'),
                           ('/', None)):
        assert mountpoint_basename(path) == expected, path
    # Exactly the seven Apple staged app names in the kernel allowlist.
    allowed_block = added.split('native_staged_apps_allowed[] = {', 1)[1].split('};', 1)[0]
    names = sorted(re.findall(r'"([^"]+)"', allowed_block))
    assert names == sorted(ALLOWED), names
    for series in SERIES18:
        lines = [line.strip() for line in series.read_text().splitlines() if line.strip()]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        entry = 'device:patches/xnu-11417/gta4l-staged-apps.patch'
        assert entry in lines, series.name
        assert (lines[-1].endswith('gta4l-usb.patch') or
                (lines[-1].endswith('gta4l-wifi-probe.patch') and
                 lines[-2].endswith('gta4l-usb.patch')) or
                (lines[-1].endswith('gta4l-wifi-network-family.patch') and
                 lines[-2].endswith('gta4l-wifi-probe.patch') and
                 lines[-3].endswith('gta4l-usb.patch'))), series.name
        assert lines.index(entry) < lines.index('device:patches/xnu-11417/gta4l-union-one-volume.patch')
    lines17 = [line.strip() for line in SERIES17.read_text().splitlines() if line.strip() and not line.lstrip().startswith('#')]
    assert 'gta4l-staged-apps.patch' not in '\n'.join(lines17)
    defaults = [line.split('#', 1)[0].strip() for line in DEFAULTS.read_text().splitlines()]
    assert 'staged-apps=1' in defaults
    assert 'gta4l-staged-apps.patch' in PREFLASH.read_text() or 'test-gta4l-apps.py' in PREFLASH.read_text()
    print('PASS gta4l 18.7.12 apps: 7 Apple staged apps, no third-party addon; '
          '17 profile has no staged-apps patch')


if __name__ == '__main__':
    main()
