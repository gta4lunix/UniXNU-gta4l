#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Guard the board-owned entry-probe and panic-screen patcher.

The payload step patches a copy of the kernel before sealing it. The board
owns its patcher because the stage-2 paint has to stay small enough for the
panic screen that shares the cave. A silent change to that patcher produced a
kernel that crashed at handoff, so this test pins the output for a kernel
that booted and otherwise checks determinism and edit size.

Usage:
    python3 scripts/test-gta4l-probe-output.py [--kernel PATH]

Host-only. The kernel copy is patched in a temporary directory.
"""
import argparse
import hashlib
import os
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHARED = ROOT.parent / 'UniXNU'
UEFI = ROOT.parent / 'Mu-Silicium'
SCRIPT = ROOT / 'scripts' / 'patch-gta4l-entry-probe.py'
DEFAULT_KERNEL = (SHARED / 'out' / 'gta4l' / 'ipados-17.7.11-21H461' /
                  'gta4l' / 'kernel' / 'kernel.macho')

# kernel SHA-256 -> patched SHA-256 for a patched kernel booted on hardware.
KNOWN = {
    '336d6ae717f82b5022b78b78b635b7d1baec95a61f0ab607c0fe8b8fad4e5160':
        '13fd3502436d9626771887d11fd6304454fbc09429f5cafa99f3d910d8f13e14',
}
ARGS = ['--panic-screen', '--no-reset']
BOARD = ROOT / 'board.toml'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def patch(target):
    env = dict(os.environ, PYTHONPATH=str(SHARED / 'scripts'),
               UNIXNU_UEFI=str(UEFI))
    args = list(ARGS)
    if BOARD.is_file():
        cave = tomllib.loads(BOARD.read_text()).get(
            'payload', {}).get('entry_probe_panic_cave')
        if cave:
            args += ['--panic-cave', str(cave)]
    return subprocess.run([sys.executable, '-B', str(SCRIPT), str(target), *args],
                          cwd=SHARED, env=env, text=True, capture_output=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, default=DEFAULT_KERNEL)
    args = parser.parse_args()
    if not args.kernel.is_file():
        print('SKIP: kernel is not built')
        return 0
    source = sha(args.kernel)
    with tempfile.TemporaryDirectory(prefix='gta4l-probe-') as directory:
        first = Path(directory) / 'first.macho'
        second = Path(directory) / 'second.macho'
        first.write_bytes(args.kernel.read_bytes())
        second.write_bytes(args.kernel.read_bytes())
        for target in (first, second):
            result = patch(target)
            if result.returncode != 0:
                print('FAIL: patcher rejected the kernel:\n' + result.stderr[-2000:])
                return 1
        if first.read_bytes() != second.read_bytes():
            print('FAIL: patcher is not deterministic')
            return 1
        before, after = args.kernel.read_bytes(), first.read_bytes()
        if len(before) != len(after):
            print('FAIL: patcher changed the kernel size')
            return 1
        changed = sum(1 for a, b in zip(before, after) if a != b)
        if not changed:
            print('FAIL: patcher changed nothing')
            return 1
        if changed > 4096:
            print(f'FAIL: patcher changed {changed} bytes, expected cave-sized edits')
            return 1
        expected = KNOWN.get(source)
        if expected is not None and sha(first) != expected:
            print('FAIL: patched kernel is not the booted one '
                  f'({sha(first)[:12]} != {expected[:12]})')
            return 1
    state = 'pinned' if expected else 'deterministic, kernel not in the known set'
    print(f'PASS gta4l probe guard: {changed} bytes patched, {state}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
