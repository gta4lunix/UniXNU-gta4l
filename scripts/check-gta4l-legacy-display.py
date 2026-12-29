#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the final gta4l kernel against the qualified Legacy display build.

The archive builder runs before the kernel relink and qualifies the original
family in the *previous* kernel.  This checker runs on the final prelinked
kernel and proves that the relink did not move or change the original
display family, that the exact qualified archive is present, and that the
S5s probe and panic field are actually in the image.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

DEVICE = Path(__file__).resolve().parents[1]
IN_TREE = (DEVICE / 'kits' / 'XnuPrelink' / 'native_prelink.py').is_file()
if IN_TREE:
    ROOT = DEVICE
    SOURCE_ROOT = ROOT
    DEVICE_ROOT = Path(os.environ.get('UNIXNU_DEVICE', str(DEVICE)))
    KERNEL = ROOT.parent / 'kernel/kernel.macho'
    PRELINK = ROOT / 'kits/XnuPrelink'
    BUILD = ROOT / 'build/native-legacy-display'
else:
    ROOT = DEVICE
    DEVICE_ROOT = DEVICE
    UNIXNU = DEVICE.parent / 'UniXNU'
    PROFILE = UNIXNU / 'out/gta4l/ipados-17.7.11-21H461/gta4l_fullroot'
    SOURCE_ROOT = PROFILE / 'tree'
    KERNEL = PROFILE / 'kernel/kernel.macho'
    PRELINK = UNIXNU / 'kits/XnuPrelink'
    BUILD = PROFILE / 'tree/build/native-legacy-display'

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--kernel', type=Path, default=KERNEL)
parser.add_argument('--source-root', type=Path, default=SOURCE_ROOT,
                    help='tree whose staged sources the build report names')
parser.add_argument('--reference', type=Path,
                    default=DEVICE_ROOT / 'out/gta4l/legacy-class-reference')
parser.add_argument('--build', type=Path, default=BUILD)
parser.add_argument('--output', type=Path,
                    default=DEVICE_ROOT / 'out/gta4l/legacy-display-check.json')
parser.add_argument('--require-key-store', action='store_true',
                    help='also require the S5t AppleKeyStoreState archive, '
                         'symbols and panic field')
args = parser.parse_args()

sys.path.insert(0, str(PRELINK))
from native_prelink import macho, backed_offset  # noqa: E402

FAMILY = 'com.apple.iokit.IOMobileGraphicsFamily'
FAMILY_TEXT_SHA = '2e044ee68c1650397e1435234ca6459206262e4c7ed709cb7131c6f664f9bd9b'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def require(value, message):
    if not value:
        raise SystemExit(message)


def record(path):
    return json.loads(Path(path).read_text().strip().rstrip(','))


def nm(path):
    for name in ('llvm-nm', 'nm'):
        found = None
        for base in (os.environ.get('PATH', '').split(os.pathsep)):
            candidate = Path(base) / name
            if candidate.is_file():
                found = str(candidate)
                break
        if found is not None:
            return found
    raise SystemExit('no nm tool')


def symbols(path):
    output = subprocess.run([nm(path), str(path)], capture_output=True,
                            text=True, check=True).stdout
    result = {}
    for line in output.splitlines():
        parts = line.split()
        if len(parts) == 3:
            result[parts[2]] = (int(parts[0], 16), parts[1])
    return result


def family_extents(path):
    return sorted((entry['segment'], entry['va'], entry['size'])
                  for entry in record(path.with_suffix('.json'))['extents']
                  if entry['module'] == FAMILY)


def reader(path):
    data = Path(path).read_bytes()
    segments = []
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        if command == 0x19:
            segments.append(struct.unpack_from('<QQQQ', data, at + 24))
        at += size

    def read(va, length):
        for vm, vs, fileoff, filesize in segments:
            if vm <= va and va + length <= vm + min(vs, filesize):
                start = fileoff + va - vm
                return data[start:start + length]
        raise SystemExit(f'{va:#x} is not file-backed in {path}')
    return read


def symbol_names(path):
    found = {}
    output = subprocess.run([nm(path), str(path)], capture_output=True,
                            text=True, check=True).stdout
    for line in output.splitlines():
        parts = line.split()
        if len(parts) == 3:
            found.setdefault(int(parts[0], 16), parts[2])
    return found


def has_sample_tail(data):
    # S5z15 splits the tail across adjacent C string literals.
    joined = data.replace(b'"\n\t    "', b'').replace(b'"\n\t\t    "', b'')
    return (b'm1=%s ' in data and
            (b'tramp=%llu brk=%s' in joined or
             b'tramp=%llu ln=%s ls=%s brk=%s' in joined or
             b'tramp=%llu ln=%s ls=%s bs=%s tl=%s brk=%s' in joined or
             b'tramp=%llu ln=%s ls=%s bs=%s tl=%s sbo=%s brk=%s' in joined) and
            any(label in data for label in (
                b'gta4l s5z6:', b'gta4l s5z7:', b'gta4l s5z8:',
                b'gta4l s5z9:', b'gta4l s5z10:',
                b'gta4l s5z11:', b'gta4l s5z12:', b'gta4l s5z13:', b'gta4l s5z14:',
                b'gta4l s5z15:', b'gta4l s5z16:', b'gta4l s5z17:', b'gta4l s5z19:',
                b'gta4l s5z20:', b'gta4l s5z21:', b'gta4l s5z22:',
                b'gta4l s5z24:', b'gta4l s5z25:', b'gta4l s5z26:')))


def main():
    kernel = args.kernel.resolve()
    reference = args.reference.resolve()
    build = args.build.resolve()
    candidate = reference / 'native-owner-mobile-graphics-candidate.macho'
    observation = reference / 'gdb-stop.json'
    report = build / 'build-report.json'
    archive = build / 'libNativeLegacyDisplay.late.a'

    for path in (kernel, candidate, observation, report, archive,
                 kernel.with_suffix('.json')):
        require(path.is_file(), f'missing input: {path}')
    plan = record(kernel.with_suffix('.json'))
    reference_plan = record(candidate.with_suffix('.json'))
    observed = json.loads(observation.read_text())
    build_report = json.loads(report.read_text())

    require(sha(candidate) == reference_plan['candidate_sha256'],
            'reference candidate identity changed')
    require(observed.get('kernel_sha256') == reference_plan['candidate_sha256'],
            'runtime observation belongs to another reference kernel')
    require(observed.get('qemu_accelerator') == 'tcg' and
            observed.get('function_entry_arguments') is not None and
            observed.get('function_return_stack_matched'),
            'runtime observation is not the recorded TCG metaclass run')
    require(build_report.get('runtime_observation_qualified') is True,
            'archive report is not observation-qualified')
    require(build_report.get('archive_sha256') == sha(archive),
            'archive hash does not match its report')
    require(build_report.get('original_instructions_modified') is False,
            'archive report claims original instructions were modified')
    require(build_report.get('virtual_entries') == 358,
            'archive report does not qualify 358 original slots')
    require(build_report.get('reference', {}).get('observation_sha256')
            == sha(observation),
            'archive was built for another runtime observation')

    for name, digest in build_report.get('source_sha256', {}).items():
        source = args.source_root / name
        require(source.is_file(), f'reported source is missing: {name}')
        require(sha(source) == digest, f'source changed after the archive build: {name}')

    require(family_extents(candidate) == family_extents(kernel),
            'final kernel moved the original display family')
    read_reference = reader(candidate)
    read_kernel = reader(kernel)
    reference_names = kernel_names = None
    for segment, va, size in family_extents(candidate):
        before = read_reference(va, size)
        after = read_kernel(va, size)
        if segment != '__DATA_CONST':
            require(before == after,
                    f'final kernel changed original display {segment}')
            continue
        for at in range(0, size, 8):
            if before[at:at + 8] == after[at:at + 8]:
                continue
            if reference_names is None:
                reference_names = symbol_names(candidate)
                kernel_names = symbol_names(kernel)
            x = struct.unpack_from('<Q', before, at)[0]
            y = struct.unpack_from('<Q', after, at)[0]
            require(reference_names.get(x) and
                    reference_names.get(x) == kernel_names.get(y),
                    f'{va + at:#x}: final kernel binds another symbol there')
    text = next(entry for entry in plan['extents']
                if entry['module'] == FAMILY and
                entry['segment'] == '__TEXT_EXEC')
    blob = kernel.read_bytes()
    at = backed_offset(macho(blob)['segments'], text['va'], text['size'],
                       len(blob))
    require(hashlib.sha256(blob[at:at + text['size']]).hexdigest() ==
            FAMILY_TEXT_SHA,
            'final kernel original display executable changed')

    found = symbols(kernel)
    for name in ('_native_legacy_display_probe',
                 '_native_legacy_display_late_probe',
                 '_native_legacy_vsync_sent',
                 '_native_legacy_diagnostics',
                 '_native_legacy_surface_wait_ms',
                 '_native_legacy_ram_ready_before',
                 '_native_legacy_ram_ready_after',
                 '_gta4l_legacy_display_summary',
                 '_boot_progress_prepare_scanout'):
        require(name in found, f'final kernel lacks {name}')
    require(found['_native_legacy_display_probe'][0] != 0 and
            found['_native_legacy_display_late_probe'][0] != 0,
            'final kernel display probe symbols are not real definitions')
    require(b'dsp=%s pres=%s ' in kernel.read_bytes(),
            'final kernel panic summary lacks the display/presence fields')
    probe_source = None
    for rel in ('kits/gta4l/Gta4lLegacyDisplayProbe.cpp',
                'package/Gta4lLegacyDisplayProbe.cpp'):
        candidate = args.source_root / rel
        if candidate.is_file():
            probe_source = candidate
            break
    require(probe_source is not None,
            f'missing display probe source under {args.source_root}')
    probe_text = probe_source.read_text()
    require('waitForMatchingService(matching,60000000000ULL)' in probe_text,
            'display probe still uses the five-second surface wait')
    require('native_legacy_surface_wait_ms' in probe_text and
            'sw=%u/%u/%u' in probe_text,
            'display probe lacks the S5z24 wait-time/readiness field')
    require(has_sample_tail(kernel.read_bytes()),
            'final kernel panic summary lacks the S5z sample/tail fields')
    key_store_info = None
    if args.require_key_store:
        for name in ('_native_keyevents_probe', '_native_aks_summary',
                     '_native_aks_state_enabled',
                     '_native_aks_encode_state',
                     '_native_keyevents_allocate'):
            require(name in found, f'final kernel lacks {name}')
        require(b' aks=' in kernel.read_bytes(),
                'final kernel panic summary lacks the AKS field')
        key_store_build = build.parent / 'gta4l-key-store'
        key_store_report = key_store_build / 'build-report.json'
        key_store_archive = key_store_build / 'libGta4lKeyStore.a'
        for path in (key_store_report, key_store_archive):
            require(path.is_file(), f'missing key-store input: {path}')
        key_store = json.loads(key_store_report.read_text())
        require(key_store.get('key_store_linked') is True,
                'key-store report is a bootstrap stub')
        require(key_store.get('ephemeral_only') is False and
                key_store.get('persistent_fixture_opt_in') == 'gta4l-key-fixture=1' and
                key_store.get('original_sep_load') is False and
                key_store.get('secure_storage') is False,
                'key-store report weakens the safety boundary')
        require(key_store.get('archive', {}).get('sha256') ==
                sha(key_store_archive),
                'key-store archive hash does not match its report')
        key_store_info = {
            'linked': True,
            'archive_sha256': sha(key_store_archive),
            'report_sha256': sha(key_store_report),
            'ephemeral_only': False,
            'persistent_fixture_opt_in': 'gta4l-key-fixture=1',
            'original_sep_load': False,
            'secure_storage': False,
            'service_published_at_runtime': False,
        }

    result = {
        'schema_version': 1,
        'pass': True,
        'kernel': {'path': str(kernel), 'sha256': sha(kernel),
                   'candidate_sha256': plan['candidate_sha256']},
        'reference_candidate_sha256': reference_plan['candidate_sha256'],
        'runtime_observation_sha256': sha(observation),
        'runtime_observation_accelerator': observed['qemu_accelerator'],
        'metaclass': observed['function_entry_arguments'][0],
        'parent': observed['function_entry_arguments'][2],
        'instance_bytes': observed['function_entry_arguments'][3],
        'archive_sha256': sha(archive),
        'archive_report_sha256': sha(report),
        'original_family_text_sha256': FAMILY_TEXT_SHA,
        'original_family_unchanged': True,
        'probe_symbols_present': True,
        'panic_display_field_present': True,
        'key_store': key_store_info,
        'original_instructions_modified': False,
        'display_presented': False,
        'hardware_tested': False,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print('PASS: final kernel keeps the exact original display family and '
          'carries the qualified display probe, panic fields' +
          (' and key-store archive' if key_store_info else ''))
    print(json.dumps(result, indent=2))


main()
