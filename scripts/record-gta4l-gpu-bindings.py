#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Record the original IOGPUFamily accelerator base that the gta4l GPU accelerator subclasses.

Same method as scripts/record-gta4l-network-bindings.py (adapted from Trogdor-ipadOS
tools/record_network_bindings.py, BSD-2-Clause), for the pinned 21H461 and 22H390 kernelcaches. Metal discovery
on iPadOS matches IOServiceMatching("IOAcceleratorES"); the original IOGPUFamily is prelinked, so the gta4l
AGXAccelerator derives from its IOAcceleratorES (an IOService of 0x88 bytes with no operational overrides). This
finds the class's metaclass registration, its one dispatch table, protected constructor and base destructor by
instruction shape, checks the slot count and the IOService slots it overrides, and writes the declaration and the
addresses at the OS profile slide. The written files hold addresses, sizes and slot numbers only.

Usage: record-gta4l-gpu-bindings.py <original kernelcache.decompressed> [--slide -0x1000000] [--output DIR]
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
PRELINK = ROOT / 'kits/XnuPrelink'
if not (PRELINK / 'native_prelink.py').is_file():
    PRELINK = ROOT.parent / 'UniXNU/kits/XnuPrelink'
sys.path.insert(0, str(PRELINK))
import native_prelink as np  # noqa: E402

BUILDS = {
    '21H461': {
        'kernelcache_sha256': 'f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7',
        'family_text_sha256': 'd372b021ff816aaf6f2e3ca991d0f88d2322af0e06e6bb739740f5d6d5f23b35',
        'suffix': '-21H461',
    },
    '22H390': {
        'kernelcache_sha256': '6cbf58bc00841c3e76af9c6731a6435a788088b9497c0cd8d675b37fceb0e028',
        'family_text_sha256': 'f3c997677c316921eff8af9c49cca609eeec787431e900ebe0d9799d08369183',
        'suffix': '',
    },
}
FAMILY = 'com.apple.iokit.IOGPUFamily'
IOSERVICE_SLOTS = 168
BASES = {'IOService': 168}
# name: (base, instance size, slots, pure slots, base slots the original overrides, bound). A bound class is subclassed in C++ and its
# code is linked by address; the other is allocated by name at run time (its class name is what a sandbox checks) and gets a copy of
# its own table with every override but the destructors and getMetaClass replaced, so its slots are recorded and nothing is bound.
CLASSES = {
    'IOAcceleratorES': ('IOService', 0x88, 168, [], [0, 1, 7], True),
}
OUTPUT = ROOT / 'package'


def require(value, message):
    if not value:
        raise SystemExit('record-gta4l-gpu-bindings: ' + message)


def page(pc, word):
    immediate = ((word >> 5) & 0x7ffff) << 2 | ((word >> 29) & 3)
    if immediate & (1 << 20):
        immediate -= 1 << 21
    return (pc & ~4095) + (immediate << 12)


def branch(pc, word):
    immediate = word & 0x3ffffff
    return pc + 4 * (immediate - (1 << 26) if immediate & (1 << 25) else immediate)


def is_adrp(word, register):
    return word & 0x9f00001f == 0x90000000 | register


def is_add(word, register):
    return word & 0xffc003ff == 0x91000000 | register << 5 | register


def is_bl(word):
    return word & 0xfc000000 == 0x94000000


def is_b(word):
    return word & 0xfc000000 == 0x14000000


def mangled(cls, method):
    return f'__ZN{len(cls)}{cls}{len(method)}{method}Ev'


def record(kernelcache, slide):
    data = kernelcache.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    build_name, build = next(((name, spec) for name, spec in BUILDS.items()
                             if spec['kernelcache_sha256'] == digest), (None, None))
    require(build is not None, 'unexpected original kernelcache')
    family_text_sha = build['family_text_sha256']
    top = np.macho(data)
    segments = top['segments']

    def read(va, length):
        at = np.backed_offset(segments, va, length, len(data))
        return data[at:at + length]

    def word(va):
        return struct.unpack('<I', read(va, 4))[0]

    def qword(va):
        return struct.unpack('<Q', read(va, 8))[0]

    info = next(s for s in segments if s['name'] == '__PRELINK_INFO')
    metadata = np.unserialize_xml(read(info['va'], info['filesize']))
    entry = next(e for e in metadata['_PrelinkInfoDictionary'] if e['CFBundleIdentifier'] == FAMILY)
    kext = np.macho(data, np.backed_offset(segments, entry['_PrelinkExecutableLoadAddr'], 32, len(data)))
    seg = {s['name']: s for s in kext['segments']}
    text, const = seg['__TEXT_EXEC'], seg['__DATA_CONST']
    require(hashlib.sha256(read(text['va'], text['size'])).hexdigest() == family_text_sha, 'IOGPUFamily instructions differ')
    names = {}
    for address, symbols in np.exports(data, top).items():
        for name in symbols:
            names[name] = address

    def stub_target(va):
        first, second, third = struct.unpack('<3I', read(va, 12))
        require(is_adrp(first, 16) and second & 0xffc003ff == 0xf9400210 and third == 0xd61f0200, 'import stub shape')
        return qword(page(va, first) + ((second >> 10) & 4095) * 8)

    def calls(va, name):
        return stub_target(va) == names[name]

    cstrings = next(s for s in seg['__TEXT']['sections'] if s['name'] == '__cstring')
    strings = read(cstrings['va'], cstrings['size'])
    code = read(text['va'], text['size'])
    words = struct.unpack(f'<{len(code) // 4}I', code)
    base_tables = {b: struct.unpack(f'<{n}Q', read(names[f'__ZTV{len(b)}{b}'] + 16, n * 8)) for b, n in BASES.items()}
    report, bindings = {'kernelcache_sha256': digest, 'family': FAMILY, 'family_text_sha256': family_text_sha,
                        'slide': slide, 'classes': {}}, {}
    for cls, (base_name, size, slots, pure, overrides, bound) in CLASSES.items():
        base, base_slots = base_tables[base_name], BASES[base_name]
        at = strings.find(cls.encode() + b'\0')
        while at > 0 and strings[at - 1] != 0:
            at = strings.find(cls.encode() + b'\0', at + 1)
        require(at >= 0, cls + ' name')
        name_va = cstrings['va'] + at
        # OSMetaClass(this = metaclass, "name", &IOService::gMetaClass, size): x0, x1, x2 and w3 are loaded around the name
        # load in any order (the 22H390 compiler schedules them differently from IONetworkingFamily), then bl the constructor.
        found = []
        for i in range(6, len(words) - 12):
            pc = text['va'] + 4 * i
            if not (is_adrp(words[i], 1) and is_add(words[i + 1], 1) and page(pc, words[i]) + ((words[i + 1] >> 10) & 4095) == name_va):
                continue
            meta = superclass = registered = None
            call = None
            for j in range(i - 6, i + 10):
                w, pj = words[j], text['va'] + 4 * j
                if j < i and is_adrp(w, 0) and is_add(words[j + 1], 0):
                    meta = page(pj, w) + ((words[j + 1] >> 10) & 4095)
                if is_adrp(w, 2) and words[j + 1] & 0xffc003ff == 0xf9400042:
                    superclass = qword(page(pj, w) + ((words[j + 1] >> 10) & 4095) * 8)
                if w & 0xffe0001f == 0x52800003:
                    registered = (w >> 5) & 0xffff
                if j > i + 1 and is_bl(w):
                    call = branch(pj, w)
                    break
            require(call is not None and calls(call, '__ZN11OSMetaClassC2EPKcPKS_j'), cls + ' metaclass constructor')
            require(superclass is not None, cls + ' superclass load')
            require(registered is not None, cls + ' size load')
            found.append((meta, superclass, registered))
        require(len({f[1:] for f in found}) == 1, cls + ' consistent metaclass registrations')
        meta, superclass, registered = found[0]
        require(superclass == names[f'__ZN{len(base_name)}{base_name}10gMetaClassE'], cls + ' derives from ' + base_name)
        require(registered == size, cls + ' instance size')
        # The dispatch table: two zero words, then the methods; getMetaClass (slot 7) answers the metaclass. IOGPUFamily
        # constructs a second object under the same name, whose table is not IOService-shaped; the class is the one
        # registration whose table holds exactly the recorded slot count.
        blob = read(const['va'], const['size'])

        def tables_for(candidate):
            out = []
            for off in range(16, len(blob) - 64, 8):
                if blob[off - 16:off] != bytes(16):
                    continue
                getter = struct.unpack_from('<Q', blob, off + 56)[0]
                if not text['va'] <= getter < text['va'] + text['size']:
                    continue
                a, add, ret = struct.unpack('<3I', read(getter, 12))
                if is_adrp(a, 0) and is_add(add, 0) and ret == 0xd65f03c0 and \
                        page(getter, a) + ((add >> 10) & 4095) == candidate:
                    out.append(const['va'] + off)
            return out

        def shaped(table):
            methods = struct.unpack(f'<{slots}Q', read(table, slots * 8))
            after = qword(table + slots * 8)
            return all(methods) and not (text['va'] <= after < text['va'] + text['size'] or after in names.values()) and \
                [i for i in range(base_slots) if methods[i] != base[i]] == overrides

        candidates = [(f[0], t) for f in found if f[0] for t in tables_for(f[0]) if shaped(t)]
        require(len(candidates) == 1, cls + ' unique IOService-shaped registration')
        meta, table = candidates[0]
        tables = [table]
        vptr = tables[0]
        methods = struct.unpack(f'<{slots}Q', read(vptr, slots * 8))
        after = qword(vptr + slots * 8)
        require(all(methods) and not (text['va'] <= after < text['va'] + text['size'] or after in names.values()), cls + ' slot count')
        require([i for i, m in enumerate(methods) if m == names['___cxa_pure_virtual']] == pure, cls + ' pure slots')
        require([i for i in range(base_slots) if methods[i] != base[i]] == overrides, cls + ' ' + base_name + ' overrides')
        report['classes'][cls] = {'base': base_name, 'size': size, 'slots': slots, 'pure': pure, 'overrides': overrides, 'bound': bound}
        if not bound:
            require(slots == base_slots, cls + ' adds no slots of its own')
            continue
        for i in range(IOSERVICE_SLOTS, slots):
            require(methods[i] == names['___cxa_pure_virtual'] or text['va'] <= methods[i] < text['va'] + text['size'], cls + ' own slot in family')
        # Protected constructor: stp, mov, bl IOService(const OSMetaClass *), adrp + one or more adds x8 = vptr,
        # str x8, [x0], ldp, ret. iOS 18 emits the vptr as __ZTV+16 with a second add immediate.
        constructors = []
        for i in range(len(words) - 7):
            pc = text['va'] + 4 * i
            if (words[i], words[i + 1]) != (0xa9bf7bfd, 0x910003fd) or not is_bl(words[i + 2]) or not is_adrp(words[i + 3], 8):
                continue
            address, j, adds = page(pc + 12, words[i + 3]), i + 4, 0
            while j < len(words) and adds < 4 and is_add(words[j], 8):
                address += (words[j] >> 10) & 4095
                j += 1
                adds += 1
            if not adds or address != vptr or words[j:j + 3] != (0xf9000008, 0xa8c17bfd, 0xd65f03c0):
                continue
            require(calls(branch(pc + 8, words[i + 2]), '__ZN9IOServiceC2EPK11OSMetaClass'), cls + ' constructor calls IOService')
            constructors.append(pc)
        # A class whose complete-object constructor the compiler did not alias emits C1 and C2 as two identical copies.
        shapes = {(branch(c + 8, word(c + 8)), read(c + 12, 20)) for c in constructors}
        require(len(constructors) in (1, 2) and len(shapes) == 1, cls + ' protected constructor')
        destructor = methods[0] - 4
        d = word(destructor)
        require(is_b(d) and calls(branch(destructor, d), '__ZN9IOServiceD2Ev'), cls + ' base destructor is IOService')
        bindings[f'__ZN{len(cls)}{cls}C2EPK11OSMetaClass'] = constructors[0] + slide
        bindings[f'__ZN{len(cls)}{cls}D2Ev'] = destructor + slide
        bindings[f'__ZN{len(cls)}{cls}10gMetaClassE'] = meta + slide
        bindings[f'__ZTV{len(cls)}{cls}'] = vptr - 16 + slide
        for i in range(IOSERVICE_SLOTS, slots):
            if i not in pure:
                bindings[mangled(cls, f'original{i}')] = methods[i] + slide
    return build_name, report, bindings


def file_names(build_name):
    suffix = BUILDS[build_name]['suffix']
    return ('OriginalAcceleratorABI.h',
            f'gpu-original{suffix}-bindings.S',
            f'gpu-original{suffix}.json')


def header(report):
    lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent',
             '// Generated by scripts/record-gta4l-gpu-bindings.py from the pinned kernelcache: the original IOGPUFamily',
             '// accelerator base the gta4l GPU derives from, as opaque storage and slots. Its constructor, destructor, metaclass and own',
             '// slots are bound to the original code of the selected profile; a subclass must replace every',
             '// IOService slot the original overrides, so no original method runs on an object the original family did not initialize.',
             '#pragma once', '#include <IOKit/IOService.h>', '']
    for cls, c in report['classes'].items():
        if not c['bound']:
            owned = [i for i in c['overrides'] if i not in (0, 1, 7)]
            lines += [f'// {cls} is allocated by name; these {c["base"]} slots of its table are replaced at run time.',
                      f'enum {{ k{cls}Slots = {c["slots"]} }};',
                      f'static const unsigned short k{cls}Replaced[] = {{{", ".join(map(str, owned))}}};', '']
            continue
        lines += [f'class {cls} : public IOService {{', f' OSDeclareAbstractStructors({cls})',
                  f' unsigned char originalPrivate[{c["size"]:#x} - sizeof(IOService)];', 'public:']
        for i in range(IOSERVICE_SLOTS, c['slots']):
            if i in c['pure']:
                lines.append(f' virtual void original{i}() = 0;')
            else:
                lines.append(f' virtual __attribute__((deprecated("Unqualified prototype: never call from source"))) void original{i}();')
        lines += ['};', f'static_assert(sizeof({cls}) == {c["size"]:#x}, "Original {cls} instance extent");',
                  f'enum {{ k{cls}OriginalOverrides = {len(c["overrides"])} }};', '']
        if cls == 'IOAcceleratorES':
            # Adreno740's AGXAccelerator names its base through this macro (IOAccelerator on macOS).
            lines += ['#define NATIVE_ACCELERATOR_BASE IOAcceleratorES', '']
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('kernelcache', type=Path)
    parser.add_argument('--slide', type=lambda v: int(v, 0), default=-0x1000000)
    parser.add_argument('--output', type=Path, default=OUTPUT)
    args = parser.parse_args()
    build_name, report, bindings = record(args.kernelcache, args.slide)
    header_name, binding_name, json_name = file_names(build_name)
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / header_name).write_text(header(report))
    (args.output / binding_name).write_text(
        f'// IOGPUFamily in the original {build_name} kernelcache at the OS profile slide: scripts/record-gta4l-gpu-bindings.py\n' +
        ''.join(f'.globl {n}\n.set {n}, {a & 0xffffffffffffffff:#x}\n' for n, a in sorted(bindings.items())))
    (args.output / json_name).write_text(json.dumps(report, indent=2) + '\n')
    print('recorded', len(bindings), 'original IOGPUFamily bindings for', build_name, ', '.join(report['classes']))


if __name__ == '__main__':
    main()
