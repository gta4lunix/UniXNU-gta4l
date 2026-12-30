#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l Adreno 610 GPU G1/G2/G3 archive.

Compiles the portable GPU core and hardware programs, the G1 read-only
probe and the G2/G3 bring-up rungs with the exact compile record of
bsd_init.o into build/gta4l-gpu/libGta4lGpu.a. The code is inert unless
gta4l-gpu=1 (read-only probe), gta4l-gpu=2 (power-up and adreno_smmu) or
gta4l-gpu=3 (G2 plus hw_init, SQE, CP init, ZAP and fenced submissions) is
present. G2/G3 link against libGta4lWifi.a (GPT/FAT/MDT/PAS/SMMU table
helpers) and libGta4lEmmcBlock.a (eMMC firmware reads, vendor ext4).
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gta4l-gpu'
OUT.mkdir(parents=True, exist_ok=True)

CANDIDATES = []
if os.environ.get('UNIXNU_DEVICE'):
    CANDIDATES.append(Path(os.environ['UNIXNU_DEVICE']) / 'package')
CANDIDATES.extend([ROOT / 'kits' / 'gta4l', ROOT / 'package'])
DEVICE = None
for candidate in CANDIDATES:
    if (candidate / 'Gta4lGpuProbe.c').is_file():
        DEVICE = candidate
        break
if DEVICE is None:
    raise SystemExit('missing package/Gta4lGpuProbe.c in the device package')

SOURCES = [
    ('Gta4lGpuCore.c', 'Gta4lGpuCore.h', 'Gta4lGpuCore.o'),
    ('Gta4lGpuHw.c', 'Gta4lGpuHw.h', 'Gta4lGpuHw.o'),
    ('Gta4lGpuProbe.c', 'Gta4lGpuCore.h', 'Gta4lGpuProbe.o'),
    ('Gta4lGpuBringup.c', 'Gta4lGpuHw.h', 'Gta4lGpuBringup.o'),
]
PROFILE = os.environ.get('UNIXNU_OS_PROFILE', '')
BUILD_ID = '21H461' if (
    os.environ.get('UNIXNU_IPSW_BUILD') == '21H461' or
    'ipados-17.7.11-21H461' in PROFILE) else '22H390'
# The 22H390 kernel links NativeAdreno, so mode 6 is the device default;
# the 17.7.11 profile has no NativeAdreno archive and stays inert.
DEFINES = ['-DGTA4L_GPU_DEFAULT_MODE=6u'] if BUILD_ID == '22H390' else []
RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
          / 'bsd/DEVELOPMENT/bsd_init.o.json')
CXX_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
CXX_SOURCES = [
    ('Gta4lGpuAccel.cpp', 'Gta4lGpuUserABI.h', 'Gta4lGpuAccel.o'),
]
ARCHIVE = OUT / 'libGta4lGpu.a'

for source, header, _ in SOURCES + CXX_SOURCES:
    if not (DEVICE / source).is_file():
        raise SystemExit(f'missing source: {DEVICE / source}')
    if not (DEVICE / header).is_file():
        raise SystemExit(f'missing header: {DEVICE / header}')

if not RECORD.is_file() or not CXX_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text(
        '/* Bootstrap only: the next build links the real GPU probe. */\n'
        'void gta4l_gpu_probe_start(void);\n'
        'void gta4l_gpu_probe_start(void) { }\n')
    minimum = '17.0' if BUILD_ID == '21H461' else '18.0'
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', f'-miphoneos-version-min={minimum}', '-Os', '-c',
                    str(stub), '-o', str(OUT / 'FirstPassStub.o')], check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(['ar', 'rcs', str(ARCHIVE),
                    str(OUT / 'FirstPassStub.o')], check=True)
    report = {
        'mode': 'bootstrap no-op; rerun the kernel build to link the real probe',
        'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
        'runtime_qualified': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('gta4l gpu: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

record = json.loads(RECORD.read_text().strip().rstrip(','))
objects = []
source_records = []
for source, header, obj in SOURCES:
    args = list(record['arguments'])
    try:
        args[args.index(record['file'])] = str(DEVICE / source)
    except ValueError:
        raise SystemExit('compile record has no source path')
    try:
        args[args.index('-o') + 1] = str(OUT / obj)
    except (ValueError, IndexError):
        raise SystemExit('compile record has no output path')
    args += ['-I', str(DEVICE), *DEFINES, '-Wall', '-Wextra', '-Werror',
             '-Wno-missing-include-dirs', '-Wno-cast-qual',
             '-Wno-unsafe-buffer-usage', '-Wno-unknown-warning-option', '-Wno-shadow-header']
    subprocess.run(args, cwd=record['directory'], check=True)
    objects.append(OUT / obj)
    source_records.append({
        'source': source,
        'source_sha256': hashlib.sha256(
            (DEVICE / source).read_bytes()).hexdigest(),
        'header': header,
        'header_sha256': hashlib.sha256(
            (DEVICE / header).read_bytes()).hexdigest(),
        'object_sha256': hashlib.sha256(
            (OUT / obj).read_bytes()).hexdigest(),
    })

# The G4a service and user client derive from kernel IOKit classes only, so
# their static initializers stay in __mod_init_func (as Gta4lBatteryService).
cxx_record = json.loads(CXX_RECORD.read_text().strip().rstrip(','))
for source, header, obj in CXX_SOURCES:
    args = list(cxx_record['arguments'])
    args[args.index(cxx_record['file'])] = str(DEVICE / source)
    args[args.index('-o') + 1] = str(OUT / obj)
    cleaned = []
    index = 0
    while index < len(args):
        value = args[index]
        if value == '-Xclang' and index + 1 < len(args) and \
                args[index + 1].startswith('-W'):
            index += 1
        elif not value.startswith('-W'):
            cleaned.append(value)
        index += 1
    cleaned += [*DEFINES, '-Wall', '-Wextra', '-Werror', '-Wshadow',
                '-Wno-unused-parameter', '-Wno-c99-designator',
                '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion',
                '-Wno-unknown-warning-option', '-Wno-unnecessary-virtual-specifier',
                '-Wno-missing-designated-field-initializers',
                '-Wno-cast-qual', '-Wno-unsafe-buffer-usage',
                '-Wno-unknown-warning-option', '-Wno-shadow-header', '-Wno-unused-private-field',
                '-I', str(DEVICE)]
    subprocess.run(cleaned, cwd=cxx_record['directory'], check=True)
    objects.append(OUT / obj)
    source_records.append({
        'source': source,
        'source_sha256': hashlib.sha256(
            (DEVICE / source).read_bytes()).hexdigest(),
        'header': header,
        'header_sha256': hashlib.sha256(
            (DEVICE / header).read_bytes()).hexdigest(),
        'object_sha256': hashlib.sha256(
            (OUT / obj).read_bytes()).hexdigest(),
    })

ARCHIVE.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(ARCHIVE), *[str(o) for o in objects]],
               check=True)
report = {
    'sources': source_records,
    'build': BUILD_ID,
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'G1 read-only probe, G2 power-up/adreno_smmu, G3 hw_init/SQE/CP/ZAP/fenced submissions, G3b 2D fills and G4a Gta4lGpu user client',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
