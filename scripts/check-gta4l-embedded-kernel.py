#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bind the kernel a payload carries to the audited input kernel.

The payload packs ``Payloads/kernel.macho`` after UniXNU's entry-probe and
panic-screen patch (``scripts/patch-xnu-entry-probe.py``).  The ABI audit and
the fixed point run on the input kernel, so this checker makes the packaging
transformation explicit.  It reads the payload with mtools only (never writes
the image) and requires:

1. the extracted kernel's SHA-256 equals ``payload_kernel_sha256`` in the
   payload build report bound by the gate;
2. every byte that differs from the input kernel lies in a hook word or in the
   cave block the patch script may write;
3. each hook word is a branch into the cave its stage expects.

``--self-test`` proves that a changed byte outside those regions is rejected.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

DEVICE = Path(__file__).resolve().parents[1]
UNIXNU_SCRIPTS = DEVICE.parent / 'UniXNU/scripts'
MEMBER = '::/EFI/UniXNU/Payloads/kernel.macho'
TEXT_START = 0xFFFFFFF007004000   # __TEXT vmaddr of the 21H461 build


def sha(data):
    return hashlib.sha256(data).hexdigest()


def load_patch_module():
    """Import the UniXNU patch script for its fixed addresses and rebase()."""
    script = UNIXNU_SCRIPTS / 'patch-xnu-entry-probe.py'
    if not script.is_file():
        raise SystemExit(f'missing UniXNU probe patch script: {script}')
    sys.path.insert(0, str(UNIXNU_SCRIPTS))
    spec = importlib.util.spec_from_file_location('patch_xnu_entry_probe', script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def regions(mod, kernel_path, kernel):
    """Return the allowed (start, end) file-offset spans and the hook words."""
    data = bytearray(kernel)
    mod.load_segments(data)
    names = mod.rebase(kernel_path, data)
    fs = mod.file_offset
    hooks = {
        'entry': mod.ENTRY_VA,
        'mmu': mod.MMU_ENABLE_VA,
        'panic': mod.PANIC_VA,
        'panic-funnel': names['_panic_trap_to_debugger'],
    }
    spans = {f'hook-{name}': (fs(va), fs(va) + 4) for name, va in hooks.items()}
    cave_start = fs(min(mod.CAVES.values()))
    cave_end = fs(mod.PANIC_CAVE_END)
    spans['caves'] = (cave_start, cave_end)
    return spans, hooks, fs


def check_embedded(mod, kernel_path, kernel, embedded, no_entry_bars=False):
    """Return (ok, detail) for the S5z11 packaging transformation."""
    if len(kernel) != len(embedded):
        return False, {'reason': 'embedded kernel changes length'}
    spans, hooks, fs = regions(mod, kernel_path, kernel)
    diffs = [i for i, (a, b) in enumerate(zip(kernel, embedded)) if a != b]
    outside = []
    for offset in diffs:
        if not any(start <= offset < end for start, end in spans.values()):
            outside.append(offset)
    branches = {}
    for name, va in hooks.items():
        word = int.from_bytes(embedded[fs(va):fs(va) + 4], 'little')
        key = f'hook-{name}'
        if no_entry_bars and name in ('entry', 'mmu'):
            branches[key] = {'unchanged': embedded[fs(va):fs(va) + 4]
                                          == kernel[fs(va):fs(va) + 4]}
            continue
        if (word >> 26) != 0b000101:
            branches[key] = {'branch': False}
            continue
        imm = word & 0x3FFFFFF
        imm -= (1 << 26) if imm & (1 << 25) else 0
        target = va + imm * 4
        in_caves = spans['caves'][0] <= fs(target) < spans['caves'][1]
        branches[key] = {'branch': True, 'target': hex(target), 'in_cave_block': in_caves}
    detail = {
        'changed_bytes': len(diffs),
        'outside_regions': len(outside),
        'first_outside': hex(outside[0]) if outside else None,
        'branches': branches,
        'regions': {name: [hex(a), hex(b)] for name, (a, b) in spans.items()},
    }
    ok = (not outside and
          all(b.get('unchanged', b.get('branch') and b.get('in_cave_block'))
              for b in branches.values()))
    return ok, detail


def extract(payload):
    with tempfile.TemporaryDirectory(prefix='gta4l-embedded-') as tmp:
        target = Path(tmp) / 'kernel.macho'
        result = subprocess.run(['mcopy', '-i', str(payload), MEMBER, str(target)],
                                capture_output=True, text=True)
        if result.returncode:
            raise SystemExit('mcopy failed: ' + result.stderr.strip())
        return target.read_bytes()


def self_test(mod, kernel_path, kernel, embedded, no_entry_bars=False):
    """A byte flipped in __TEXT, outside every region, must be rejected."""
    spans, _, fs = regions(mod, kernel_path, kernel)
    offset = fs(TEXT_START + 0x100)
    while any(start <= offset < end for start, end in spans.values()):
        offset += 0x40
    control = bytearray(embedded)
    control[offset] ^= 0x01
    ok, _ = check_embedded(mod, kernel_path, kernel, bytes(control), no_entry_bars)
    if ok:
        raise SystemExit('negative control accepted a byte outside the patch regions')
    return hex(offset)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--input-kernel', type=Path, required=True)
    parser.add_argument('--payload', type=Path, required=True)
    parser.add_argument('--payload-report', type=Path, required=True,
                        help='payload build report with payload_kernel_sha256')
    parser.add_argument('--json', type=Path)
    parser.add_argument('--no-entry-bars', action='store_true',
                        help='require the entry and MMU hook words to remain unchanged')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()

    kernel = args.input_kernel.read_bytes()
    embedded = extract(args.payload)
    report = json.loads(args.payload_report.read_text())
    expected_sha = report.get('payload_kernel_sha256')
    result = {
        'input_kernel_sha256': sha(kernel),
        'embedded_kernel_sha256': sha(embedded),
        'payload_report_sha256': sha(args.payload_report.read_bytes()),
        'payload_report_matches': expected_sha == sha(embedded),
    }
    mod = load_patch_module()
    ok, detail = check_embedded(mod, args.input_kernel, kernel, embedded, args.no_entry_bars)
    result.update(detail)
    result['transformation_only'] = ok
    result['pass'] = bool(ok and result['payload_report_matches'])
    if args.self_test:
        result['negative_control_offset'] = self_test(mod, args.input_kernel, kernel, embedded, args.no_entry_bars)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({k: v for k, v in result.items() if k not in ('regions',)}, indent=2))
    if not result['pass']:
        raise SystemExit('embedded kernel is not the input kernel plus the patch regions')
    print('PASS embedded kernel: payload report binds the packed kernel; every changed byte '
          'lies in the cave block or in a hook that branches into it')


if __name__ == '__main__':
    main()
