#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the board-only, opt-in gta4l read-only handoff audit archive.

The source is compiled with the exact compile record of bsd_init.o so it uses
the same XNU headers, target and ABI as the kernel that calls it. The archive
contains only the observation probe; no framework or vendor code is linked.
"""
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gta4l-handoff-audit'
OUT.mkdir(parents=True, exist_ok=True)

PROBES = [
    {
        'source': ROOT / 'kits/gta4l/Gta4lHandoffAudit.c',
        'header': ROOT / 'kits/gta4l/Gta4lHandoffAudit.h',
        'object': OUT / 'Gta4lHandoffAudit.o',
        'symbols': ['gta4l_handoff_audit_run'],
    },
    {
        'source': ROOT / 'kits/gta4l/Gta4lDsiBrightness.c',
        'header': ROOT / 'kits/gta4l/Gta4lHandoffAudit.h',
        'object': OUT / 'Gta4lDsiBrightness.o',
        'symbols': ['gta4l_dsi_brightness_run'],
    },
]
record_path = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
               / 'bsd/DEVELOPMENT/bsd_init.o.json')
for probe in PROBES:
    if not probe['source'].is_file():
        raise SystemExit(f"missing source: {probe['source']}")
    if not probe['header'].is_file():
        raise SystemExit(f"missing header: {probe['header']}")

if not record_path.is_file():
    # A clean tree has no bsd_init.o compile record yet. Link a no-op first so
    # the bootstrap kernel can be produced; the next kernel build links the
    # real probe with the record from that bootstrap.
    stub = OUT / 'FirstPassStub.c'
    declarations = '\n'.join(
        f'void {symbol}(void);\n'
        f'void {symbol}(void)\n{{\n}}\n'
        for probe in PROBES for symbol in probe['symbols'])
    stub.write_text('// Bootstrap only: the next kernel build links the real probe.\n'
                    + declarations)
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=17.0', '-Os', '-c',
                    str(stub), '-o', str(OUT / 'FirstPassStub.o')], check=True)
    archive = OUT / 'libGta4lHandoffAudit.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive),
                    str(OUT / 'FirstPassStub.o')], check=True)
    report = {
        'mode': 'bootstrap no-op; rerun the kernel build to link the real probe',
        'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
        'runtime_qualified': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('gta4l handoff audit: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

record = json.loads(record_path.read_text().strip().rstrip(','))
objects = []
source_records = []
for probe in PROBES:
    arguments = list(record['arguments'])
    try:
        arguments[arguments.index(record['file'])] = str(probe['source'])
    except ValueError:
        raise SystemExit('compile record has no source path')
    try:
        arguments[arguments.index('-o') + 1] = str(probe['object'])
    except (ValueError, IndexError):
        raise SystemExit('compile record has no output path')
    arguments += ['-Wall', '-Wextra', '-Wno-missing-include-dirs',
                  '-Wno-cast-qual', '-Wno-unsafe-buffer-usage',
                  '-Wno-unknown-warning-option', '-Wno-shadow-header']
    subprocess.run(arguments, cwd=record['directory'], check=True)
    objects.append(probe['object'])
    source_records.append({
        'source': probe['source'].name,
        'source_sha256': hashlib.sha256(probe['source'].read_bytes()).hexdigest(),
        'header': probe['header'].name,
        'header_sha256': hashlib.sha256(probe['header'].read_bytes()).hexdigest(),
        'object_sha256': hashlib.sha256(probe['object'].read_bytes()).hexdigest(),
    })

archive = OUT / 'libGta4lHandoffAudit.a'
archive.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(archive), *[str(obj) for obj in objects]],
               check=True)

report = {
    'sources': source_records,
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'compile_record': str(record_path),
    'mode': ('opt-in read-only handoff audit; one SPMI observer command write '
             'per PMIC status read, no PMIC/DSI/PHY/MDSS/clock writes'),
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {archive} sha256 {report["archive_sha256"]}')
