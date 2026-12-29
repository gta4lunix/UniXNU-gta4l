#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l NativeAdreno archive (iPadOS 18.7.12 22H390 only).

NativeAdreno is the kernel GPU driver NativeMetal talks to (NativeAdrenoABI
v2, the AGXAccelerator user client). The A610 has no GMU, so this links only
the GPU half of UniXNU/Adreno740, as xVanTuring/UniXNU-tb128fu does for its
A610 (scripts/build-adreno610.py there): GPU context, SMMU context/memory,
memory, pool, CPU, VM, ring, preemption records, submit, timer, user client,
publish, CP init and IRQ, with the ArmSmmu4K and AdrenoPM4 kits. The gta4l
board rung (gta4l-gpu=6) powers the GPU and drives them.

Adreno740 is the catalog revision NativeMetal is written against, with
patches/components/Adreno740/gta4l-a6xx-gen6.patch (the A6XX generation of
xVanTuring/Adreno610 3ef70689 rebased onto it). ArmSmmu4K is the catalog
revision with patches/components/ArmSmmu4K/gta4l-s2cr-fault-claim.patch.

The AGXAccelerator class derives from the original 22H390 IOAcceleratorES
(package/OriginalAcceleratorABI.h, package/gpu-original-bindings.S from
scripts/record-gta4l-gpu-bindings.py). Its static initializer is staged:
removed from __mod_init_func and exported, so the board rung runs it after
the original IOGPUFamily kext has loaded (the parent metaclass does not exist
before that). Same recipe as UniXNU scripts/build-adreno740-accelerator.py.

Inputs are pinned commits, cloned once into the device's .cache/gpu-native,
forced to the pin and patched on every build:
  Adreno740  UniXNU/Adreno740  0bd6c5e4  + gta4l-a6xx-gen6.patch
  ArmSmmu4K  UniXNU/ArmSmmu4K  caa70b01  + gta4l-s2cr-fault-claim.patch
  AdrenoPM4  UniXNU/AdrenoPM4  282606b5
Output: build/gta4l-native-adreno/libGta4lNativeAdreno.a.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gta4l-native-adreno'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libGta4lNativeAdreno.a'

PINS = {
    'Adreno740': ('https://github.com/UniXNU/Adreno740.git',
                  '0bd6c5e4528833401bd635224862c3f111587866',
                  'Adreno740/gta4l-a6xx-gen6.patch'),
    'ArmSmmu4K': ('https://github.com/UniXNU/ArmSmmu4K.git',
                  'caa70b01196ddc4c19f464076478aece48e1e389',
                  'ArmSmmu4K/gta4l-s2cr-fault-claim.patch'),
    'AdrenoPM4': ('https://github.com/UniXNU/AdrenoPM4.git',
                  '282606b528b2595bc4274ea7490b62b323f35a5f', None),
}
GPU_HALF = (
    'NativeAdrenoGpuContext', 'NativeAdrenoSmmuContext', 'NativeAdrenoSmmuMemory',
    'NativeAdrenoMemory', 'NativeAdrenoPool', 'NativeAdrenoCpu', 'NativeAdrenoVm',
    'NativeAdrenoRing', 'NativeAdrenoPreempt', 'NativeAdrenoSubmit',
    'NativeAdrenoTimer', 'NativeAdrenoUserClient', 'NativeAdrenoPublish',
    'NativeAdrenoCpInit', 'NativeAdrenoIrq')
REQUIRED = ('_NativeAdrenoGpuContextBringup', '_NativeAdrenoGpuContextBuffers',
            '_NativeAdrenoGpuContextVm', '_native_adreno_publish',
            '_ArmSmmu4KAttachStreams', '_AdrenoPM4Type7',
            '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp',
            '_native_adreno_accelerator_allocate', '_gta4l_gpu_native_start')
STAGED_INIT = '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp'

device = Path(os.environ['UNIXNU_DEVICE']) if os.environ.get('UNIXNU_DEVICE') \
    else ROOT
PACKAGE = next((p for p in (device / 'package', ROOT / 'kits/gta4l',
                            ROOT / 'package')
                if (p / 'Gta4lGpuNative.cpp').is_file()), None)
if PACKAGE is None:
    raise SystemExit('missing package/Gta4lGpuNative.cpp')
CACHE = device / '.cache/gpu-native'
PROFILE = os.environ.get('UNIXNU_OS_PROFILE', '')
if os.environ.get('UNIXNU_IPSW_BUILD') == '21H461' or '21H461' in PROFILE:
    raise SystemExit('NativeAdreno is built for 22H390 only for now')

RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
          / 'bsd/DEVELOPMENT/bsd_init.o.json')
CXX_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


PATCHES = device / 'patches/components'


def checkout(name):
    url, pin, patch = PINS[name]
    path = CACHE / name
    if not (path / '.git').is_dir():
        CACHE.mkdir(parents=True, exist_ok=True)
        subprocess.run(['git', 'clone', '-q', url, str(path)],
                       check=True)
    head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=path,
                          capture_output=True, text=True).stdout.strip()
    if head != pin and subprocess.run(
            ['git', 'cat-file', '-e', pin + '^{commit}'], cwd=path).returncode:
        subprocess.run(['git', 'fetch', '-q', 'origin', pin], cwd=path,
                       check=True)
    # The pin exactly, then the recorded gta4l patch: the cache holds no
    # other state.
    subprocess.run(['git', '-c', 'advice.detachedHead=false', 'checkout',
                    '-q', '--force', pin], cwd=path, check=True)
    subprocess.run(['git', 'clean', '-qfdx'], cwd=path, check=True)
    head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=path, check=True,
                          capture_output=True, text=True).stdout.strip()
    if head != pin:
        raise SystemExit(f'{name} is at {head}, not the pin {pin}')
    if patch:
        subprocess.run(['git', 'apply', '--whitespace=nowarn',
                        str(PATCHES / patch)], cwd=path, check=True)
    return path


def compile_with(record, source, obj, extra):
    args, out, i = record['arguments'], [], 0
    while i < len(args):
        value = args[i]
        if value == record['file']:
            out.append(str(source))
        elif value == '-o':
            out += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(args) and \
                args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            out.append(value)
        i += 1
    result = subprocess.run(out + extra, cwd=record['directory'],
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f'{source}:\n' + result.stderr[-4000:])


def nm(path):
    lines = subprocess.run(['llvm-nm', '-gP', str(path)], check=True,
                           capture_output=True, text=True).stdout.splitlines()
    defined, undefined = set(), set()
    for line in lines:
        parts = line.split()
        if len(parts) < 2 or parts[0].endswith(':'):
            continue
        (undefined if parts[1] == 'U' else defined).add(parts[0])
    return defined, undefined


if not RECORD.is_file() or not CXX_RECORD.is_file():
    ARCHIVE.unlink(missing_ok=True)
    (OUT / 'build-report.json').write_text(json.dumps({
        'mode': 'skipped: no compile record yet; the next kernel build '
                'builds NativeAdreno', 'runtime_qualified': False},
        indent=2) + '\n')
    print('gta4l native adreno: no compile record yet; skipped')
    raise SystemExit(0)

trees = {name: checkout(name) for name in PINS}
driver, smmu, pm4 = trees['Adreno740'], trees['ArmSmmu4K'], trees['AdrenoPM4']
record = json.loads(RECORD.read_text().strip().rstrip(','))
cxx_record = json.loads(CXX_RECORD.read_text().strip().rstrip(','))
xnu_osfmk = Path(record['directory']).parent / '.cache/xnu-work/osfmk'
if not xnu_osfmk.is_dir():
    xnu_osfmk = ROOT / 'tree/.cache/xnu-work/osfmk'
warnings = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-Wno-incompatible-sysroot', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
            '-Wno-unknown-warning-option', '-Wno-unnecessary-virtual-specifier',
            '-Wno-missing-designated-field-initializers']
includes = ['-I', str(pm4), '-I', str(smmu), '-I', str(driver)]
if xnu_osfmk.is_dir():
    includes += ['-I', str(xnu_osfmk)]

objects = []
sources = sorted(smmu.glob('ArmSmmu4K*.c')) + [pm4 / 'AdrenoPM4.c']
sources += [driver / f'{name}.cpp' for name in GPU_HALF]
# Adreno740 targets xnu-12377; package/Gta4lNativeAdrenoXnu11417.h supplies
# what the 22H390 kernel names differently.
compat = ['-include', str(PACKAGE / 'Gta4lNativeAdrenoXnu11417.h')]
for source in sources:
    obj = OUT / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
    compile_with(record if source.suffix == '.c' else cxx_record, source, obj,
                 includes + warnings + ([] if source.suffix == '.c' else compat))
    objects.append(obj)

# The gta4l rung-6 glue (gta4l_gpu_native_start), against these headers.
glue = OUT / 'Gta4lGpuNative.o'
compile_with(cxx_record, PACKAGE / 'Gta4lGpuNative.cpp', glue,
             includes + ['-I', str(PACKAGE)] + warnings)
objects.append(glue)

# The accelerator includes "../AdrenoMetal/OriginalAcceleratorABI.h" beside
# its own checkout: stage both with the recorded 22H390 header.
stage = OUT / 'accelerator'
shutil.rmtree(stage, ignore_errors=True)
(stage / 'Adreno740').mkdir(parents=True)
(stage / 'AdrenoMetal').mkdir()
shutil.copy2(driver / 'NativeAdrenoAccelerator.cpp', stage / 'Adreno740')
shutil.copy2(PACKAGE / 'OriginalAcceleratorABI.h', stage / 'AdrenoMetal')
accel = OUT / 'NativeAdrenoAccelerator.o'
compile_with(cxx_record, stage / 'Adreno740/NativeAdrenoAccelerator.cpp',
             accel, includes + warnings + ['-Wno-overloaded-virtual'])
late = OUT / 'NativeAdrenoAccelerator.late.o'
subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                f'--globalize-symbol={STAGED_INIT}', str(accel), str(late)],
               check=True)
_, accel_undefined = nm(late)
wanted = {name for name in accel_undefined if '15IOAcceleratorES' in name}
bindings = {}
for line in (PACKAGE / 'gpu-original-bindings.S').read_text().splitlines():
    match = re.match(r'\.set (\S+), (0x[0-9a-f]+)$', line)
    if match:
        bindings[match.group(1)] = int(match.group(2), 16)
missing = wanted - set(bindings)
if missing or not wanted:
    raise SystemExit(f'original IOAcceleratorES imports not bound: '
                     f'{sorted(missing) or "none used"}')
asm = OUT / 'original-bindings.S'
asm.write_text('// 22H390 IOAcceleratorES (package/gpu-original-bindings.S)\n' +
               ''.join(f'.globl {n}\n.set {n}, {bindings[n]:#x}\n'
                       for n in sorted(wanted)))
bind_obj = OUT / 'original-bindings.o'
subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang',
                '-target', 'arm64-apple-ios18.0', '-c', str(asm), '-o',
                str(bind_obj)], check=True)
objects += [late, bind_obj]

ARCHIVE.unlink(missing_ok=True)
subprocess.run(['llvm-ar', 'rcs', str(ARCHIVE), *map(str, objects)],
               check=True)
defined, undefined = nm(ARCHIVE)
unbuilt = sorted(s for s in undefined - defined if re.search(
    r'NativeAdreno|native_adreno|ArmSmmu4K|AdrenoPM4', s))
if unbuilt:
    raise SystemExit('NativeAdreno symbols used but not built: ' +
                     ', '.join(unbuilt))
absent = [s for s in REQUIRED if s not in defined]
if absent:
    raise SystemExit('required definitions absent: ' + ', '.join(absent))
external = sorted(undefined - defined)
report = {
    'build': '22H390',
    'pins': {name: pin for name, (_, pin, _) in PINS.items()},
    'patches': {name: sha(PATCHES / patch) for name, (_, _, patch) in
                PINS.items() if patch},
    'original_abi': {'header_sha256': sha(PACKAGE / 'OriginalAcceleratorABI.h'),
                     'bindings': {n: hex(bindings[n]) for n in sorted(wanted)}},
    'objects': {o.name: sha(o) for o in objects},
    'external_symbols': external,
    'archive_sha256': sha(ARCHIVE),
    'staged_initializer': STAGED_INIT,
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} ({len(objects)} objects, {len(external)} kernel '
      f'imports) sha256 {report["archive_sha256"]}')
