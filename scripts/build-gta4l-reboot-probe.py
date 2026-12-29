#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l Rung R1.0 read-only reboot/PON/IMEM/SMMU probe archive."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE'])
OUT = ROOT / 'build/gta4l-reboot-probe'
OUT.mkdir(parents=True, exist_ok=True)
PACKAGE = DEVICE / 'package'
MAIN = PACKAGE / 'Gta4lRebootProbe.c'
C_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')
ARCHIVE = OUT / 'libGta4lRebootProbe.a'

if not MAIN.is_file():
    raise SystemExit(f'missing source: {MAIN}')

if not C_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('/* Bootstrap only: the next build links the real probe. */\n'
                    'void gta4l_reboot_probe_start(void);\n'
                    'void gta4l_reboot_probe_start(void) { }\n')
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=18.0', '-Os', '-c',
                    str(stub), '-o', str(OUT / 'FirstPassStub.o')], check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(['ar', 'rcs', str(ARCHIVE), str(OUT / 'FirstPassStub.o')],
                   check=True)
    report = {
        'mode': 'bootstrap no-op; rerun the kernel build to link the real probe',
        'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
        'runtime_qualified': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('gta4l reboot probe: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

record = json.loads(C_RECORD.read_text().strip().rstrip(','))
args = list(record['arguments'])
args[args.index(record['file'])] = str(MAIN)
args[args.index('-o') + 1] = str(OUT / 'Gta4lRebootProbe.o')
args += ['-Wall', '-Wextra', '-Werror', '-Wno-missing-include-dirs',
         '-Wno-cast-qual', '-Wno-unsafe-buffer-usage', '-Wno-unknown-warning-option', '-Wno-shadow-header']
subprocess.run(args, cwd=record['directory'], check=True)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(ARCHIVE), str(OUT / 'Gta4lRebootProbe.o')],
               check=True)
report = {
    'sources': [MAIN.name],
    'source_sha256': {
        MAIN.name: hashlib.sha256(MAIN.read_bytes()).hexdigest(),
    },
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'read-only PSCI/PON/IMEM/SMMU probe; observer command word is the only store',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
