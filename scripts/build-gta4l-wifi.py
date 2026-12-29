#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l Wi-Fi W1/W2/W3/W4 MPSS archives.

Compiles the portable control-plane core, the SMEM/SMMU/TZ-PAS-W2/W3/W4/W5
adapter and the Objective-C++ network interface
with the exact compile record of bsd_init.o into build/gta4l-wifi/libGta4lWifi.a.
The code is inert unless gta4l-wifi=1 (read-only W1 probe), gta4l-wifi=2
(RPM votes, modem PAS cold boot and SMP2P wait), gta4l-wifi=3 (W2 plus
GLINK/QRTR/rmtfs/WLFW), gta4l-wifi=4 (W3 plus stage-1 SMMU, WCN3990
CE/HTC/WMI-TLV/HTT and one passive scan) or gta4l-wifi=5 (W4 plus en0,
Apple80211, join and WPA2-Personal) is present.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gta4l-wifi'
OUT.mkdir(parents=True, exist_ok=True)
PRELINK = ROOT / 'kits/XnuPrelink'
if not (PRELINK / 'native_prelink.py').is_file():
    PRELINK = ROOT.parent / 'UniXNU/kits/XnuPrelink'
sys.path.insert(0, str(PRELINK))
import native_prelink as np  # noqa: E402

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
    ('Gta4lWifiControl.c', 'Gta4lWifiControl.h', 'Gta4lWifiControl.o'),
    ('Gta4lWifiMpss.c', 'Gta4lWifiCore.h', 'Gta4lWifiMpss.o'),
]
CXX_SOURCES = [
    ('Gta4lWifiNet.cpp', 'Gta4lWifiNet.h', 'Gta4lWifiNet.o'),
]
PROFILE = os.environ.get('UNIXNU_OS_PROFILE', '')
BUILD_ID = '21H461' if (
    os.environ.get('UNIXNU_IPSW_BUILD') == '21H461' or
    'ipados-17.7.11-21H461' in PROFILE) else '22H390'
# W5 is the confirmed 22H390 station path; the untested 17.7.11 backport
# stays inert unless gta4l-wifi is passed explicitly.
DEFINES = ['-DGTA4L_WIFI_DEFAULT_MODE=5u'] if BUILD_ID == '22H390' else []
FIXTURES = {
    '21H461': ('network-original-21H461-bindings.S',
               'OriginalIONetworkingABI.h',
               'network-original-21H461.json'),
    '22H390': ('network-original-bindings.S',
               'OriginalIONetworkingABI.h',
               'network-original.json'),
}
BINDINGS = DEVICE / FIXTURES[BUILD_ID][0]
ABI_HEADER = DEVICE / FIXTURES[BUILD_ID][1]
ABI_JSON = DEVICE / FIXTURES[BUILD_ID][2]
RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
          / 'bsd/DEVELOPMENT/bsd_init.o.json')
CXX_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
ARCHIVE = OUT / 'libGta4lWifi.a'

for source, header, _ in SOURCES + CXX_SOURCES:
    if not (DEVICE / source).is_file():
        raise SystemExit(f'missing source: {DEVICE / source}')
    if not (DEVICE / header).is_file():
        raise SystemExit(f'missing header: {DEVICE / header}')
for path in (BINDINGS, ABI_HEADER, ABI_JSON):
    if not path.is_file():
        raise SystemExit(f'missing source: {path}')

if not RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text(
        '/* Bootstrap only: the next build links the real Wi-Fi probe. */\n'
        'void gta4l_wifi_probe_start(void);\n'
        'void gta4l_wifi_probe_start(void) { }\n')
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

cxx_record = json.loads(CXX_RECORD.read_text().strip().rstrip(','))
for source, header, obj in CXX_SOURCES:
    args = list(cxx_record['arguments'])
    try:
        args[args.index(cxx_record['file'])] = str(DEVICE / source)
    except ValueError:
        raise SystemExit('Objective-C++ compile record has no source path')
    try:
        args[args.index(cxx_record['output'])] = str(OUT / obj)
    except ValueError:
        raise SystemExit('Objective-C++ compile record has no output path')
    args += ['-I', str(DEVICE), *DEFINES, '-Wno-missing-include-dirs']
    subprocess.run(args, cwd=cxx_record['directory'], check=True)
    subprocess.run(['llvm-objcopy',
                    '--remove-section=__DATA,__mod_init_func',
                    '--globalize-symbol=__GLOBAL__sub_I_Gta4lWifiNet.cpp',
                    str(OUT / obj)], check=True)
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

def require(value, why):
    if not value:
        raise SystemExit('build-gta4l-wifi: ' + why)


# The registry classes derive from the original IONetworkingFamily (OriginalIONetworkingABI.h and
# network-original-bindings.S, written by scripts/record-gta4l-network-bindings.py). Every IOService slot
# the original class overrides must be this file's own, and each original class's own slots must reach
# the recorded original methods.
raw = (OUT / 'Gta4lWifiNet.o').read_bytes()
image = np.macho(raw)
symtab = next(offset for c, offset, _ in image['commands'] if c == 2)
sym_off, count, str_off, _ = struct.unpack_from('<4I', raw, symtab + 8)
symbols = []
for i in range(count):
    name_at, kind, _, _, value = struct.unpack_from('<IBBHQ', raw, sym_off + i * 16)
    symbols.append((raw[str_off + name_at:raw.index(b'\0', str_off + name_at)].decode(), value, kind))
relocations = {}
for segment in image['segments']:
    for section in segment['sections']:
        reloc_off, reloc_count = struct.unpack_from('<2I', raw, section['command_offset'] + 56)
        for i in range(reloc_count):
            address, bits = struct.unpack_from('<2I', raw, reloc_off + i * 8)
            if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                relocations[section['va'] + address] = symbols[bits & 0xffffff][0]
original = json.loads(ABI_JSON.read_text())['classes']
bound = set(re.findall(r'^\.set (\S+),', BINDINGS.read_text(), re.M))
for ours, base in {'IO80211Interface': 'IONetworkInterface', 'Gta4lNetworkStack': 'IONetworkStack'}.items():
    spec = original[base]
    table = next(value for name, value, _ in symbols if name == f'__ZTV{len(ours)}{ours}')
    names = [relocations.get(table + 16 + i * 8) for i in range(spec['slots'])]
    require(all(names) and table + 16 + spec['slots'] * 8 not in relocations, f'{ours}: exactly {spec["slots"]} compiled slots')
    own = (f'__ZN{len(ours)}{ours}', f'__ZNK{len(ours)}{ours}')
    for slot in spec['overrides']:
        require(names[slot].startswith(own), f'{ours}: slot {slot} is the original {base} override, compiled to {names[slot]}')
    for slot in range(168, spec['slots']):
        if slot in spec['pure']:
            require(names[slot].startswith(own), f'{ours}: pure slot {slot} must be its own')
        else:
            require(names[slot] == f'__ZN{len(base)}{base}11original{slot}Ev' and names[slot] in bound,
                    f'{ours}: slot {slot} reaches the original')
# The stack user client is an original instance whose IOUserClient overrides come from this table at
# run time (slots in OriginalIONetworkingABI.h): it owns only setProperties and clientClose of them.
ours = 'Gta4lNetworkStackUserClient'
client = original['IONetworkStackUserClient']
table = next(value for name, value, _ in symbols if name == f'__ZTV{len(ours)}{ours}')
names = [relocations.get(table + 16 + i * 8) for i in range(client['slots'])]
require(all(names) and table + 16 + client['slots'] * 8 not in relocations, f'{ours}: exactly {client["slots"]} slots')
owned = [i for i, name in enumerate(names) if name.startswith((f'__ZN{len(ours)}{ours}', f'__ZNK{len(ours)}{ours}'))]
require(owned == [0, 1, 7, 44, 172], f'{ours} owns ' + str(owned))
require(set(client['overrides']) - {0, 1, 7} == {44, 86, 170, 172, 173}, 'recorded stack client overrides')
undefined = {name for name, _, kind in symbols if kind == 1 and re.search(r'IONetwork(Interface|Stack)', name)}
require(undefined and undefined <= bound, 'unrecorded original imports: ' + ', '.join(sorted(undefined - bound)))
require(not any(re.search(r'IONetwork(Interface|Stack)D[01]Ev$', name) for name in undefined),
        'abstract original destructors must not be used')

xcrun = os.environ.get('XCRUN') or shutil.which('xcrun')
if not xcrun:
    candidate = Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/unixnu-linux')) / 'bin/xcrun'
    if candidate.is_file():
        xcrun = str(candidate)
if not xcrun:
    raise SystemExit('build-gta4l-wifi: xcrun not found for the original bindings')
sdk = subprocess.check_output([xcrun, '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
bindings_obj = OUT / 'network-original-bindings.o'
subprocess.run([xcrun, '--sdk', 'iphoneos', 'clang',
                '-target', os.environ.get('DARWIN_TRIPLE', 'arm64-apple-ios17.0'),
                '-isysroot', sdk, '-c', str(BINDINGS), '-o', str(bindings_obj)], check=True)
objects.append(bindings_obj)
source_records.append({
    'source': BINDINGS.name,
    'source_sha256': hashlib.sha256(BINDINGS.read_bytes()).hexdigest(),
    'header': ABI_HEADER.name,
    'header_sha256': hashlib.sha256(ABI_HEADER.read_bytes()).hexdigest(),
    'object_sha256': hashlib.sha256(bindings_obj.read_bytes()).hexdigest(),
})

ARCHIVE.unlink(missing_ok=True)
subprocess.run(['ar', 'rcs', str(ARCHIVE), *[str(o) for o in objects]],
               check=True)
report = {
    'sources': source_records,
    'build': BUILD_ID,
    'abi_header': ABI_HEADER.name,
    'bindings': BINDINGS.name,
    'abi_json': ABI_JSON.name,
    'abi_json_sha256': hashlib.sha256(ABI_JSON.read_bytes()).hexdigest(),
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'W1 read-only probe plus W2 MPSS boot, W3 GLINK/QRTR/rmtfs/WLFW link, W4 SMMU/CE/HTC/WMI/HTT passive scan and W5 en0/Apple80211/station join',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
