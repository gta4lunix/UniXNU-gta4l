#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the S5z2 pre-flash gates and bind the result to the exact images.

The report is written to ``--out``.  The flash helper must refuse unless the
report says every gate passed and the BOOT/kernel hashes it recorded still
match the files being written.  There is no override.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tomllib

DEVICE = Path(__file__).resolve().parents[1]
IN_TREE = (DEVICE / 'kits/XnuPrelink/native_prelink.py').is_file()
if IN_TREE:
    TREE = DEVICE.parent / 'kernel'
else:
    TREE = (DEVICE.parent / 'UniXNU/out/gta4l/ipados-17.7.11-21H461'
            '/gta4l/tree')

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--kernel', type=Path, required=True)
parser.add_argument('--boot', type=Path, required=True)
parser.add_argument('--payload', type=Path, required=True)
parser.add_argument('--audit', type=Path, required=True)
parser.add_argument('--negative-source', type=Path, required=True,
                    help='saved pre-fix kern_exec.c for the G1 control')
parser.add_argument('--seed', type=Path,
                    help='packed Data seed when the rung changes it')
parser.add_argument('--seed-manifest', type=Path,
                    help='S5z4 target metadata manifest')
parser.add_argument('--seed-report', type=Path,
                    help='macOS repair report for the seed')
parser.add_argument('--seed-build-report', type=Path,
                    help='seed-build.json recorded by the payload')
parser.add_argument('--seed-variant-manifest', type=Path,
                    help='S5z23+: seed.json with the rung-specific tree')
parser.add_argument('--skip-setup-additions', type=Path,
                    help='emitted S5z5 additions directory')
parser.add_argument('--skip-setup-base-seed', type=Path,
                    help='S5z4 seed the S5z5 seed was built from')
parser.add_argument('--skip-setup-base-manifest', type=Path,
                    help='S5z4 seed metadata manifest')
parser.add_argument('--source-manifest', type=Path,
                    help='S5z11+: sha256 of each patched prepared source, from the fixed point')
parser.add_argument('--payload-report', type=Path,
                    help='S5z11+: payload build report carrying payload_kernel_sha256')
parser.add_argument('--text-fixup-cache', type=Path,
                    help='S5z22: extracted dyld cache directory for the original-byte check')
parser.add_argument('--release', action='store_true',
                    help='the payload and boot image come from unixnu release: '
                         'read payload.json and --package-manifest instead of '
                         'the diagnostic .img.manifest.json')
parser.add_argument('--package-manifest', type=Path,
                    help='$OUT/package.manifest.json written by release')
parser.add_argument('--no-entry-bars', action='store_true',
                    help='embedded kernel keeps entry and MMU hook words unchanged')
parser.add_argument('--rung', required=True)
parser.add_argument('--out', type=Path, required=True)
args = parser.parse_args()


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(name, command):
    result = subprocess.run(command, cwd=DEVICE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    entry = {'name': name, 'command': command, 'returncode': result.returncode,
             'pass': result.returncode == 0,
             'tail': result.stdout.strip().splitlines()[-6:]}
    if not entry['pass']:
        print(f'FAIL {name}')
        for line in entry['tail']:
            print('  ' + line)
    else:
        print(f'PASS {name}')
    return entry


gates = []
gates.append(run('G1-format', [
    sys.executable, '-B', 'scripts/check-gta4l-format.py',
    '--json', str(args.out.with_suffix('.format.json'))]))
gates.append(run('G1-negative-control', [
    sys.executable, '-B', 'scripts/check-gta4l-format.py', '--expect-fail',
    '--source', f'kern_exec.c={args.negative_source}']))
gates.append(run('G3-pairing-and-G4-render', [
    sys.executable, '-B', 'scripts/test-gta4l-panic-bound.py']))
gates.append(run('display-diagnostics', [
    sys.executable, '-B', 'scripts/test-gta4l-display-diagnostics.py']))
gates.append(run('panic-format', [
    sys.executable, '-B', 'scripts/test-gta4l-panic-format.py']))
gates.append(run('storage-abi-test', [
    sys.executable, '-B', 'scripts/test-gta4l-storage-abi.py',
    '--artifacts', str(args.audit), '--kernel', str(args.kernel.resolve())]))
gates.append(run('payload-builder-self-test', [
    sys.executable, '-B', 'scripts/test-gta4l-diagnostic-payload.py']))
gates.append(run('packager-self-test', [
    sys.executable, '-B', 'scripts/test-gta4l-diagnostic-package.py']))
gates.append(run('boot-image-self-test', [
    sys.executable, '-B', 'scripts/test-gta4l-boot-image.py']))
gates.append(run('display-post-link', [
    sys.executable, '-B', 'scripts/check-gta4l-legacy-display.py',
    '--kernel', str(args.kernel),
    '--source-root', str(TREE),
    '--build', str(TREE / 'build/native-legacy-display'),
    '--require-key-store',
    '--output', str(args.out.with_suffix('.display.json'))]))
if args.release:
    if not args.package_manifest:
        raise SystemExit('--release requires --package-manifest')
    if not args.seed_manifest:
        raise SystemExit('--release requires --seed-manifest to bind the '
                         'payload to the packed Data seed')
    manifest = json.loads(
        args.payload.with_name('payload.json').read_text())
    package_manifest = json.loads(args.package_manifest.read_text())
    data_seed = json.loads(args.seed_manifest.read_text())
else:
    manifest = json.loads(args.payload.with_suffix(
        '.img.manifest.json').read_text())
    package_manifest = None
    data_seed = manifest.get('data_seed') or {}
seed_args = (args.seed, args.seed_manifest, args.seed_report,
             args.seed_build_report)
if any(seed_args) and not all(seed_args):
    raise SystemExit('provide --seed, --seed-manifest, --seed-report and '
                     '--seed-build-report together')
rung = args.rung.lower()
seed_rung = rung.startswith(('s5z5', 's5z6', 's5z7', 's5z8', 's5z9', 's5z10', 's5z11',
                             's5z12', 's5z13', 's5z14', 's5z15', 's5z16', 's5z17', 's5z18', 's5z19', 's5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'))
if rung.startswith('s5z4') and not all(seed_args):
    raise SystemExit('S5z4 requires the seed metadata gate')
skip_args = (args.skip_setup_additions, args.skip_setup_base_seed,
             args.skip_setup_base_manifest)
if any(skip_args) and not all(skip_args):
    raise SystemExit('provide --skip-setup-additions, --skip-setup-base-seed '
                     'and --skip-setup-base-manifest together')
if seed_rung and not (all(seed_args) and all(skip_args)):
    raise SystemExit('S5z5-S5z23 requires seed metadata, skip-setup and base '
                     'arguments')
gates.append(run('s5z6-census-variant-self-test', [
    sys.executable, '-B', 'scripts/test-gta4l-s5z6-census-variant.py',
    '--require']))
gates.append(run('census-bounded-walk-runtime', [
    sys.executable, '-B', 'scripts/test-gta4l-census-walk.py', '--require']))
gates.append(run('census-owner-runtime', [
    sys.executable, '-B', 'scripts/test-gta4l-census-owner.py', '--require']))
gates.append(run('s5z34-instructions', [
    sys.executable, '-B', 'scripts/test-gta4l-s5z34.py',
    '--tree', str(TREE / '.cache/xnu-work'), '--require']))
gates.append(run('s5z35-cpufreq', [
    sys.executable, '-B', 'scripts/test-gta4l-s5z35.py',
    '--tree', str(TREE / '.cache/xnu-work'), '--require']))
gates.append(run('s5z36-timing', [
    sys.executable, '-B', 'scripts/test-gta4l-s5z36.py',
    '--tree', str(TREE / '.cache/xnu-work'), '--require']))
gates.append(run('s5z37-readahead', [
    sys.executable, '-B', 'scripts/test-gta4l-s5z37.py',
    '--tree', str(TREE / '.cache/xnu-work'), '--require']))
gates.append(run('pcore-preference', [
    sys.executable, '-B', 'scripts/test-gta4l-pcore-preference.py',
    '--tree', str(TREE / '.cache/xnu-work'), '--require']))
gates.append(run('boot-args-defaults', [
    sys.executable, '-B', 'scripts/test-gta4l-boot-args.py', '--require']))
gates.append(run('battery', [
    sys.executable, '-B', 'scripts/test-gta4l-battery.py', '--require']))
gates.append(run('staged-apps', [
    sys.executable, '-B', 'scripts/test-gta4l-apps.py', '--require']))
gates.append(run('persona-data', [
    sys.executable, '-B', 'scripts/test-gta4l-persona-data.py', '--require']))
gates.append(run('log-window-self-test', [
    sys.executable, '-B', 'scripts/test-gta4l-log-ring.py']))
gates.append(run('log-window-kernel', [
    sys.executable, '-B', 'scripts/check-gta4l-log-window.py',
    '--kernel', str(args.kernel),
    '--tree', str(TREE / '.cache/xnu-work'),
    '--json', str(args.out.with_suffix('.log-window.json'))]))
if rung.startswith(('t1', 't2')):
    gates.append(run('t1-touch', [
        sys.executable, '-B', 'scripts/test-gta4l-himax-t1.py', '--require']))
    gates.append(run('t1-protocol', [
        sys.executable, '-B', 'scripts/test-gta4l-himax-touch.py',
        '--require']))
if rung.startswith('t2'):
    gates.append(run('t2-touch', [
        sys.executable, '-B', 'scripts/test-gta4l-himax-t2.py', '--require']))
    gates.append(run('t2-hid-abi', [
        sys.executable, '-B', 'scripts/check-gta4l-hid-abi.py',
        '--kernel', str(args.kernel)]))
if rung.startswith(('s5z11', 's5z12', 's5z13', 's5z14', 's5z15', 's5z16',
                     's5z17', 's5z18', 's5z19', 's5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37')):
    if not (args.source_manifest and args.payload_report):
        raise SystemExit('S5z11-S5z20 requires --source-manifest and '
                         '--payload-report')
    prefix = next((name for name in ('s5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37', 's5z28', 's5z27', 's5z26', 's5z25', 's5z24', 's5z23', 's5z22', 's5z21', 's5z20', 's5z19', 's5z18', 's5z17', 's5z16', 's5z15', 's5z14',
                                      's5z13', 's5z12', 's5z11')
                   if rung.startswith(name)), 's5z11')
    label_name = ('s5z26' if prefix in ('s5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37') else
                  's5z22' if prefix == 's5z23' else
                  's5z17' if prefix == 's5z18' else prefix)
    label_ok = f'gta4l {label_name}:'.encode() in args.kernel.read_bytes()
    print(('PASS' if label_ok else 'FAIL') + f' {prefix}-kernel-label')
    if prefix == 's5z18':
        print('NOTE s5z18 reuses the s5z17 kernel and label')
    if prefix == 's5z23':
        print('NOTE s5z23 reuses the s5z22 kernel and label')
    gates.append({'name': f'{prefix}-kernel-label', 'pass': label_ok, 'tail': []})
    if prefix in ('s5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        timer_args = [sys.executable, '-B', 'scripts/test-gta4l-s5z26.py',
            '--tree', str(TREE / '.cache/xnu-work'), '--require']
        if prefix == 's5z27':
            timer_args.append('--reuse-kernel')
        if prefix in ('s5z28', 's5z29', 's5z30', 's5z31'):
            timer_args.append('--timer-only')
        gates.append(run(f'{prefix}-armcpu-timer', timer_args))
    if prefix in ('s5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37',):
        gates.append(run(f'{prefix}-smp-wiring', [
            sys.executable, '-B', 'scripts/test-gta4l-s5z32-smp.py',
            '--tree', str(TREE / '.cache/xnu-work'), '--cpus', '4' if prefix == 's5z32' else '8',
            '--require']))
    if prefix in ('s5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        gates.append(run('s5z25-console-base', [
            sys.executable, '-B', 'scripts/test-gta4l-console-base.py',
            '--source', str(TREE / '.cache/xnu-work'), '--require']))
    if prefix in ('s5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        gates.append(run('transfer-reason-runtime', [
            sys.executable, '-B', 'scripts/test-gta4l-transfer-reason.py',
            '--require']))
    if prefix in ('s5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        hook_args = [sys.executable, '-B', 'scripts/check-gta4l-exit-hook.py',
            '--kernel', str(args.kernel),
            '--json', str(args.out.with_suffix('.exit-hook.json'))]
        if prefix in ('s5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
            for site in ('exit', 'dp', 'mutation', 'probe'):
                hook_args += ['--require', site]
        gates.append(run('exit-hook-call', hook_args))
        if prefix in ('s5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
            fixup_args = [sys.executable, '-B', 'scripts/check-gta4l-text-fixups.py',
                '--board', 'board.toml', '--payload', str(args.payload),
                '--json', str(args.out.with_suffix('.text-fixups.json'))]
            if args.text_fixup_cache:
                fixup_args += ['--cache-dir', str(args.text_fixup_cache)]
            gates.append(run('text-fixups', fixup_args))
    source_manifest = json.loads(args.source_manifest.read_text())
    tree_source = TREE / '.cache/xnu-work'
    mismatched = [name for name, digest in source_manifest['sources'].items()
                  if sha256(tree_source / name) != digest]
    gates.append({'name': 'source-binding',
                  'pass': bool(source_manifest['sources']) and not mismatched,
                  'tail': mismatched})
    gates.append(run('census-owner-lock-runtime', [
        sys.executable, '-B', 'scripts/test-gta4l-census-owner-lock.py',
        '--source', str(tree_source), '--require']))
    gates.append(run('census-owner-cpu-runtime', [
        sys.executable, '-B', 'scripts/test-gta4l-owner-cpu.py',
        '--source', str(tree_source), '--require']))
    gates.append(run('census-hints-runtime', [
        sys.executable, '-B', 'scripts/test-gta4l-census-hints.py',
        '--source', str(tree_source), '--require']))
    if prefix in ('s5z12', 's5z13', 's5z14', 's5z15', 's5z16', 's5z17', 's5z18', 's5z19', 's5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        gates.append(run('census-owner-writes-runtime', [
            sys.executable, '-B', 'scripts/test-gta4l-owner-writes.py',
            '--source', str(tree_source), '--require']))
        gates.append(run('seed-growth-self-test', [
            sys.executable, '-B', 'scripts/test-gta4l-seed-growth.py']))
    if prefix in ('s5z14', 's5z15', 's5z16', 's5z17', 's5z18', 's5z19', 's5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        gates.append(run('owner-n1-runtime', [
            sys.executable, '-B', 'scripts/test-gta4l-owner-n1.py',
            '--source', str(tree_source), '--require']))
    if prefix in ('s5z16', 's5z17', 's5z18', 's5z19', 's5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        gates.append(run('bsd-counts-runtime', [
            sys.executable, '-B', 'scripts/test-gta4l-bsd-counts.py',
            '--source', str(tree_source)]))
    if prefix in ('s5z13', 's5z14', 's5z15', 's5z16', 's5z17', 's5z18', 's5z19', 's5z20', 's5z21', 's5z22', 's5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37'):
        gates.append(run('stack-frames', [
            sys.executable, '-B', 'scripts/check-gta4l-stack-frames.py',
            '--kernel', str(args.kernel),
            '--json', str(args.out.with_suffix('.stack-frames.json'))]))
    board_path = DEVICE / 'board.toml'
    board_no_bars = (args.release and board_path.is_file() and
                     bool(tomllib.loads(board_path.read_text()).get(
                         'payload', {}).get('entry_probe_no_bars')))
    embedded_cmd = [
        sys.executable, '-B', 'scripts/check-gta4l-embedded-kernel.py',
        '--input-kernel', str(args.kernel), '--payload', str(args.payload),
        '--payload-report', str(args.payload_report), '--self-test',
        '--json', str(args.out.with_suffix('.embedded.json'))]
    if args.no_entry_bars or manifest.get('no_entry_bars') or board_no_bars:
        embedded_cmd.append('--no-entry-bars')
    gates.append(run('embedded-kernel', embedded_cmd))
if rung.startswith('s5z10'):
    label_ok = b'gta4l s5z10:' in args.kernel.read_bytes()
    print(('PASS' if label_ok else 'FAIL') + ' s5z10-kernel-label')
    gates.append({'name': 's5z10-kernel-label', 'pass': label_ok, 'tail': []})
    gates.append(run('census-owner-lock-runtime', [
        sys.executable, '-B', 'scripts/test-gta4l-census-owner-lock.py',
        '--source', str(TREE / '.cache/xnu-work'), '--require']))
if rung.startswith('s5z10'):
    gates.append(run('census-hints-runtime', [
        sys.executable, '-B', 'scripts/test-gta4l-census-hints.py',
        '--source', str(TREE / '.cache/xnu-work'), '--require']))
if rung.startswith('s5z9'):
    label_ok = b'gta4l s5z9:' in args.kernel.read_bytes()
    print(('PASS' if label_ok else 'FAIL') + ' s5z9-kernel-label')
    gates.append({'name': 's5z9-kernel-label', 'pass': label_ok, 'tail': []})
    gates.append(run('census-hints-runtime', [
        sys.executable, '-B', 'scripts/test-gta4l-census-hints.py',
        '--source', str(TREE / '.cache/xnu-work'), '--require']))
if seed_rung:
    skip_json = args.out.with_suffix('.skip-setup.json')
    if rung.startswith(('s5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37')):
        if args.seed_variant_manifest is None:
            raise SystemExit('S5z23 requires --seed-variant-manifest')
        gates.append(run(f'{prefix}-seed', [
            sys.executable, '-B', 'scripts/check-gta4l-s5z23-seed.py',
            '--seed', str(args.seed),
            '--manifest', str(args.seed_variant_manifest),
            '--report', str(args.seed_build_report),
            '--base-seed', str(args.skip_setup_base_seed),
            '--json', str(args.out.with_suffix(f'.{prefix}-seed.json'))]))
    else:
        gates.append(run('skip-setup-seed', [
            sys.executable, '-B', 'scripts/check-gta4l-skip-setup-seed.py',
            '--seed', str(args.seed),
            '--base-seed', str(args.skip_setup_base_seed),
            '--base-manifest', str(args.skip_setup_base_manifest),
            '--additions', str(args.skip_setup_additions),
            '--report', str(args.seed_build_report),
            '--json', str(skip_json)]))
    gates.append(run('skip-setup-self-test', [
        sys.executable, '-B', 'scripts/test-gta4l-skip-setup.py']))
    gates.append(run('s5z5-variant-self-test', [
        sys.executable, '-B', 'scripts/test-gta4l-s5z5-seed-variant.py',
        '--require']))
seed_json = None
skip_json = None
if seed_rung and not rung.startswith(('s5z23', 's5z24', 's5z25', 's5z26', 's5z27', 's5z28', 's5z29', 's5z30', 's5z31', 's5z32', 's5z33', 's5z34', 's5z35', 's5z36', 's5z37')):
    skip_json = args.out.with_suffix('.skip-setup.json')
if rung.startswith('s5z4'):
    seed_json = args.out.with_suffix('.seed.json')
    volume_uuid = (manifest.get('data_seed') or {}).get('volume_uuid')
    seed_command = [
        sys.executable, '-B', 'scripts/check-gta4l-seed-metadata.py',
        '--seed', str(args.seed), '--manifest', str(args.seed_manifest),
        '--report', str(args.seed_report), '--json', str(seed_json)]
    if volume_uuid:
        seed_command += ['--volume-uuid', str(volume_uuid)]
    gates.append(run('seed-metadata', seed_command))
    gates.append(run('seed-metadata-self-test', [
        sys.executable, '-B', 'scripts/test-gta4l-seed-metadata.py',
        '--require']))
    gates.append(run('s5z4-variant-self-test', [
        sys.executable, '-B', 'scripts/test-gta4l-s5z4-seed-variant.py',
        '--require']))

kernel_sha = sha256(args.kernel)
boot_sha = sha256(args.boot)
payload_sha = sha256(args.payload)
audit = json.loads((args.audit / 'interface-audit.json').read_text())

boot_partition_bytes = 100663296
board_path = DEVICE / 'board.toml'
if board_path.is_file():
    boot_partition_bytes = tomllib.loads(board_path.read_text()).get(
        'package', {}).get('boot_partition_bytes', boot_partition_bytes)
bindings = {
    'kernel_sha256': kernel_sha,
    'boot_partition_bytes': boot_partition_bytes,
    'boot_sha256': boot_sha,
    'payload_sha256': payload_sha,
    'kernel_bytes': args.kernel.stat().st_size,
    'boot_bytes': args.boot.stat().st_size,
    'first_4k_sha256': hashlib.sha256(
        args.boot.read_bytes()[:4096]).hexdigest(),
    'payload_kernel_sha256': (manifest.get('kernel_sha256')
                              if args.release else
                              manifest.get('kernel', {}).get('sha256')),
    'payload_bytes': manifest.get('payload_bytes'),
    'data_ramdisk_sha256': manifest.get('data_ramdisk_sha256'),
    'audit_candidate_sha256': audit.get('candidate_sha256'),
    'audit_slots': audit.get('method_slots'),
    'audit_bindings': audit.get('kernel_bindings'),
    'audit_live_native_4k': audit.get('live_native_4k'),
}
checks = {
    'kernel_matches_payload': bindings['payload_kernel_sha256'] == kernel_sha,
    'audit_matches_kernel': bindings['audit_candidate_sha256'] == kernel_sha,
    'boot_size': (0 < bindings['boot_bytes'] <= boot_partition_bytes
                  if args.release else
                  bindings['boot_bytes'] == 85688320),
    'slots': bindings['audit_slots'] == 190,
    'bindings': bindings['audit_bindings'] == 181,
    'native_4k': bindings['audit_live_native_4k'] is True,
}
packed = data_seed.get('packed') or {}
bindings.update({
    'payload_seed_dbr_sha256': packed.get('encoded_sha256'),
    'payload_seed_raw_sha256': packed.get('sha256'),
    'payload_seed_report_sha256': (data_seed.get('report') or {}).get(
        'sha256'),
    'seed_dbr_sha256': sha256(args.seed) if args.seed else None,
    'seed_build_report_sha256': (sha256(args.seed_build_report)
                                 if args.seed_build_report else None),
})
checks.update({
    'seed_matches_payload_dbr':
        bindings['payload_seed_dbr_sha256'] == bindings['seed_dbr_sha256'],
    'seed_build_report_matches_payload':
        bindings['payload_seed_report_sha256'] ==
        bindings['seed_build_report_sha256'],
})
if args.release:
    checks['payload_data_ramdisk'] = (
        bindings['data_ramdisk_sha256'] == bindings['seed_dbr_sha256'])
if package_manifest is not None:
    released = package_manifest.get('outputs') or {}
    bindings['package_kernel_sha256'] = (
        released.get('kernel.macho') or {}).get('sha256')
    bindings['package_payload_sha256'] = (
        released.get('payload.img') or {}).get('sha256')
    bindings['package_boot_sha256'] = (
        released.get('boot.img') or {}).get('sha256')
    bindings['package_kernel_command_line_bytes'] = package_manifest.get(
        'kernel_command_line_bytes')
    checks.update({
        'package_kernel': bindings['package_kernel_sha256'] == kernel_sha,
        'package_payload': bindings['package_payload_sha256'] == payload_sha,
        'package_boot': bindings['package_boot_sha256'] == boot_sha,
        'package_command_line':
            isinstance(bindings['package_kernel_command_line_bytes'], int) and
            bindings['package_kernel_command_line_bytes'] < 1000,
    })
if seed_json is not None:
    seed = json.loads(seed_json.read_text())
    repair = data_seed.get('metadata_repair') or {}
    bindings.update({
        'seed_raw_sha256': seed.get('raw_sha256'),
        'seed_policy_sha256': seed.get('policy_sha256'),
        'payload_seed_raw_sha256': packed.get('sha256'),
        'seed_manifest_sha256': sha256(args.seed_manifest),
        'payload_seed_manifest_sha256': repair.get('manifest_sha256'),
        'seed_repair_report_sha256': sha256(args.seed_report),
        'payload_seed_repair_report_sha256': repair.get('repair_report_sha256'),
        'seed_target_inventory_sha256': seed.get('target_inventory_sha256'),
        'payload_seed_target_inventory_sha256': repair.get(
            'target_inventory_sha256'),
    })
    checks.update({
        'seed_raw_matches_payload':
            bindings['payload_seed_raw_sha256'] == bindings['seed_raw_sha256'],
        'seed_manifest_matches_payload':
            bindings['payload_seed_manifest_sha256'] ==
            bindings['seed_manifest_sha256'],
        'seed_repair_report_matches_payload':
            bindings['payload_seed_repair_report_sha256'] ==
            bindings['seed_repair_report_sha256'],
        'seed_inventory_matches_payload':
            bindings['payload_seed_target_inventory_sha256'] ==
            bindings['seed_target_inventory_sha256'],
        'seed_policy':
            bindings['seed_policy_sha256'] ==
            '015edbb5239dddf5c99326c6c84691eb6d3a311e78501819504303ee3a6419f4',
    })
elif skip_json is not None:
    skip = json.loads(skip_json.read_text())
    skip_setup = data_seed.get('skip_setup') or {}
    repair = data_seed.get('metadata_repair') or {}
    bindings.update({
        'seed_raw_sha256': skip.get('raw_sha256'),
        'seed_policy_sha256': skip.get('policy_sha256'),
        'seed_manifest_sha256': sha256(
            args.skip_setup_additions / 'additions.json'),
        'payload_seed_manifest_sha256':
            skip_setup.get('additions_manifest_sha256'),
        'seed_base_dbr_sha256': sha256(args.skip_setup_base_seed),
        'payload_seed_base_dbr_sha256': skip.get('base_dbr_sha256'),
        'seed_base_manifest_sha256': sha256(args.skip_setup_base_manifest),
        'payload_seed_base_manifest_sha256':
            repair.get('manifest_sha256'),
        'seed_additions': skip_setup.get('additions'),
        'seed_entry_ids': skip_setup.get('entry_ids'),
        'payload_seed_repair_report_sha256': repair.get('repair_report_sha256'),
        'seed_target_inventory_sha256': skip.get('base_dbr_sha256'),
    })
    checks.update({
        'seed_raw_matches_payload':
            bindings['payload_seed_raw_sha256'] == bindings['seed_raw_sha256'],
        'seed_manifest_matches_payload':
            bindings['payload_seed_manifest_sha256'] ==
            bindings['seed_manifest_sha256'],
        'seed_base_seed_matches_payload':
            bindings['payload_seed_base_dbr_sha256'] ==
            bindings['seed_base_dbr_sha256'],
        'seed_base_manifest_matches_payload':
            bindings['payload_seed_base_manifest_sha256'] ==
            bindings['seed_base_manifest_sha256'],
        'seed_base_is_s5z4':
            bindings['seed_base_dbr_sha256'] ==
            '609a4221fac08f732e9b8cd4b47886ffc7b7f383be27ad97db7ded172f785602',
        'seed_repair_report_is_s5z4':
            bindings['payload_seed_repair_report_sha256'] ==
            'd04e797c6742a6c7714dc3f9c526dbd263d49738bd5588d69ff68e28e533e45b',
        'seed_additions_count':
            len(bindings['seed_additions'] or []) == 12 and
            len(bindings['seed_entry_ids'] or {}) == 12,
        'seed_policy':
            bindings['seed_policy_sha256'] ==
            '015edbb5239dddf5c99326c6c84691eb6d3a311e78501819504303ee3a6419f4',
    })
for name, value in checks.items():
    if not value:
        print(f'FAIL binding {name}')
    gates.append({'name': f'binding-{name}', 'pass': value, 'tail': []})

head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=DEVICE,
                      stdout=subprocess.PIPE, text=True).stdout.strip()
report = {
    'rung': args.rung,
    'git_head': head,
    'pass': all(gate['pass'] for gate in gates),
    'bindings': bindings,
    'gates': gates,
}
args.out.parent.mkdir(parents=True, exist_ok=True)
args.out.write_text(json.dumps(report, indent=2) + '\n')
print(f'report {args.out} pass={report["pass"]}')
sys.exit(0 if report['pass'] else 1)
