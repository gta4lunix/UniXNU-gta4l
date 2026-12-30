#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l Rung R1 recovery reboot archive."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE'])
OUT = ROOT / 'build/gta4l-reset'
OUT.mkdir(parents=True, exist_ok=True)
PACKAGE = DEVICE / 'package'
CORE = PACKAGE / 'Gta4lResetCore.c'
MAIN = PACKAGE / 'Gta4lReset.c'
HEADER = PACKAGE / 'Gta4lResetCore.h'
C_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')
ARCHIVE = OUT / 'libGta4lReset.a'

for source in (CORE, MAIN, HEADER):
    if not source.is_file():
        raise SystemExit(f'missing source: {source}')

if not C_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('/* Bootstrap only: the next build links the real R1 reset. */\n'
                    'void gta4l_reset_start(void);\n'
                    'void gta4l_reset_start(void) { }\n')
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=18.0', '-Os', '-c',
                    str(stub), '-o', str(OUT / 'FirstPassStub.o')], check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(['ar', 'rcs', str(ARCHIVE), str(OUT / 'FirstPassStub.o')],
                   check=True)
    report = {
        'mode': 'bootstrap no-op; rerun the kernel build to link the real R1 reset',
        'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
        'runtime_qualified': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('gta4l reset: no compile record yet; linked a no-op bootstrap archive')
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


core_obj = OUT / 'Gta4lResetCore.o'
main_obj = OUT / 'Gta4lReset.o'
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
    'mode': 'Rung R1 recovery reboot: button trigger and allowlisted PON spare/IMEM/PSCI reset',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
