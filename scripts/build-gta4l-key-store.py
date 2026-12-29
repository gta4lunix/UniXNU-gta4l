#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the opt-in gta4l AppleKeyStoreState archive.

The archive contains two owned objects:

* ``Gta4lKeyStoreProbe.o`` - the board publication gate.  It publishes the
  catalog component only when ``offline-key-events=1 aks=1``, either the
  handoff says ``/chosen/ephemeral-storage`` is u32 1 or persistent Data is
  explicitly opted in with ``gta4l-key-fixture=1``, no original keystore
  load was requested and no AppleKeyStore metaclass is already registered.
* ``NativeKeyStoreEvents.late.o`` - the unchanged catalog component with its
  automatic initializer section removed.  The probe runs ``preModLoad`` and
  the component's explicit static initializer itself.

No reference-probe boot-progress rows, original AppleSEPKeyStore load path,
keys, keybags, passcode operation or persistent keybag support is included.
The archive's ``native_keyevents_probe`` is a real definition so the kernel
linker pulls it when the display probe calls it.  A bootstrap build without
an XNU compile record links a small inert stub instead, exactly like the
other two-stage board builders.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
IN_TREE = (ROOT / 'kits/XnuPrelink/native_prelink.py').is_file()
if IN_TREE:
    UNIXNU = ROOT
    DEVICE = ROOT
    PROBE = ROOT / 'kits/gta4l/Gta4lKeyStoreProbe.cpp'
    COMPONENT = ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'
    BUILDER = ROOT / 'scripts/build-arm-driver.py'
    RECORD = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              '/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
    OUT = ROOT / 'build/gta4l-key-store'
    COMPONENT_OUT = ROOT / 'build/apple-key-store-state'
else:
    UNIXNU = ROOT.parent / 'UniXNU'
    DEVICE = ROOT
    PROBE = ROOT / 'package/Gta4lKeyStoreProbe.cpp'
    COMPONENT = UNIXNU / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'
    BUILDER = UNIXNU / 'scripts/build-arm-driver.py'
    RECORD = (UNIXNU / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              '/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
    OUT = ROOT / 'build/gta4l-key-store'
    COMPONENT_OUT = UNIXNU / 'build/apple-key-store-state'

ARCHIVE = OUT / 'libGta4lKeyStore.a'
OUT.mkdir(parents=True, exist_ok=True)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def rel(path):
    try:
        return str(Path(path).relative_to(ROOT))
    except ValueError:
        return str(path)


def tool(name):
    for candidate in (f'llvm-{name}', name):
        found = shutil.which(candidate)
        if found is not None:
            return found
    raise SystemExit(f'no {name} tool for the key-store archive')


def run(command, **kwargs):
    return subprocess.run([str(value) for value in command], check=True,
                          **kwargs)


def require(value, reason):
    if not value:
        raise SystemExit(reason)


def record(path):
    return json.loads(Path(path).read_text().strip().rstrip(','))


def catalog_revision():
    catalog = tomllib.loads((UNIXNU / 'components.toml').read_text())
    for entry in catalog['component']:
        if entry['id'] == 'AppleKeyStoreState':
            return entry['revision']
    raise SystemExit('components.toml lacks AppleKeyStoreState')


def component_revision():
    if not (COMPONENT.parent / '.git').exists():
        return None
    try:
        return subprocess.check_output(
            ['git', '-C', str(COMPONENT.parent), 'rev-parse', 'HEAD'],
            text=True, stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.CalledProcessError):
        # A staged build tree may carry a submodule .git file whose gitdir is
        # outside that tree.  The catalog pin and the recorded source hash are
        # still authoritative.
        return None


def archive_symbols(archive):
    output = subprocess.run([tool('nm'), '-g', str(archive)],
                            capture_output=True, text=True, check=True).stdout
    symbols = {}
    for line in output.splitlines():
        fields = line.split()
        if len(fields) >= 2:
            symbols[fields[-1].lstrip('_')] = fields[-2]
    return symbols


def write_stub(reason):
    source = OUT / 'FirstPassStub.c'
    source.write_text(
        '/* Bootstrap only: the real archive needs an XNU compile record. */\n'
        'void native_keyevents_probe(void) {}\n'
        'unsigned native_aks_summary(char *out, unsigned capacity)\n'
        '{\n'
        '\tif (out != 0 && capacity != 0) {\n'
        '\t\tout[0] = 0;\n'
        '\t}\n'
        '\treturn 0;\n'
        '}\n')
    obj = OUT / 'FirstPassStub.o'
    compiler = shutil.which('clang')
    require(compiler is not None, 'no clang tool for the bootstrap stub')
    run([compiler, '--target=arm64-apple-ios17.0', '-ffreestanding',
         '-c', source, '-o', obj])
    ARCHIVE.unlink(missing_ok=True)
    run([tool('ar'), 'rcs', ARCHIVE, obj])
    report = {
        'schema_version': 1,
        'mode': 'bootstrap inert stub; the real archive needs an XNU compile '
                'record',
        'reason': reason,
        'archive': {'path': str(ARCHIVE), 'sha256': sha(ARCHIVE)},
        'key_store_linked': False,
        'ephemeral_only': False,
        'persistent_fixture_opt_in': 'gta4l-key-fixture=1',
        'original_sep_load': False,
        'secure_storage': False,
        'service_published_at_runtime': False,
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'gta4l key store: {reason}; linked an inert bootstrap stub')
    raise SystemExit(0)


if not PROBE.is_file():
    raise SystemExit(f'missing board probe: {PROBE}')
if not COMPONENT.is_file():
    raise SystemExit(f'missing catalog component: {COMPONENT}')
if not BUILDER.is_file():
    raise SystemExit(f'missing build-arm-driver.py: {BUILDER}')
if not RECORD.is_file():
    write_stub(f'no XNU compile record at {RECORD}')

pinned = catalog_revision()
_local_revision = component_revision()
if _local_revision is not None:
    require(_local_revision == pinned,
            'AppleKeyStoreState checkout differs from the catalog pin')

# 1. Build the unchanged catalog object, then remove its automatic initializer
#    and expose it for the probe's explicit preModLoad/postModLoad sequence.
run([sys.executable, BUILDER, 'AppleKeyStoreState'], cwd=UNIXNU)
component_object = COMPONENT_OUT / 'NativeKeyStoreEvents.o'
require(component_object.is_file(),
        f'build-arm-driver.py did not create {component_object}')
late_object = OUT / 'NativeKeyStoreEvents.late.o'
run([tool('objcopy'), '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     str(component_object), str(late_object)])

# 2. Compile the board gate with the exact XNU compile record.
compile_record = record(RECORD)
arguments = list(compile_record['arguments'])
try:
    arguments[arguments.index(compile_record['file'])] = str(PROBE)
except ValueError:
    raise SystemExit(f'{RECORD}: no source path')
try:
    arguments[arguments.index('-o') + 1] = str(OUT / 'Gta4lKeyStoreProbe.o')
except (ValueError, IndexError):
    raise SystemExit(f'{RECORD}: no output path')
cleaned = []
index = 0
while index < len(arguments):
    value = arguments[index]
    if value == '-Xclang' and index + 1 < len(arguments) and \
            arguments[index + 1].startswith('-W'):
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
            '-I', str(UNIXNU / '.cache/xnu-work/osfmk')]
run(cleaned, cwd=compile_record['directory'])

# 3. Link both owned objects into one archive.  The probe's definition of
#    native_keyevents_probe is what the display probe references.
ARCHIVE.unlink(missing_ok=True)
environment = dict(os.environ, ZERO_AR_DATE='1')
run([tool('ar'), 'rcs', str(ARCHIVE), str(OUT / 'Gta4lKeyStoreProbe.o'),
     str(late_object)], env=environment)

symbols = archive_symbols(ARCHIVE)
for name in ('native_keyevents_probe', 'native_aks_summary',
             'native_aks_state_enabled', 'native_keyevents_allocate'):
    require(name in symbols, f'archive lacks {name}')
require('GLOBAL__sub_I_NativeKeyStoreEvents.cpp' in symbols,
        'archive lacks the component static initializer')
require('boot_progress_ext' not in symbols,
        'archive must not depend on boot-progress extension rows')

report = {
    'schema_version': 1,
    'mode': 'offline AppleKeyStoreState fixture (ephemeral or explicit gta4l-key-fixture=1 persistent Data); state answers only',
    'catalog_revision': pinned,
    'component_revision': _local_revision,
    'sources': {
        rel(PROBE): sha(PROBE),
        rel(COMPONENT): sha(COMPONENT),
    },
    'objects': {
        'component': {'path': rel(component_object),
                      'sha256': sha(component_object)},
        'component_late': {'path': rel(late_object),
                           'sha256': sha(late_object)},
        'probe': {'path': rel(OUT / 'Gta4lKeyStoreProbe.o'),
                  'sha256': sha(OUT / 'Gta4lKeyStoreProbe.o')},
    },
    'archive': {'path': rel(ARCHIVE), 'sha256': sha(ARCHIVE)},
    'key_store_linked': True,
    'ephemeral_only': False,
    'persistent_fixture_opt_in': 'gta4l-key-fixture=1',
    'original_sep_load': False,
    'secure_storage': False,
    'key_operations_available': False,
    'boot_progress_ext': False,
    'automatic_component_constructor_removed': True,
    'service_published_at_runtime': False,
    'runtime_abi_qualified_separately': True,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE}')
print('AppleKeyStoreState is linked behind the explicit board fixture gate.')
