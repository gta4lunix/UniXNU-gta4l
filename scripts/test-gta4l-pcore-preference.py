#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the Rung 3 A73 preference wiring.

The non-Edge kernel compiles sched_perfcontrol_edge_cpu_rotation_bitmasks_set()
as a no-op stub. gta4l-pcore-preference.patch makes that stub write the pset
masks and calls it with preferred=0xF0 (cpu4..7) in load_init_program(). This
gate pins the patch, the series entry, the prepared tree body and the call.
No kernel, image or device is touched.
"""
import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TREE = (ROOT.parent / 'UniXNU/out/gta4l/ipados-17.7.11-21H461'
        '/gta4l/tree/.cache/xnu-work')
PATCH = ROOT / 'patches/xnu/gta4l-pcore-preference.patch'
SERIES = ROOT / 'patches/xnu/series'
CALL = 'sched_perfcontrol_edge_cpu_rotation_bitmasks_set(0, 0xF0, 0);'
STUB = 'pset->perfcontrol_cpu_preferred_bitmask = preferred_bitmask;'

NEEDLES = [
    ('series-entry', 'series', 'gta4l-pcore-preference.patch'),
    ('patch-stub', 'patch', STUB),
    ('patch-migration', 'patch', 'pset->perfcontrol_cpu_migration_bitmask = migration_bitmask;'),
    ('patch-call', 'patch', CALL),
    ('tree-stub', 'thread', STUB),
    ('tree-call', 'exec', CALL),
]


def load(device, tree):
    return {
        'series': (device / 'patches/xnu/series').read_text(),
        'patch': PATCH.read_text(),
        'exec': (tree / 'bsd/kern/kern_exec.c').read_text(),
        'thread': (tree / 'osfmk/kern/thread_group.c').read_text(),
    }


def structural(texts):
    bad = []
    if texts['exec'].count(CALL) != 1:
        bad.append('call-count')
    # The Edge body and the patched non-Edge stub both carry the write;
    # an unpatched tree has only the Edge body.
    if texts['thread'].count(STUB) != 2:
        bad.append('stub-count')
    if '0x0F, 0' in texts['patch']:
        bad.append('inverted-mask')
    at = texts['exec'].find(CALL)
    cpu = texts['exec'].find('gta4l_cpufreq_init();')
    alloc = texts['exec'].find('mach_vm_allocate_kernel(map, &scratch_addr')
    if at < 0 or cpu < 0 or alloc < 0 or not (cpu < at < alloc):
        bad.append('call-placement')
    return bad


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', type=Path, default=ROOT)
    parser.add_argument('--tree', type=Path, default=TREE)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    for path in (args.device / 'patches/xnu/series', PATCH,
                 args.tree / 'bsd/kern/kern_exec.c',
                 args.tree / 'osfmk/kern/thread_group.c'):
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    texts = load(args.device, args.tree)
    bad = [name for name, key, needle in NEEDLES
           if needle not in texts[key]] + structural(texts)
    if bad:
        raise SystemExit('pcore preference wiring missing: ' + ', '.join(bad))

    rejected = []
    for name, key, needle in NEEDLES:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(needle, '')
        if name not in [item[0] for item in NEEDLES
                        if item[2] not in mutated[item[1]]]:
            raise SystemExit(f'{name}: removal was not detected')
        rejected.append(name)

    controls = [
        ('inverted', 'patch', '0xF0, 0);', '0x0F, 0);'),
        ('no-call', 'exec', CALL, ''),
        ('no-stub', 'thread', STUB, ''),
    ]
    for name, key, old, new in controls:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(old, new, 1)
        if not structural(mutated):
            raise SystemExit(f'{name}: control was not detected')
    print('PASS pcore preference wiring: series entry, non-Edge stub body, '
          'preferred=0xF0, one call between the frequency write and the '
          'scratch allocation; controls rejected: '
          f'{len(rejected)} needles + 3 structural')


if __name__ == '__main__':
    main()
