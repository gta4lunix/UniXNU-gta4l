#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l Wi-Fi W1/W2/W3/W4 MPSS archives.

Compiles the portable control-plane core and the SMEM/SMMU/TZ-PAS-W2/W3/W4 adapter
with the exact compile record of bsd_init.o into build/gta4l-wifi/libGta4lWifi.a.
The code is inert unless gta4l-wifi=1 (read-only W1 probe), gta4l-wifi=2
(RPM votes, modem PAS cold boot and SMP2P wait), gta4l-wifi=3 (W2 plus
GLINK/QRTR/rmtfs/WLFW) or gta4l-wifi=4 (W3 plus stage-1 SMMU, WCN3990
CE/HTC/WMI-TLV/HTT and one passive scan) is present.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gta4l-wifi'
OUT.mkdir(parents=True, exist_ok=True)

CANDIDATES = []
if os.environ.get('UNIXNU_DEVICE'):
    CANDIDATES.append(Path(os.environ['UNIXNU_DEVICE']) / 'package')
CANDIDATES.extend([ROOT / 'kits' / 'gta4l', ROOT / 'package'])
DEVICE = None
for candidate in CANDIDATES:
    if (candidate / 'Gta4lWifiMpss.c').is_file():
        DEVICE = candidate
        break
if DEVICE is None:
    raise SystemExit('missing package/Gta4lWifiMpss.c in the device package')

SOURCES = [
    ('Gta4lWifiCore.c', 'Gta4lWifiCore.h', 'Gta4lWifiCore.o'),
    ('Gta4lWifiMpss.c', 'Gta4lWifiCore.h', 'Gta4lWifiMpss.o'),
]
RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
          / 'bsd/DEVELOPMENT/bsd_init.o.json')
ARCHIVE = OUT / 'libGta4lWifi.a'

for source, header, _ in SOURCES:
    if not (DEVICE / source).is_file():
        raise SystemExit(f'missing source: {DEVICE / source}')
    if not (DEVICE / header).is_file():
        raise SystemExit(f'missing header: {DEVICE / header}')

if not RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text(
        '/* Bootstrap only: the next build links the real Wi-Fi probe. */\n'
        'void gta4l_wifi_probe_start(void);\n'
        'void gta4l_wifi_probe_start(void) { }\n')
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=18.0', '-Os', '-c',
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
    print('gta4l wifi: no compile record yet; linked a no-op bootstrap archive')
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
    args += ['-I', str(DEVICE), '-Wall', '-Wextra', '-Werror',
             '-Wno-missing-include-dirs', '-Wno-cast-qual',
             '-Wno-unsafe-buffer-usage', '-Wno-shadow-header']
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

ARCHIVE.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(ARCHIVE), *[str(o) for o in objects]],
               check=True)
report = {
    'sources': source_records,
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'W1 read-only probe plus W2 MPSS boot, W3 GLINK/QRTR/rmtfs/WLFW link and W4 SMMU/CE/HTC/WMI/HTT passive scan',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
