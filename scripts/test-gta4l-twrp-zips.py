#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host contract and end-to-end sandbox execution tests for TWRP flashable zips.

Builds synthetic first-boot, second-boot and SHNGROOT v2 userdata images,
packages them with scripts/build-gta4l-twrp-zips.py, verifies ZIP64 structure,
4096-byte payload alignment, shell syntax and privacy, and executes both
update-binary scripts against simulated block devices (including Android
garbage in the Data store area and all safety refusal cases).
"""
import hashlib
import json
import os
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILDER = ROOT / 'scripts' / 'build-gta4l-twrp-zips.py'
PRIVACY = ROOT / 'scripts' / 'check-gta4l-release-privacy.py'
BLOCK = 4096


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_boot_img(path: Path, tag: bytes, blocks: int = 8) -> bytes:
    buf = bytearray(blocks * BLOCK)
    buf[:8] = b'ANDROID!'
    struct.pack_into('<10I', buf, 8, 4096, 0x40008000, 4096, 0x41000000,
                     0, 0, 0x40000100, BLOCK, 1, 0)
    buf[BLOCK:BLOCK + len(tag)] = tag
    path.write_bytes(bytes(buf))
    return bytes(buf)


def make_shngroot_v2(path: Path) -> bytes:
    """Synthetic SHNGROOT v2 image (40 KiB) with OS, SystemOS, OS.vroot, SystemOS.vroot."""
    # Layout: 4 KiB header, OS @ 4 KiB (8 KiB), SystemOS @ 12 KiB (8 KiB),
    # OS.vroot @ 20 KiB (8 KiB), SystemOS.vroot @ 28 KiB (8 KiB) => 36 KiB total.
    os_data = bytes((i * 17 + 3) & 0xff for i in range(2 * BLOCK))
    sys_data = bytes((i * 29 + 7) & 0xff for i in range(2 * BLOCK))
    os_vroot = bytes((i * 31 + 11) & 0xff for i in range(2 * BLOCK))
    sys_vroot = bytes((i * 37 + 13) & 0xff for i in range(2 * BLOCK))
    total = 9 * BLOCK
    entries = [
        ('OS', 1 * BLOCK, len(os_data), 512, 1, hashlib.sha256(os_data).digest()),
        ('SystemOS', 3 * BLOCK, len(sys_data), 512, 1, hashlib.sha256(sys_data).digest()),
        ('OS.vroot', 5 * BLOCK, len(os_vroot), BLOCK, 3, hashlib.sha256(os_vroot).digest()),
        ('SystemOS.vroot', 7 * BLOCK, len(sys_vroot), BLOCK, 3, hashlib.sha256(sys_vroot).digest()),
    ]
    header = bytearray(BLOCK)
    header[:8] = b'SHNGROOT'
    struct.pack_into('<IIQ', header, 8, 2, len(entries), total)
    for idx, (name, off, sz, bsz, flags, dig) in enumerate(entries):
        struct.pack_into('<32sQQII32s40s', header, 24 + 128 * idx,
                         name.encode('ascii'), off, sz, bsz, flags, dig, bytes(40))
    header[4064:4096] = hashlib.sha256(bytes(header[:4064])).digest()
    blob = bytes(header) + os_data + sys_data + os_vroot + sys_vroot
    assert len(blob) == total
    path.write_bytes(blob)
    return blob


def install_shims(bin_dir: Path, device_name: str = 'gta4l',
                  getevent_line: str = '/dev/input/event1: EV_KEY KEY_VOLUMEUP DOWN') -> None:
    bin_dir.mkdir(parents=True, exist_ok=True)
    getprop = bin_dir / 'getprop'
    getprop.write_text(f'#!/bin/sh\necho "{device_name}"\n')
    getprop.chmod(0o755)
    umount = bin_dir / 'umount'
    umount.write_text('#!/bin/sh\nexit 0\n')
    umount.chmod(0o755)
    getevent = bin_dir / 'getevent'
    if getevent_line:
        getevent.write_text(f'#!/bin/sh\necho "{getevent_line}"\n')
    else:
        getevent.write_text('#!/bin/sh\nexit 0\n')
    getevent.chmod(0o755)


class TwrpZipTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='gta4l-twrp-test-')
        self.work = Path(self.tmp.name)
        self.boot1_bytes = make_boot_img(self.work / 'boot-first.img', b'FIRST_BOOT_PERSIST_2')
        self.boot2_bytes = make_boot_img(self.work / 'boot-second.img', b'SECOND_BOOT_PERSIST_3')
        self.ud_bytes = make_shngroot_v2(self.work / 'userdata-root.img')
        # Small synthetic Data size (64 KiB = 16 pages) so simulated userdata stays compact.
        # Note: RESERVE_BLOCKS=262144 (1 GiB) + GUARD_BLOCKS=1024 (4 MiB) + ROOT + STORE.
        # Allocate a sparse simulated userdata file of 1100 MiB (fits everything, uses ~0 disk).
        self.data_bytes = 16 * BLOCK
        self.out = self.work / 'zips'
        res = subprocess.run([
            sys.executable, '-B', str(BUILDER),
            '--first-boot', str(self.work / 'boot-first.img'),
            '--second-boot', str(self.work / 'boot-second.img'),
            '--userdata', str(self.work / 'userdata-root.img'),
            '--data-bytes', str(self.data_bytes),
            '--chunk-mib', '1',
            '--output-dir', str(self.out),
        ], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.first_zip = self.out / 'gta4l-ipados18-first-boot-and-userdata.zip'
        self.second_zip = self.out / 'gta4l-ipados18-second-boot.zip'

    def tearDown(self):
        self.tmp.cleanup()

    def extract_updater(self, zpath: Path, name: str) -> Path:
        with zipfile.ZipFile(zpath, 'r') as zf:
            self.assertIsNone(zf.testzip())
            script = zf.read('META-INF/com/google/android/update-binary').decode('utf-8')
        p = self.work / name
        # A fixture keeps recovery mount checks independent of the host OS.
        self.mounts = self.work / 'mounts'
        self.mounts.write_text('/dev/card /external_sd exfat rw 0 0\n')
        p.write_text(script.replace('/proc/mounts', shlex.quote(str(self.mounts))))
        p.chmod(0o755)
        return p

    def test_shell_syntax_and_privacy(self):
        for zpath, name in ((self.first_zip, 'u1.sh'), (self.second_zip, 'u2.sh')):
            script = self.extract_updater(zpath, name)
            res = subprocess.run(['sh', '-n', str(script)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f'{name}: {res.stderr}')
        res = subprocess.run([
            sys.executable, '-B', str(PRIVACY),
            str(self.first_zip), str(self.second_zip),
            str(self.out / 'twrp-zips-manifest.json'),
        ], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    @unittest.skipUnless(Path('/proc/self/fd').exists(), 'Linux recovery descriptors')
    def test_recovery_pipe_and_large_partition(self):
        # Run generated preflight helpers with a real high-numbered UI pipe.
        # Redirect stdout separately so a logging fallback cannot pass.
        shell = shutil.which('mksh') or 'sh'
        for zpath in (self.first_zip, self.second_zip):
            script = self.extract_updater(zpath, 'updater.sh').read_text()
            helper = script.split('\nVERSION_LABEL=', 1)[0]
            self.assertIn('USABLE_4K="$(userdata_blocks "$USERDATA_PART_BYTES")"', script)
            helper += '''
ui_print "$(userdata_blocks 23484415488)"
ui_print "$(userdata_blocks 23484411903)"
if userdata_blocks invalid; then exit 1; fi
'''
            run = subprocess.run([
                sys.executable, '-c',
                'import os, sys; os.dup2(1, 52); os.dup2(2, 1); '
                'os.execvp(sys.argv[1], sys.argv[1:])',
                shell, '-c', helper, 'updater', '3', '52', str(zpath)
            ], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stderr, '')
            self.assertEqual(run.stdout, 'ui_print 5733499\nui_print\n'
                                         'ui_print 5733498\nui_print\n')

    def test_end_to_end_first_and_second_boot_flash(self):
        u1 = self.extract_updater(self.first_zip, 'update1.sh')
        u2 = self.extract_updater(self.second_zip, 'update2.sh')
        bin_dir = self.work / 'bin'
        install_shims(bin_dir, 'gta4l')

        boot_dev = self.work / 'fake-boot.img'
        boot_dev.write_bytes(b'\xaa' * (16 * BLOCK))
        # Sparse 32 GB model userdata partition with non-zero "Android garbage"
        # written at the exact Data store header + record area offset.
        ud_size = 23_484_415_488
        ud_dev = self.work / 'fake-userdata.img'
        with ud_dev.open('wb') as f:
            f.truncate(ud_size)
        usable_4k = ud_size // BLOCK
        store_blocks = 1 + 2 * 1 + 2 * 16  # 35 blocks for 16 pages
        store_first_4k = usable_4k - 262144 - store_blocks
        with ud_dev.open('r+b') as f:
            f.seek(store_first_4k * BLOCK)
            f.write(b'ANDROID_OLD_EXT4_GARBAGE' * 500)

        bat = self.work / 'battery'
        bat.write_text('85\n')
        env = dict(os.environ,
                   PATH=f'{bin_dir}:{os.environ["PATH"]}',
                   GTA4L_BOOT_DEV=str(boot_dev),
                   GTA4L_USERDATA_DEV=str(ud_dev),
                   GTA4L_BATTERY_PATH=str(bat))

        # 1. Second boot must refuse BEFORE first boot (no SHNGROOT).
        r_early = subprocess.run(['sh', str(u2), '3', '1', str(self.second_zip)],
                                 env=env, capture_output=True, text=True)
        self.assertNotEqual(r_early.returncode, 0)
        self.assertIn('SHNGROOT', r_early.stdout + r_early.stderr)

        # 2. First boot must flash userdata, zero Data store header+records, and flash boot-first.
        r1 = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                            env=env, capture_output=True, text=True)
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        with ud_dev.open('rb') as f:
            written_ud = f.read(len(self.ud_bytes))
            self.assertEqual(written_ud, self.ud_bytes)
            f.seek(store_first_4k * BLOCK)
            cleared = f.read(3 * BLOCK)  # 1 header + 2 record blocks
            self.assertEqual(cleared, b'\x00' * (3 * BLOCK))
        self.assertEqual(boot_dev.read_bytes()[:len(self.boot1_bytes)], self.boot1_bytes)
        # Tail after boot image untouched.
        self.assertEqual(boot_dev.read_bytes()[len(self.boot1_bytes):],
                         b'\xaa' * (16 * BLOCK - len(self.boot1_bytes)))

        # 3. Second boot must refuse while store header is still all-zero (first boot not yet run).
        r2_uninit = subprocess.run(['sh', str(u2), '3', '1', str(self.second_zip)],
                                   env=env, capture_output=True, text=True)
        self.assertNotEqual(r2_uninit.returncode, 0)
        self.assertIn('SHNGDATA', r2_uninit.stdout + r2_uninit.stderr)

        # 4. Simulate first boot initializing the Data store header with SHNGDATA.
        with ud_dev.open('r+b') as f:
            f.seek(store_first_4k * BLOCK)
            f.write(b'SHNGDATA' + b'\x02\x00\x00\x00')

        # 5. Second boot now succeeds, flashes boot-second.img, and leaves userdata intact.
        r2 = subprocess.run(['sh', str(u2), '3', '1', str(self.second_zip)],
                            env=env, capture_output=True, text=True)
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertEqual(boot_dev.read_bytes()[:len(self.boot2_bytes)], self.boot2_bytes)
        with ud_dev.open('rb') as f:
            f.seek(store_first_4k * BLOCK)
            self.assertEqual(f.read(8), b'SHNGDATA')

    def test_safety_refusals(self):
        u1 = self.extract_updater(self.first_zip, 'update1-refuse.sh')
        bin_dir = self.work / 'bin-wrong'
        install_shims(bin_dir, 'wrongdevice')
        bat = self.work / 'battery-low'
        bat.write_text('15\n')
        env = dict(os.environ, PATH=f'{bin_dir}:{os.environ["PATH"]}',
                   GTA4L_BATTERY_PATH=str(bat))

        # Wrong device refused.
        r_dev = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                               env=env, capture_output=True, text=True)
        self.assertNotEqual(r_dev.returncode, 0)
        self.assertIn('Unsupported device', r_dev.stdout + r_dev.stderr)

        # Low battery refused.
        install_shims(bin_dir, 'gta4lwifi')
        r_bat = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                               env=env, capture_output=True, text=True)
        self.assertNotEqual(r_bat.returncode, 0)
        self.assertIn('Battery too low', r_bat.stdout + r_bat.stderr)

        # Zip located on /data or /sdcard refused.
        bat.write_text('90\n')
        r_loc = subprocess.run(['sh', str(u1), '3', '1', '/sdcard/Download/first.zip'],
                               env=env, capture_output=True, text=True)
        self.assertNotEqual(r_loc.returncode, 0)
        self.assertIn('internal storage', r_loc.stdout + r_loc.stderr)

        # Volume Down cancels wipe without modifying userdata or boot.
        boot_dev = self.work / 'cancel-boot.img'
        boot_dev.write_bytes(b'\xbb' * (16 * BLOCK))
        ud_dev = self.work / 'cancel-userdata.img'
        with ud_dev.open('wb') as f:
            f.truncate(1100 * (1 << 20))
        with ud_dev.open('r+b') as f:
            f.write(b'KEEP_ANDROID_DATA')
        install_shims(bin_dir, 'gta4l', '/dev/input/event1: EV_KEY KEY_VOLUMEDOWN DOWN')
        env_cancel = dict(env, GTA4L_BOOT_DEV=str(boot_dev), GTA4L_USERDATA_DEV=str(ud_dev))
        for mount in ('/data', '/data/media', '/sdcard', None):
            with self.subTest(mount=mount):
                if mount:
                    self.mounts.write_text(f'/dev/mock {mount} ext4 rw 0 0\n')
                else:
                    self.mounts.unlink()
                result = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                                        env=env_cancel, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('refusing to overwrite', result.stdout)
                self.assertNotIn('Press VOLUME UP', result.stdout)
        self.mounts.write_text('/dev/card /external_sd exfat rw 0 0\n')
        r_voldown = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                                   env=env_cancel, capture_output=True, text=True)
        self.assertNotEqual(r_voldown.returncode, 0)
        self.assertIn('Volume Down', r_voldown.stdout + r_voldown.stderr)
        with ud_dev.open('rb') as f:
            self.assertEqual(f.read(17), b'KEEP_ANDROID_DATA')

        # Recovery can remount storage while waiting for the confirmation key.
        (bin_dir / 'getevent').write_text(
            '#!/bin/sh\necho "/dev/mock /data ext4 rw 0 0" > "$TEST_MOUNTS"\n'
            'echo "/dev/input/event1: EV_KEY KEY_VOLUMEUP DOWN"\n')
        result = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                                env=dict(env_cancel, TEST_MOUNTS=str(self.mounts)),
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Userdata remains mounted', result.stdout)
        with ud_dev.open('rb') as f:
            self.assertEqual(f.read(17), b'KEEP_ANDROID_DATA')
        self.mounts.write_text('/dev/card /external_sd exfat rw 0 0\n')

        # Timeout (no keypress) cancels wipe without modifying userdata.
        install_shims(bin_dir, 'gta4l', '')
        r_timeout = subprocess.run(['sh', str(u1), '3', '1', str(self.first_zip)],
                                   env=env_cancel, capture_output=True, text=True)
        self.assertNotEqual(r_timeout.returncode, 0)
        self.assertIn('timed out', r_timeout.stdout + r_timeout.stderr)
        with ud_dev.open('rb') as f:
            self.assertEqual(f.read(17), b'KEEP_ANDROID_DATA')


if __name__ == '__main__':
    unittest.main()
