#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l read-only battery service archive."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE'])
OUT = ROOT / 'build/gta4l-battery'
OUT.mkdir(parents=True, exist_ok=True)
PACKAGE = DEVICE / 'package'
CORE = PACKAGE / 'Gta4lBatteryCore.c'
MAIN = PACKAGE / 'Gta4lBattery.c'
SERVICE = PACKAGE / 'Gta4lBatteryService.cpp'
C_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')
CXX_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
ARCHIVE = OUT / 'libGta4lBattery.a'

for source in (CORE, MAIN, SERVICE):
    if not source.is_file():
        raise SystemExit(f'missing source: {source}')

if not C_RECORD.is_file() or not CXX_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('/* Bootstrap only: the next build links the real service. */\n'
                    'void gta4l_battery_start(void);\n'
                    'void gta4l_battery_report(const void *sample);\n'
                    'void gta4l_battery_start(void) { }\n'
                    'void gta4l_battery_report(const void *sample) { (void)sample; }\n')
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=18.0', '-Os', '-c',
                    str(stub), '-o', str(OUT / 'FirstPassStub.o')], check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(['ar', 'rcs', str(ARCHIVE), str(OUT / 'FirstPassStub.o')],
                   check=True)
    report = {
        'mode': 'bootstrap no-op; rerun the kernel build to link the real service',
        'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
        'runtime_qualified': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('gta4l battery: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)


def compile_c(source, obj):
    record = json.loads(C_RECORD.read_text().strip().rstrip(','))
    args = list(record['arguments'])
    args[args.index(record['file'])] = str(source)
    args[args.index('-o') + 1] = str(obj)
    args += ['-Wall', '-Wextra', '-Werror', '-Wno-missing-include-dirs',
             '-Wno-cast-qual', '-Wno-unsafe-buffer-usage',
             '-Wno-unknown-warning-option', '-Wno-shadow-header']
    subprocess.run(args, cwd=record['directory'], check=True)


def compile_cxx(source, obj):
    record = json.loads(CXX_RECORD.read_text().strip().rstrip(','))
    args = list(record['arguments'])
    args[args.index(record['file'])] = str(source)
    args[args.index('-o') + 1] = str(obj)
    cleaned = []
    index = 0
    while index < len(args):
        value = args[index]
        if value == '-Xclang' and index + 1 < len(args) and \
                args[index + 1].startswith('-W'):
            index += 1
        elif value.startswith('-W'):
            pass
        else:
            cleaned.append(value)
        index += 1
    cleaned += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion',
                '-Wno-unknown-warning-option', '-Wno-unnecessary-virtual-specifier',
                '-Wno-missing-designated-field-initializers',
                '-Wno-cast-qual', '-Wno-unsafe-buffer-usage',
                '-Wno-unknown-warning-option', '-Wno-shadow-header', '-Wno-unused-private-field',
                '-I', str(PACKAGE)]
    subprocess.run(cleaned, cwd=record['directory'], check=True)


core_obj = OUT / 'Gta4lBatteryCore.o'
main_obj = OUT / 'Gta4lBattery.o'
service_obj = OUT / 'Gta4lBatteryService.o'
compile_c(CORE, core_obj)
compile_c(MAIN, main_obj)
compile_cxx(SERVICE, service_obj)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(ARCHIVE), str(core_obj), str(main_obj),
                str(service_obj)], check=True)
report = {
    'sources': [CORE.name, MAIN.name, SERVICE.name],
    'source_sha256': {
        CORE.name: hashlib.sha256(CORE.read_bytes()).hexdigest(),
        MAIN.name: hashlib.sha256(MAIN.read_bytes()).hexdigest(),
        SERVICE.name: hashlib.sha256(SERVICE.read_bytes()).hexdigest(),
    },
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'PMI632 QGauge battery service; observer reads plus B3a allowlisted watchdog keeper writes',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
