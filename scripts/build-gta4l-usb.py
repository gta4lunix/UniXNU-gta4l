#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l Rung U1 USB bring-up archive."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE'])
OUT = ROOT / 'build/gta4l-usb'
OUT.mkdir(parents=True, exist_ok=True)
PACKAGE = DEVICE / 'package'
CORE = PACKAGE / 'Gta4lUsbCore.c'
MAIN = PACKAGE / 'Gta4lUsb.c'
HEADER = PACKAGE / 'Gta4lUsbCore.h'
C_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')
ARCHIVE = OUT / 'libGta4lUsb.a'

for source in (CORE, MAIN, HEADER):
    if not source.is_file():
        raise SystemExit(f'missing source: {source}')

if not C_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('/* Bootstrap only: the next build links the real U1 USB. */\n'
                    'void gta4l_usb_start(void);\n'
                    'void gta4l_usb_start(void) { }\n')
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=18.0', '-Os', '-c',
                    str(stub), '-o', str(OUT / 'FirstPassStub.o')], check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(['ar', 'rcs', str(ARCHIVE), str(OUT / 'FirstPassStub.o')],
                   check=True)
    report = {
        'mode': 'bootstrap no-op; rerun the kernel build to link the real U1 USB',
        'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
        'runtime_qualified': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('gta4l usb: no compile record yet; linked a no-op bootstrap archive')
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


core_obj = OUT / 'Gta4lUsbCore.o'
main_obj = OUT / 'Gta4lUsb.o'
compile_c(CORE, core_obj)
compile_c(MAIN, main_obj)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(ARCHIVE), str(core_obj), str(main_obj)],
               check=True)
report = {
    'sources': [CORE.name, MAIN.name, HEADER.name],
    'source_sha256': {
        CORE.name: hashlib.sha256(CORE.read_bytes()).hexdigest(),
        MAIN.name: hashlib.sha256(MAIN.read_bytes()).hexdigest(),
        HEADER.name: hashlib.sha256(HEADER.read_bytes()).hexdigest(),
    },
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'Rung U1 USB bring-up: read-only audit, GCC/BCR/QUSB2 init, QSCRATCH/DWC3 HS device start',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
