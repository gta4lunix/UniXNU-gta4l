#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static checks for the gta4l U4 native Apple USB pairing prerequisites.

Covers the ADT identity a Mac looks up in MobileDevice's device map (chip-id
from [payload.adt], board-id and security-domain from /chosen), the lock state
default (aks-sls=3, hardcoded in Gta4lKeyStoreProbe.cpp), the one-fsid statfs patch and the 18 prelink roots for
IOUSBDeviceFamily and AppleUSBDeviceMux. No kernel or device is touched.
"""
import argparse
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'board.toml'
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-union-statfs-fsid.patch'
PATCH18 = ROOT / 'patches' / 'xnu-11417' / 'gta4l-union-one-volume.patch'
SERIES = [ROOT / 'patches' / 'xnu' / 'series-18',
          ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = [ROOT / 'patches' / 'xnu' / 'series']
PROFILE = ROOT.parent / 'UniXNU' / 'profiles' / 'os' / 'ipados-18.7.12-22H390' / 'profile.toml'
PROFILE17 = ROOT.parent / 'UniXNU' / 'profiles' / 'os' / 'ipados-17.7.11-21H461' / 'profile.toml'
OS18 = 'ipados-18.7.12-22H390'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    for path in (BOARD, DEFAULTS, PATCH, PATCH18, *SERIES, *SERIES17):
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    board = tomllib.loads(BOARD.read_text())
    adt = board['payload']['adt']
    o18 = board['os_overrides'][OS18]
    assert int(adt['chip_id'], 16) == 0x8011, adt['chip_id']
    assert int(o18['payload']['adt']['chip_id'], 16) == 0x8010, o18['payload']['adt']['chip_id']
    chosen = board['adt']['chosen']['u32']
    assert chosen['board-id'] == 12 and chosen['security-domain'] == 1, chosen
    o18chosen = o18['adt']['chosen']['u32']
    assert o18chosen['board-id'] == 28 and o18chosen['security-domain'] == 1, o18chosen
    defaults = [line.split('#', 1)[0].strip() for line in DEFAULTS.read_text().splitlines()]
    assert not any(x.startswith(('aks=', 'aks-sls=', 'offline-key-events='))
                   for x in defaults), 'keystore defaults are hardcoded in code'
    keystore = (ROOT / 'package' / 'Gta4lKeyStoreProbe.cpp').read_text()
    assert 'unsigned value = 1;' in keystore and 'unsigned value = 3;' in keystore
    assert 'unsigned enabled = 1, state = 1, original = 0;' in keystore
    assert 'gta4l-key-fixture' in keystore
    cmd17 = board['payload']['kernel_args']
    assert 'aks-sls=3' in cmd17
    assert any(x.startswith('disable-jobs=') and 'com.apple.fairplayd.A2' in x
               for x in cmd17), '17 command line needs disable-jobs fairplayd.A2'
    roots = o18['kernel']['prelink']['roots']
    roots17 = board['kernel']['prelink']['roots']
    for name, value in (('18', roots), ('17', roots17)):
        assert 'com.apple.iokit.IOUSBDeviceFamily' in value, name
        assert 'com.apple.driver.AppleUSBDeviceMux' in value, name
    if PROFILE.is_file():
        prof = tomllib.loads(PROFILE.read_text())
        expected = prof['kernel']['prelink']['roots']
        assert roots[:len(expected)] == expected, '18 prelink roots must keep the profile roots'
        assert roots[len(expected):] == ['com.apple.iokit.IOUSBDeviceFamily',
                                         'com.apple.driver.AppleUSBDeviceMux',
                                         'com.apple.iokit.IONetworkingFamily']
    if PROFILE17.is_file():
        prof = tomllib.loads(PROFILE17.read_text())
        expected = prof['kernel']['prelink']['roots']
        assert roots17[:len(expected)] == expected, '17 prelink roots must keep the profile roots'
        assert roots17[len(expected):] == ['com.apple.iokit.IOUSBDeviceFamily',
                                           'com.apple.driver.AppleUSBDeviceMux',
                                           'com.apple.iokit.IONetworkingFamily']
    patch = PATCH.read_text()
    assert 'sfs->f_fsid = mp->mnt_vnodecovered->v_mount->mnt_vfsstat.f_fsid;' in patch
    assert 'MNT_UNION' in patch and 'MNT_ROOTFS' in patch
    patch18 = PATCH18.read_text()
    assert 'native_union_identity' in patch18
    assert 'native_apps_view_mount' in patch18 and 'mp == native_apps_view_mount' in patch18
    assert 'MNT_UNION' in patch18 and 'MNT_ROOTFS' in patch18
    for series in SERIES:
        lines = series.read_text().splitlines()
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert 'device:patches/xnu-11417/gta4l-union-one-volume.patch' in lines, series.name
        assert 'device:patches/xnu/gta4l-union-statfs-fsid.patch' not in lines, series.name
        assert (lines[-1].endswith('gta4l-usb.patch') or
                (lines[-1].endswith('gta4l-wifi-probe.patch') and
                 lines[-2].endswith('gta4l-usb.patch')) or
                (lines[-1].endswith('gta4l-wifi-network-family.patch') and
                 lines[-2].endswith('gta4l-wifi-probe.patch') and
                 lines[-3].endswith('gta4l-usb.patch'))
        ), f'{series.name}: USB patch must precede the Wi-Fi probe patch'
        assert lines.index('device:patches/xnu-11417/gta4l-union-one-volume.patch') < lines.index(
            'device:patches/xnu/gta4l-reset.patch'), series.name
    for series in SERIES17:
        lines = [l for l in series.read_text().splitlines()
                 if l.strip() and not l.startswith('#')]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert 'gta4l-union-statfs-fsid.patch' in lines, series.name
        assert 'gta4l-options-nvram.patch' in lines, series.name
        assert lines[-5:] == [
            'device:patches/xnu-10063/gta4l-usb.patch',
            'device:patches/xnu/gta4l-wifi-probe.patch',
            'device:patches/xnu-10063/gta4l-wifi-supplicant-mount.patch',
            'device:patches/xnu-10063/gta4l-interface-namer.patch',
            'device:patches/xnu-10063/gta4l-wifi-network-family.patch',
        ], series.name
        assert lines.index('gta4l-union-statfs-fsid.patch') < lines.index(
            'device:patches/xnu-10063/gta4l-reset.patch'), series.name
    print('PASS gta4l U4 pairing: chip-id 0x8010/0x8011, board-id/security-domain, '
          'aks-sls=3, union statfs fsid, USB device prelink roots (17/18)')


if __name__ == '__main__':
    main()
