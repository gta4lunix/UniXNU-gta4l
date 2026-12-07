#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the opt-in log window in a built kernel and its release wiring.

The kernel must contain the ring codec and the window plan, the writer must
tick once a second for a `gta4l-deadline` boot, and the release boot
arguments must not turn the window on: ``gta4l-log=1`` is a diagnostic
argument added per payload. The window geometry is pinned against the host
decoder and the TWRP pull script so the three cannot drift.

Read-only: it inspects symbols, sources and configuration.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tomllib

DEVICE = Path(__file__).resolve().parents[1]
NATIVE_SYMBOLS = ('_gta4l_log_plan_build', '_gta4l_log_sector',
                  '_gta4l_log_chunk_next', '_gta4l_log_header_encode',
                  '_gta4l_log_block_decode')


def nm_binary():
    for name in ('/usr/bin/llvm-nm', 'llvm-nm', 'nm'):
        found = shutil.which(name)
        if found:
            return found
    return None


def kernel_symbols(kernel):
    nm = nm_binary()
    if nm is None:
        raise SystemExit('no nm tool')
    output = subprocess.run([nm, str(kernel)], text=True,
                            capture_output=True, check=True).stdout
    names = set()
    for line in output.splitlines():
        fields = line.split()
        if len(fields) >= 3:
            names.add(fields[-1])
    return names


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--board', type=Path, default=DEVICE / 'board.toml')
    parser.add_argument('--tree', type=Path,
                        default=(DEVICE.parent / 'UniXNU' / 'out' / 'gta4l'
                                 / 'ipados-17.7.11-21H461' / 'gta4l' / 'tree'
                                 / '.cache' / 'xnu-work'))
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()

    blame = []
    report = {}

    symbols = kernel_symbols(args.kernel)
    missing = [name for name in NATIVE_SYMBOLS if name not in symbols]
    report['missing_symbols'] = missing
    if missing:
        blame.append('kernel misses ' + ', '.join(missing))

    source = (DEVICE / 'package' / 'Gta4lEmmcBlock.cpp').read_text()
    if ('PE_parse_boot_argn("gta4l-deadline"' not in source or
            'GTA4L_LOG_INTERVAL_MS 1000u' not in source):
        blame.append('writer has no one-second deadline tick')
    report['deadline_tick'] = 'GTA4L_LOG_INTERVAL_MS 1000u' in source

    board = tomllib.loads(args.board.read_text())
    boot_args = board.get('payload', {}).get('kernel_args', [])
    enabled = [argument for argument in boot_args
               if re.match(r'^gta4l-log=', argument)]
    report['release_arguments'] = enabled
    if enabled:
        blame.append('release boot arguments enable the window: '
                     + ', '.join(enabled))

    header = (DEVICE / 'package' / 'Gta4lLogRing.h').read_text()
    decoder = (DEVICE / 'scripts' / 'decode-gta4l-log.py').read_text()
    pull = (DEVICE / 'scripts' / 'pull-gta4l-log.sh').read_text()
    for text, needle, name in (
            (header, '#define GTA4L_LOG_WINDOW_BLOCKS 4096u',
             'header window size'),
            (decoder, 'WINDOW_BLOCKS = 4096', 'decoder window size'),
            (pull, 'count=4096', 'pull window blocks'),
            (pull, 'skip=$skip count=4096', 'pull exact window')):
        if needle not in text:
            blame.append('missing ' + name)
    report['window_blocks'] = 4096

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps({'pass': not blame,
                                         'blame': blame, **report},
                                        indent=2) + '\n')
    if blame:
        for line in blame:
            print('FAIL ' + line)
        return 1
    print('PASS log window: symbols, deadline tick, opt-in arguments '
          'and geometry')
    return 0


if __name__ == '__main__':
    sys.exit(main())
