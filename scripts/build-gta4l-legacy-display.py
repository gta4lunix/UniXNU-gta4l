#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l original Legacy display archive.

The board keeps Apple's original ``IOMobileFramebufferLegacy`` lifecycle and
supplies an owned concrete backend: the catalog ``GopFramebuffer``
``NativeLegacyDisplay`` plus this board's late probe.  The probe attaches a
runtime ``IOPlatformDevice`` backed only by the real firmware GOP memory, so
QuartzCore's original CPU renderer can draw into the bootloader-lit
framebuffer.  No panel timing, vendor compatible string or ADT node is
invented.

Adapted with credit from xVanTuring/UniXNU-tb128fu
``a9c3863dedbee6f319bff16d3b609ec6cef409bf``
(``scripts/build-gop-legacy-display.py``).  The TB128FU touch, GPU, key
store, HID, RPM and USB-log objects and their firmware inputs are not built
here; those are separate board decisions.

The archive is qualified against a *reference candidate*: a board kernel of
this OS build for which the runtime metaclass observation was recorded.  The
current kernel must carry the same original display family at the same
addresses and bytes, apart from ``__DATA_CONST`` words that prelinking bound
to the same kernel symbols.  The shared build script force-loads
``build/native-legacy-display/libNativeLegacyDisplay.late.a`` when
``XNU_NATIVE_LEGACY_DISPLAY=1`` and re-verifies this report.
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
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
FAMILY = 'com.apple.iokit.IOMobileGraphicsFamily'
FAMILY_TEXT_SHA = '2e044ee68c1650397e1435234ca6459206262e4c7ed709cb7131c6f664f9bd9b'
SLOTS = 358
OWNED = [0, 1, 7, 14, 84, 86, 87, 141, 155, 184, 188, 288, 290, 296, 301]

IN_TREE = (ROOT / 'kits/XnuPrelink/native_prelink.py').is_file()
if IN_TREE:
    DEVICE_ROOT = Path(os.environ['UNIXNU_DEVICE'])
    PRELINK_KIT = ROOT / 'kits/XnuPrelink'
    KERNEL = ROOT.parent / 'kernel/kernel.macho'
    PROBE = ROOT / 'kits/gta4l/Gta4lLegacyDisplayProbe.cpp'
    TREE_PROBE = 'kits/gta4l/Gta4lLegacyDisplayProbe.cpp'
else:
    DEVICE_ROOT = ROOT
    PRELINK_KIT = ROOT.parent / 'UniXNU' / 'kits/XnuPrelink'
    KERNEL = (ROOT.parent / 'UniXNU' / 'out/gta4l/ipados-17.7.11-21H461'
              / 'gta4l_fullroot/kernel/kernel.macho')
    PROBE = ROOT / 'package/Gta4lLegacyDisplayProbe.cpp'
    TREE_PROBE = 'package/Gta4lLegacyDisplayProbe.cpp'

ARCHIVE = OUT / 'libNativeLegacyDisplay.late.a'
REFERENCE = Path(os.environ.get(
    'GTA4L_LEGACY_DISPLAY_REFERENCE',
    str(DEVICE_ROOT / 'out/gta4l/legacy-class-reference')))
REFERENCE_CANDIDATE = REFERENCE / 'native-owner-mobile-graphics-candidate.macho'
REFERENCE_OBSERVATION = REFERENCE / 'gdb-stop.json'
STAGED_CANDIDATE = ROOT / 'build/xnu-prelink/native-owner-mobile-graphics-candidate.macho'
STAGED_OBSERVATION = (ROOT / 'build/darwinboot-owner-hvf-mobile-graphics-legacy-class'
                      / 'gdb-stop.json')
AUDIT = ROOT / 'build/display-analysis/mobile-graphics-legacy-abi.json'
PROBE_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
                / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
C_RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')
if IN_TREE:
    TREE_STUBS = 'kits/gta4l/Gta4lLegacyDisplayStubs.c'
else:
    TREE_STUBS = 'package/Gta4lLegacyDisplayStubs.c'


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def tool(name):
    for candidate in (f'llvm-{name}', name):
        found = shutil.which(candidate)
        if found is not None:
            return found
    raise SystemExit(f'no {name} tool for the Legacy display archive')


def run(command, **kwargs):
    return subprocess.run([str(value) for value in command], check=True, **kwargs)


def require(value, reason):
    if not value:
        raise SystemExit(reason)


def record(path):
    return json.loads(Path(path).read_text().strip().rstrip(','))


def bootstrap(reason):
    ARCHIVE.unlink(missing_ok=True)
    tool('ar')
    run([tool('ar'), 'rcs', ARCHIVE])
    report = {
        'schema_version': 1,
        'mode': 'bootstrap no-op; the display archive needs the reference '
                'candidate, its runtime observation and a prior kernel build',
        'reason': reason,
        'archive': {'path': str(ARCHIVE), 'sha256': sha256(ARCHIVE),
                    'objects': []},
        'runtime_observation_qualified': False,
        'original_instructions_modified': False,
        'display_presented': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'gta4l Legacy display: {reason}; linked an empty bootstrap archive')
    raise SystemExit(0)


if not IN_TREE:
    bootstrap('run this builder from the UniXNU kernel tree')
if not PROBE_RECORD.is_file():
    bootstrap('no XNU compile record yet')
if not KERNEL.is_file():
    bootstrap(f'no previous board kernel at {KERNEL}')

sys.path.insert(0, str(PRELINK_KIT))
from native_prelink import macho, backed_offset  # noqa: E402


def segment_reader(path):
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
    names = {}
    output = subprocess.run([tool('nm'), str(path)], capture_output=True,
                            text=True, check=True).stdout
    for line in output.splitlines():
        parts = line.split()
        # Absolute symbols are synthetic binding labels (original-bindings.S)
        # and can share an address with a real definition; prefer sections.
        if len(parts) == 3 and parts[1] not in ('A', 'a'):
            names.setdefault(int(parts[0], 16), parts[2])
    return names


def family_extents(path):
    return sorted((entry['segment'], entry['va'], entry['size'])
                  for entry in record(path.with_suffix('.json'))['extents']
                  if entry['module'] == FAMILY)


if not REFERENCE_CANDIDATE.is_file():
    bootstrap(f'missing the reference candidate at {REFERENCE_CANDIDATE}')
if not REFERENCE_OBSERVATION.is_file():
    bootstrap(f'missing the runtime observation at {REFERENCE_OBSERVATION}')

reference_plan = record(REFERENCE_CANDIDATE.with_suffix('.json'))
require(sha256(REFERENCE_CANDIDATE) == reference_plan['candidate_sha256'],
        'Reference candidate identity does not match its prelink report')
observation = json.loads(REFERENCE_OBSERVATION.read_text())
require(observation.get('kernel_sha256') == reference_plan['candidate_sha256'],
        'Runtime observation belongs to another kernel')
require(observation.get('qemu_accelerator') == 'tcg',
        'Runtime observation was not recorded on the Linux TCG fixture')
require(observation.get('function_entry_arguments') is not None and
        observation.get('entry_kernel_bytes_match') is not None and
        observation.get('function_return_stack_matched'),
        'Runtime observation lacks the metaclass entry/return evidence')
arguments = [int(value, 16)
             for value in observation['function_entry_arguments']]
data_extents = [entry for entry in reference_plan['extents']
                if entry['module'] == FAMILY and
                entry['segment'] == '__DATA']
require(any(entry['va'] <= arguments[0] < entry['va'] + entry['size']
            for entry in data_extents),
        'Runtime observation did not allocate the family metaclass storage')
require(arguments[2:4] == [0xfffffff006b31400, 0x18a0],
        'Runtime observation is not the IOMobileFramebufferLegacy metaclass')
require(bytes.fromhex(observation['entry_kernel_bytes_match']['bytes']) ==
        b'IOMobileFramebufferLegacy\0',
        'Runtime observation did not select the Legacy class name')
regions = observation.get('entry_regions', {})
require('0:0:80' in regions,
        'Runtime observation lacks the metaclass storage bytes')
raw = bytes.fromhex(regions['0:0:80']['bytes'])
require(struct.unpack_from('<Q', raw, 16)[0] == arguments[2] and
        struct.unpack_from('<Q', raw, 24)[0] == arguments[1] and
        struct.unpack_from('<I', raw, 32)[0] == arguments[3],
        'Runtime metaclass fields disagree with the qualified constructor')

require(family_extents(REFERENCE_CANDIDATE) == family_extents(KERNEL),
        'The original display family lies at other addresses in this kernel')
read_reference = segment_reader(REFERENCE_CANDIDATE)
read_board = segment_reader(KERNEL)
reference_names = board_names = None
for segment, va, size in family_extents(REFERENCE_CANDIDATE):
    reference_bytes = read_reference(va, size)
    board_bytes = read_board(va, size)
    if segment != '__DATA_CONST':
        require(reference_bytes == board_bytes,
                f'The original display family {segment} differs in this kernel')
        continue
    for at in range(0, size, 8):
        if reference_bytes[at:at + 8] == board_bytes[at:at + 8]:
            continue
        if reference_names is None:
            reference_names = symbol_names(REFERENCE_CANDIDATE)
            board_names = symbol_names(KERNEL)
        before = struct.unpack_from('<Q', reference_bytes, at)[0]
        after = struct.unpack_from('<Q', board_bytes, at)[0]
        require(reference_names.get(before) and
                reference_names.get(before) == board_names.get(after),
                f'{va + at:#x}: the original display family binds another '
                'kernel symbol in this kernel')
require(reference_plan['original_executable_sha256'][FAMILY] == FAMILY_TEXT_SHA,
        'Reference candidate does not carry the qualified original display family')

STAGED_CANDIDATE.parent.mkdir(parents=True, exist_ok=True)
shutil.copyfile(REFERENCE_CANDIDATE, STAGED_CANDIDATE)
shutil.copyfile(REFERENCE_CANDIDATE.with_suffix('.json'),
                STAGED_CANDIDATE.with_suffix('.json'))
STAGED_OBSERVATION.parent.mkdir(parents=True, exist_ok=True)
shutil.copyfile(REFERENCE_OBSERVATION, STAGED_OBSERVATION)
(ROOT / 'build/display-analysis').mkdir(parents=True, exist_ok=True)
run([sys.executable, ROOT / 'scripts/audit-mobile-graphics-legacy.py'])
audit = json.loads(AUDIT.read_text())
pure = audit['abstract_slots']
methods = audit['methods']

header = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the exact original class, not source-level access
// to its private fields. The actual original metadata supplies its full
// Framebuffer/Service/IOService ancestry. Only qualified base prototypes may
// be called from source; opaque entries are original dispatch targets only.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x18a0-sizeof(IOService)];
public:
 // Both fields are qualified by the complete original slot-249 getter.
 // This modifies this object's own mode state, never a vtable or executable.
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));return request;
 }
 // The real normal scanout backend removes its pending head before calling
 // slot 295. Slot 312 is a discard path (terminal state 8), not presentation.
 // The queue is a tail queue (head at +5480, tail pointer at +5488, each request's next at +2960 and previous-link at +2968): taking the head
 // moves the next request, if a client already queued one behind it (int-132: swap 3 arrived during swap 2's GPU copy and the old
 // single-entry form refused to retire swap 2, so every wait on it stayed busy), up to the head. The original queue's reference
 // moves to the current-swap slot for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);
  if(previous!=self+5480)return false;
  if(next) {
   const void *link=self+5480;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,&link,8);
  } else if(tail!=bytes+2960)return false;
  memcpy(self+5472,&request,8);
  if(next) {memcpy(self+5480,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);memcpy(self+5488,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for index in range(168, SLOTS):
    if index == 184:
        header += ' virtual bool isMainDisplay();\n'
    elif index == 188:
        header += ' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif index == 213:
        header += (' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,'
                   'char *,uint32_t *)=0;\n')
    elif index == 249:
        header += ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif index == 290:
        header += ' virtual void kickSwapQueue();\n'
    elif index == 296:
        header += ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif index == 301:
        header += ' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif index == 295:
        header += ' virtual void completeCurrentSwap();\n'
    elif index == 337:
        header += (' virtual IOReturn collectCompletionReports(uint32_t,void *,'
                   'uint32_t *,uint32_t)=0;\n')
    elif index == 288:
        header += ' virtual bool startHardware();\n'
    elif index in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{index}()=0;\n'
    else:
        header += (' virtual __attribute__((deprecated("Unclassified ABI: '
                   'never call from source"))) void opaque'
                   f'{index}();\n')
header += '};\n'
header += ('static_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0,'
           '"Actual original instance extent");\n')
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

run([sys.executable, ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'])
obj = OUT / 'NativeLegacyDisplay.o'
raw_object = obj.read_bytes()
image = macho(raw_object)
symbol_table = next(offset for command, offset, _ in image['commands']
                    if command == 2)
symbol_offset, count, string_offset, _ = struct.unpack_from(
    '<4I', raw_object, symbol_table + 8)
symbols = []
for index in range(count):
    name_offset, kind, section, _, value = struct.unpack_from(
        '<IBBHQ', raw_object, symbol_offset + index * 16)
    start = string_offset + name_offset
    name = raw_object[start:raw_object.index(b'\0', start)].decode()
    symbols.append((name, value, kind))
vtable = next(value for name, value, _ in symbols
              if name == '__ZTV19NativeLegacyDisplay')
relocations = {}
for segment in image['segments']:
    for section in segment['sections']:
        if section['va'] <= vtable < section['va'] + section['size']:
            offset, count = struct.unpack_from(
                '<II', raw_object, section['command_offset'] + 56)
            for index in range(count):
                at, bits = struct.unpack_from('<2I', raw_object,
                                              offset + index * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    relocations[section['va'] + at] = symbols[
                        bits & 0xffffff][0]
compiled = [relocations.get(vtable + 16 + index * 8)
            for index in range(SLOTS)]
require(all(compiled) and vtable + 16 + SLOTS * 8 not in relocations,
        'Exact owned 358-entry vtable')

def candidate_read(va, length):
    data = STAGED_CANDIDATE.read_bytes()
    at = backed_offset(macho(data)['segments'], va, length, len(data))
    return data[at:at + length]


reference_data = STAGED_CANDIDATE.read_bytes()
reference_image = macho(reference_data)
names = {name: value for value, group in
         __import__('native_prelink').exports(reference_data,
                                              reference_image).items()
         for name in group}
bindings = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass':
        0xfffffff0057865cc,
    '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff005786618,
    '__ZN25IOMobileFramebufferLegacy10gMetaClassE': 0xfffffff006b35940,
    '__ZTV25IOMobileFramebufferLegacy': int(audit['legacy_vptr'], 16) - 16,
}
owned = []
native = []
for index, name in enumerate(compiled):
    expected = int(methods[index]['address'], 16)
    if name.startswith(('__ZN19NativeLegacyDisplay',
                        '__ZNK19NativeLegacyDisplay')):
        owned.append(index)
        require(index in OWNED or index in pure,
                'Only qualified own methods and guarded leaves override')
    elif '25IOMobileFramebufferLegacy' in name:
        require(index not in pure,
                'No unresolved original abstract backend target')
        bindings[name] = expected
    else:
        require(index < 168 and names.get(name) == expected,
                'Actual inherited native base symbol ' + str(index))
        native.append(index)
require(owned == sorted(OWNED + pure), 'Exact owned method set')
undefined = {name for name, _, kind in symbols
             if kind == 1 and 'IOMobileFramebufferLegacy' in name}
require(undefined == set(bindings),
        'All and only actual original-class imports qualified')

for name, address, field, wide in [
        ('descriptor', 0xfffffff004b9ead0, 48, True),
        ('width', 0xfffffff004b9ebbc, 88, True),
        ('height', 0xfffffff004b9ebc4, 96, True),
        ('stride', 0xfffffff004b9ebd4, 104, True),
        ('allocation', 0xfffffff004b9ebfc, 144, True),
        ('format', 0xfffffff004b9ebac, 128, False),
        ('planes', 0xfffffff004b9ebf4, 152, False)]:
    expected = ((0xf9400000 if wide else 0xb9400000) |
                ((field // (8 if wide else 4)) << 10))
    require(candidate_read(address, 8) ==
            struct.pack('<2I', expected, 0xd65f03c0),
            'Exact original surface getter ' + name)
    bindings['_native_legacy_surface_' + name] = address

require(candidate_read(0xfffffff005796720, 16) ==
        bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8') and
        candidate_read(0xfffffff005796830, 4) == bytes.fromhex('08ed4af9') and
        candidate_read(0xfffffff00579685c, 16) ==
        bytes.fromhex('e2230091c3008052240080521684ff97') and
        candidate_read(0xfffffff005795fbc, 4) == bytes.fromhex('0ab182d2'),
        'Original vsync sender, its +5592 queue and six-word send')
bindings['_native_legacy_vsync_notify'] = 0xfffffff005796720
require(int(methods[301]['address'], 16) == 0xfffffff00579ea5c and
        candidate_read(0xfffffff00579ea68, 8) ==
        bytes.fromhex('888888d28888a0f2') and
        candidate_read(0xfffffff00579ec54, 4) == bytes.fromhex('08b544f9'),
        'Original slot-301 refresh words with the 1/60 s minimum')
require(candidate_read(0xfffffff00579ebb8, 16) ==
        bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8') and
        candidate_read(0xfffffff00579ed54, 16) ==
        bytes.fromhex('086540f90173ff90218c0c9100013fd6'),
        'Original setDisplayRefreshProperties publishing IOMFBDisplayRefresh')
bindings['_native_legacy_set_refresh_properties'] = 0xfffffff00579ebb8


def branch(pc):
    word = struct.unpack('<I', candidate_read(pc, 4))[0]
    require(word & 0xfc000000 == 0x94000000,
            'Actual protected base call')
    value = word & 0x3ffffff
    return pc + 4 * (value - (1 << 26) if value & (1 << 25) else value)


require(branch(0xfffffff0057865fc) == 0xfffffff00577b510 and
        branch(0xfffffff005786630) == 0xfffffff00577b55c,
        'Original protected Legacy C2/D2 really call their original bases')
require(candidate_read(0xfffffff005787ef8, 16) ==
        bytes.fromhex('080040f9088144f900013fd6e0000037'),
        'Original bool start_hardware() call and result check')
getter = int(methods[249]['address'], 16)
for offset, field in [(0x30, 5808), (0x58, 5812)]:
    require(struct.unpack('<I', candidate_read(getter + offset, 4))[0] ==
            0xb9400000 | ((field // 4) << 10) | (8 << 5) | 8,
            'Actual original width/height getter fields')
require(int(methods[295]['address'], 16) == 0xfffffff005795b88 and
        candidate_read(0xfffffff005795b98, 16) ==
        bytes.fromhex('e00740f9280080520101001272d3ff97'),
        'Actual original slot-295 passes true to the normal completion body')
require(candidate_read(0xfffffff00578aa7c, 24) ==
        bytes.fromhex('080040f9084545f9030080d2e20303aa0400805200013fd6'),
        'Original completion calls optional report slot 337')
require(candidate_read(0xfffffff005777e9c, 16) ==
        bytes.fromhex('080040f908e142f900013fd6c0000036'),
        'Original isMainDisplay dispatch uses only self')

assembly = OUT / 'original-bindings.S'
assembly.write_text(''.join(f'.globl {name}\n.set {name}, {value:#x}\n'
                            for name, value in sorted(bindings.items())))
compile_record = record(PROBE_RECORD)
compiler = compile_record['arguments'][0]
run([compiler, '-Werror', '--target=arm64-apple-ios17.0', '-c',
     str(assembly), '-o', str(OUT / 'original-bindings.o')],
    cwd=compile_record['directory'])
late = OUT / 'NativeLegacyDisplay.late.o'
run([tool('objcopy'), '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp',
     str(obj), str(late)])


def code_bytes(data, info):
    section = next(section for segment in info['segments']
                   for section in segment['sections']
                   if section['name'] == '__text')
    return data[section['fileoff']:section['fileoff'] + section['size']]


require(code_bytes(raw_object, image) ==
        code_bytes(late.read_bytes(), macho(late.read_bytes())),
        'Only owned initializer section registration changes')

probe_arguments = list(compile_record['arguments'])
try:
    probe_arguments[probe_arguments.index(compile_record['file'])] = str(PROBE)
except ValueError:
    raise SystemExit(f'{PROBE_RECORD}: no source path')
try:
    probe_arguments[probe_arguments.index('-o') + 1] = str(OUT / 'LegacyDisplayProbe.o')
except (ValueError, IndexError):
    raise SystemExit(f'{PROBE_RECORD}: no output path')
cleaned = []
index = 0
while index < len(probe_arguments):
    value = probe_arguments[index]
    if value == '-Xclang' and index + 1 < len(probe_arguments) and \
            probe_arguments[index + 1].startswith('-W'):
        index += 1
    elif value.startswith('-W'):
        pass
    else:
        cleaned.append(value)
    index += 1
cleaned += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-Wno-unknown-warning-option', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
            '-Wno-missing-designated-field-initializers',
            '-Wno-unused-but-set-global',
            '-I', str(ROOT / '.cache/xnu-work/osfmk')]
run(cleaned, cwd=compile_record['directory'])

stub_record = record(C_RECORD)
stub_arguments = list(stub_record['arguments'])
stub_source = ROOT / TREE_STUBS
try:
    stub_arguments[stub_arguments.index(stub_record['file'])] = str(stub_source)
except ValueError:
    raise SystemExit(f'{C_RECORD}: no source path')
try:
    stub_arguments[stub_arguments.index('-o') + 1] = str(OUT / 'Gta4lLegacyDisplayStubs.o')
except (ValueError, IndexError):
    raise SystemExit(f'{C_RECORD}: no output path')
cleaned = []
index = 0
while index < len(stub_arguments):
    value = stub_arguments[index]
    if value == '-Xclang' and index + 1 < len(stub_arguments) and \
            stub_arguments[index + 1].startswith('-W'):
        index += 1
    elif value.startswith('-W'):
        pass
    else:
        cleaned.append(value)
    index += 1
cleaned += ['-Wall', '-Wextra', '-Werror',
            '-Wno-missing-designated-field-initializers']
run(cleaned, cwd=stub_record['directory'])

run([sys.executable, ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'])
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([tool('objcopy'), '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     str(gop / 'NativeGOPPresenter.o'), str(gop_late)])
require(code_bytes((gop / 'NativeGOPPresenter.o').read_bytes(),
                   macho((gop / 'NativeGOPPresenter.o').read_bytes())) ==
        code_bytes(gop_late.read_bytes(), macho(gop_late.read_bytes())),
        'Owned presenter instructions unchanged by late init staging')

objects = [late, OUT / 'original-bindings.o', OUT / 'LegacyDisplayProbe.o',
           OUT / 'Gta4lLegacyDisplayStubs.o', gop_late]
ARCHIVE.unlink(missing_ok=True)
environment = dict(os.environ, ZERO_AR_DATE='1')
run([tool('ar'), 'rcs', str(ARCHIVE), *[str(obj) for obj in objects]],
    env=environment)

# Offline user-client ABI: the compiler-qualified native IOUserClient base has
# 186 slots; the probe wraps externalMethod (168) and
# registerNotificationPort (175), so its vtable copy must cover both and the
# qualified base. The 256-slot copy is a conservative bound inside __DATA_CONST.
probe_text = (ROOT / TREE_PROBE).read_text()
slots = re.search(r'kVtableSlots\s*=\s*(\d+)', probe_text)
require(slots is not None, 'probe does not declare kVtableSlots')
require(int(slots.group(1)) >= 186, 'probe vtable copy does not cover the qualified 186 slots')
require(int(slots.group(1)) > 175, 'probe vtable copy does not cover the wrapped slots')

# The cached-source path binds the kernel's PoC D-cache invalidate directly;
# the previous kernel must export it so the link cannot fall back silently.
kernel_symbols = subprocess.check_output(
    [tool('nm'), '-g', str(KERNEL)], text=True, errors='replace')
require('_FlushPoC_DcacheRegion' in kernel_symbols,
        'kernel does not export FlushPoC_DcacheRegion')
object_symbols = subprocess.check_output(
    [tool('nm'), '-u', str(obj)], text=True, errors='replace')
require('_FlushPoC_DcacheRegion' in object_symbols,
        'cached source path does not reference FlushPoC_DcacheRegion')

sources = [ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
           ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
           ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
           ROOT / TREE_PROBE,
           ROOT / TREE_STUBS,
           ROOT / 'scripts/build-arm-driver.py',
           ROOT / 'scripts/audit-mobile-graphics-legacy.py',
           ROOT / 'scripts/build-gta4l-legacy-display.py']
report = {
    'schema_version': 1,
    'mode': 'owned concrete backend on the unchanged original Legacy '
            'lifecycle; CPU presentation through the real GOP framebuffer',
    'reference': {
        'candidate_sha256': reference_plan['candidate_sha256'],
        'original_sha256': reference_plan['original_sha256'],
        'observation_sha256': sha256(REFERENCE_OBSERVATION),
        'observation_accelerator': observation['qemu_accelerator'],
        'observation_kernel_sha256': observation['kernel_sha256'],
        'metaclass': observation['function_entry_arguments'][0],
        'parent': observation['function_entry_arguments'][2],
        'instance_bytes': observation['function_entry_arguments'][3],
    },
    'board_kernel': {'path': str(KERNEL), 'sha256': sha256(KERNEL)},
    'source_sha256': {str(path.relative_to(ROOT)): sha256(path)
                      for path in sources},
    'generated_abi_sha256': sha256(OUT / 'OriginalLegacyFramebufferABI.h'),
    'original_candidate_sha256': sha256(STAGED_CANDIDATE),
    'original_audit_sha256': sha256(AUDIT),
    'compiled_object_sha256': sha256(obj),
    'late_object_sha256': sha256(late),
    'archive_sha256': sha256(ARCHIVE),
    'bindings': {name: hex(value) for name, value in bindings.items()},
    'virtual_entries': SLOTS,
    'owned_entries': owned,
    'inherited_native_entries': native,
    'guarded_backend_leaves': [index for index in pure
                               if index not in (213, 337)],
    'original_instructions_modified': False,
    'driver_initialized': False,
    'runtime_observation_qualified': True,
    'display_presented': False,
    'desktop': False,
    'key_store_linked': False,
    'hid_linked': False,
    'touch_linked': False,
    'gpu_handoff_linked': True,
    'gpu_handoff_enabled': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE}')
print('The original Legacy lifecycle is unchanged; the backend is owned and '
      'the runtime metaclass observation is recorded.')
