#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Copy a tablet's own touch firmware into the gta4l firmware slot.

Boot images carry no Samsung firmware. Instead this writes a container to the
first 4 MiB of userdata's 1024 MiB reserve (package/Gta4lTouchFirmware.h):
the blobs are read from the tablet's vendor partition, the panel name comes
from the running command line, and the kernel accepts only blobs whose
SHA-256 is pinned in the source.

Run it in TWRP with the tablet as the only adb device:

    python3 install-gta4l-touch-firmware.py --adb "C:/platform-tools/adb.exe"

It writes userdata only, verifies the readback, and compares BOOT, RECOVERY,
EFS and sec_efs before and after. The Data store and the log window live in
the same reserve and are not touched: the slot starts where the store ends.
"""
import argparse
import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
# Standalone use (both files extracted from the zip) imports the sibling
# module; in the repository it lives under scripts/.
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE / 'scripts'))

import gta4l_touch_firmware as container  # noqa: E402

RESERVE_BLOCKS = 1024 * 1024 * 1024 // 4096
BLOCK = 4096
PARTITION = '/dev/block/by-name/userdata'
REMOTE_DIR = '/tmp/gta4l-touch-fw'
PROTECTED = ('boot', 'recovery', 'efs', 'sec_efs')


def digest(data):
    return hashlib.sha256(data).hexdigest()


def run(command, stdin=None):
    return subprocess.run(command, check=True, capture_output=True,
                          input=stdin, text=stdin is None)


class Device:
    def __init__(self, adb):
        self.adb = adb
        output = run([adb, 'devices']).stdout
        devices = re.findall(r'(?m)^(\S+)\s+recovery\s*$', output)
        if len(devices) != 1:
            raise RuntimeError(f'expected one recovery device, found {devices}')
        self.device_id = devices[0]

    def shell(self, script):
        return run([self.adb, '-s', self.device_id, 'shell', '-T', script]) \
            .stdout.strip()

    def push(self, local, remote):
        run([self.adb, '-s', self.device_id, 'push', str(local), remote])

    def pull(self, remote, local):
        run([self.adb, '-s', self.device_id, 'pull', remote, str(local)])


def preflight(device):
    checks = device.shell(
        'set -e; getprop ro.product.device; id -u; '
        f'readlink -f {PARTITION}; blockdev --getsize64 {PARTITION}'
    ).splitlines()
    if len(checks) != 4 or checks[0] not in ('gta4l', 'gta4lwifi') or \
            checks[1] != '0':
        raise RuntimeError('device or root does not match')
    # The partition can end inside a 4 KiB block (the SM-T505N does); the
    # kernel uses floor(sectors / 8) as well.
    return checks[2], int(checks[3])


def protected_hashes(device):
    names = ' '.join(PROTECTED)
    return device.shell(
        f'set -e; for p in {names}; do sha256sum /dev/block/by-name/$p; done')


def panel_name(device):
    cmdline = device.shell('tr " " "\\n" < /proc/cmdline')
    match = re.search(r'^msm_drm\.dsi_display0=qcom,mdss_dsi_(.+)_video:$',
                      cmdline, re.M)
    if not match:
        raise RuntimeError('the running command line names no display panel')
    return match.group(1)


def mounted_vendor(device):
    """Prefer the real vendor partition; TWRP's ramdisk copy is the fallback."""
    device.shell(f'mkdir -p {REMOTE_DIR}; '
                 'umount /tmp/gta4l-vendor 2>/dev/null; mkdir -p /tmp/gta4l-vendor')
    for fstype in ('ext4', 'erofs'):
        if device.shell(
                f'mount -t {fstype} -o ro'
                + (',noload' if fstype == 'ext4' else '')
                + ' /dev/block/mapper/vendor /tmp/gta4l-vendor 2>/dev/null; '
                  'echo $?' ) == '0':
            if device.shell('ls /tmp/gta4l-vendor/firmware >/dev/null 2>&1; '
                            'echo $?') == '0':
                return '/tmp/gta4l-vendor/firmware', True
            device.shell('umount /tmp/gta4l-vendor')
    return '/vendor/firmware', False


def collect(device, directory, into):
    names = device.shell(
        f'ls {directory} 2>/dev/null').split()
    wanted = [name for name in names
              if name.startswith(container.PREFIXES)
              and '_mp_' not in name and name.endswith('.bin')]
    if not wanted:
        raise RuntimeError(f'no firmware blobs in {directory}')
    paths = []
    for name in wanted:
        remote = f'{REMOTE_DIR}/{name}'
        device.shell(f'cp {directory}/{name} {remote}')
        local = into / name
        device.pull(remote, local)
        device.shell(f'rm -f {remote}')
        paths.append(local)
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--adb', default='adb')
    parser.add_argument('--package-out', metavar='FILE',
                        help='only build the container from --firmware-dir')
    parser.add_argument('--firmware-dir', metavar='DIR',
                        help='local blob directory for --package-out')
    parser.add_argument('--panel', help='override the panel from the command line')
    parser.add_argument('--dry-run', action='store_true',
                        help='read and build, but write nothing')
    args = parser.parse_args()

    if args.package_out:
        if not args.firmware_dir or not args.panel:
            parser.error('--package-out needs --firmware-dir and --panel')
        image = container.build(args.panel,
                                container.collect(args.firmware_dir))
        Path(args.package_out).write_bytes(image)
        print(f'{args.package_out}: {len(image)} bytes, panel {args.panel}')
        return 0

    device = Device(args.adb)
    partition, size = preflight(device)
    panel = args.panel or panel_name(device)
    before = protected_hashes(device)
    slot_block = size // BLOCK - RESERVE_BLOCKS
    if slot_block <= 0:
        raise RuntimeError(f'userdata size {size} leaves no reserve')

    with tempfile.TemporaryDirectory(prefix='gta4l-touch-fw-') as tmp:
        directory, real_vendor = mounted_vendor(device)
        try:
            paths = collect(device, directory, Path(tmp))
        finally:
            if real_vendor:
                device.shell('umount /tmp/gta4l-vendor')
        image = container.build(panel, paths)
        local = Path(tmp) / 'touch-fw.img'
        local.write_bytes(image)
        if args.dry_run:
            names = ', '.join(p.name for p in paths)
            print(f'DRY RUN panel {panel}: {len(image)} bytes would go to '
                  f'block {slot_block} ('
                  f'{"vendor" if real_vendor else "TWRP ramdisk"} copy)')
            print(f'blobs: {names}')
            print(f'sha256 {digest(image)}')
            return 0
        remote = f'{REMOTE_DIR}/touch-fw.img'
        device.push(local, remote)
        blocks = len(image) // BLOCK
        # Payload first, header block last: a power cut before the header
        # leaves the old container (or none), never a header for new bytes.
        device.shell(
            f'set -e; test "$(stat -c %s {remote})" = {len(image)}; '
            f'dd if={remote} of={partition} bs=4096 skip=1 '
            f'seek={slot_block + 1} count={blocks - 1} conv=fsync '
            f'status=none; sync; '
            f'dd if={remote} of={partition} bs=4096 skip=0 '
            f'seek={slot_block} count=1 conv=fsync status=none; '
            f'sync; rm -f {remote}')
        readback = device.shell(
            f'dd if={partition} bs=4096 skip={slot_block} '
            f'count={len(image) // BLOCK} status=none | sha256sum')
        if readback.split()[0] != digest(image):
            raise RuntimeError('firmware slot readback does not match')
    if protected_hashes(device) != before:
        raise RuntimeError('BOOT, RECOVERY, EFS or sec_efs changed')

    names = ', '.join(p.name for p in paths)
    print(f'panel {panel}: wrote {len(image)} bytes at block {slot_block} '
          f'({"vendor" if real_vendor else "TWRP ramdisk"} copy)')
    print(f'blobs: {names}')
    print(f'sha256 {digest(image)}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
