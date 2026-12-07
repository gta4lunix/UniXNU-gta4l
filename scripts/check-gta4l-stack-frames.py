#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the compiled S5z13 verified-read path for per-read memory wiring.

Read-only: disassembles an XNU kernel.macho and reports the stack frames on the
verified-read chain. Fails if verifiedWindowRead or its callees still call
IOMemoryDescriptor::withAddress / prepare / wireVirtual, or if the compiled
verifiedWindowRead frame is no smaller than the S5z12 frame (416 bytes). It also
bounds the persistent-Data mount chain (attachStore, store open, GPT check and
the block transport) so page-sized stack buffers cannot return.

No device operation.
"""
import argparse
import bisect
import re
import subprocess
from pathlib import Path

MAX_FRAME = 415
STORE_FRAMES = {
    '__ZN14NativeRamBlock11attachStoreEv': 1024,
    '__ZN14Gta4lEmmcBlock9storeOpenEyPyPPKc': 3072,
    '__ZN14Gta4lEmmcBlock14storeVerifyGptEv': 1536,
    '__ZN14Gta4lEmmcBlock16discoverUserdataEv': 1536,
    '_native_ufs_store_open': 3072,
    '_gta4l_emmc_read_block': 2048,
    '_gta4l_emmc_read_ext_csd': 2048,
    '_gta4l_emmc_write_sector': 2048,
}
STORE_CHAIN_BYTES = 8192
WIRING_SYMBOLS = ('withAddress', 'wireVirtual', 'prepare', 'vm_map_create_upl',
                  'vm_object_iopl_request', 'kalloc_type', 'zalloc_item')


def symbols(kernel):
    output = subprocess.check_output(['/usr/bin/llvm-nm', '-n', str(kernel)],
                                     text=True, errors='replace')
    rows = []
    for line in output.splitlines():
        parts = line.split()
        if len(parts) >= 3 and len(parts[0]) == 16 and parts[1] in ('T', 't', 'S', 's'):
            try:
                rows.append((int(parts[0], 16), parts[2]))
            except ValueError:
                pass
    rows.sort()
    return rows


def frame_size(kernel, address):
    output = subprocess.check_output([
        '/usr/bin/llvm-objdump', '-d',
        f'--start-address=0x{address:x}', f'--stop-address=0x{address + 0x40:x}',
        str(kernel)], text=True, errors='replace')
    subs = re.findall(
        r'sub\s+sp,\s*sp,\s*#(0x[0-9a-f]+|\d+)(?:,\s*lsl\s*#(\d+))?', output)
    stps = re.findall(r'stp\s+[^,]+,\s*[^,]+,\s*\[sp,\s*#-(0x[0-9a-f]+|\d+)\]!', output)
    total = 0
    for value, shift in subs[:2]:
        total += int(value, 0) << (int(shift) if shift else 0)
    return total + sum(int(x, 0) for x in stps[:2])


def function_range(rows, address):
    addrs = [a for a, _ in rows]
    index = bisect.bisect_right(addrs, address) - 1
    if index < 0:
        return None, None
    start = rows[index][0]
    end = rows[index + 1][0] if index + 1 < len(rows) else start + 0x1000
    return rows[index][1], (start, end)


def callees(kernel, start, end):
    if end - start > 0x8000:
        end = start + 0x8000
    output = subprocess.check_output([
        '/usr/bin/llvm-objdump', '-d',
        f'--start-address=0x{start:x}', f'--stop-address=0x{end:x}',
        str(kernel)], text=True, errors='replace')
    targets = []
    for line in output.splitlines():
        match = re.search(r'\bbl\.?\s+(?:#)?0x([0-9a-f]+)', line)
        if match:
            targets.append(int(match.group(1), 16))
        else:
            match = re.search(r'\bbl\.?\s+#?(-?\d+)', line)
            if match:
                # llvm-objdump prints a plain decimal offset for a local branch
                address = re.match(r'\s*([0-9a-f]+):', line)
                if address:
                    targets.append(int(address.group(1), 16) + int(match.group(1), 4))
    return targets


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    rows = symbols(args.kernel)
    by_name = {name: address for address, name in rows}

    names = [
        '__ZN14Gta4lEmmcBlock18verifiedWindowReadEP18IOMemoryDescriptoryyPiPy',
        '__ZN14Gta4lEmmcBlock13ownerReadIntoEPhjyjPiPy',
        '_gta4l_emmc_block_read',
        '__ZN14Gta4lEmmcBlock17readMultiCallbackEPvyjS0_P29gta4l_emmc_block_multi_result',
        '__ZN14Gta4lEmmcBlock13dmaReadLockedEjjj',
        '__ZN14Gta4lEmmcBlock13dmaCacheStoreEj',
        '__ZN14Gta4lEmmcBlock13dmaCacheFlushEj',
        '__ZN18IOMemoryDescriptor16performOperationEjyy',
        '_dcache_incoherent_io_store64',
        '_dcache_incoherent_io_flush64',
        '_vr_verify_block',
        '__ZN14Gta4lEmmcBlock15copyOutCallbackEPvjPKvj',
    ]
    report = {'frames': {}, 'blame': [], 'pass': True}
    for name in names:
        if name not in by_name:
            report['blame'].append('missing symbol: ' + name)
            report['pass'] = False
            continue
        size = frame_size(args.kernel, by_name[name])
        report['frames'][name] = size

    verified = names[0]
    if verified in by_name:
        size = report['frames'][verified]
        print(f'verifiedWindowRead frame: {size} B (S5z12 was 416)')
        if size > MAX_FRAME:
            report['blame'].append(f'verifiedWindowRead frame {size} > {MAX_FRAME}')
            report['pass'] = False
        _, bounds = function_range(rows, by_name[verified])
        start, end = bounds
        for target in callees(args.kernel, start, end):
            callee_name, _ = function_range(rows, target)
            if callee_name and any(word in callee_name for word in WIRING_SYMBOLS):
                report['blame'].append(f'verified read calls {callee_name}')
                report['pass'] = False

    for name, size in report['frames'].items():
        print(f'  {size:5d} B  {name}')
    peak = sum(report['frames'].values())
    report['chain_bytes'] = peak
    print(f'chain sum (informational, not simultaneous): {peak} B')

    # The persistent Data mount runs attachStore -> native_ufs_store_open ->
    # storeOpen -> storeVerifyGpt -> discoverUserdata -> the block transport
    # on one 16 KiB kernel stack. A page-sized local here overflows it before
    # any store write.
    store = {}
    for name, limit in STORE_FRAMES.items():
        if name not in by_name:
            report['blame'].append('missing symbol: ' + name)
            report['pass'] = False
            continue
        size = frame_size(args.kernel, by_name[name])
        store[name] = size
        print(f'  {size:5d} B  {name} (limit {limit})')
        if size > limit:
            report['blame'].append(f'{name} frame {size} > {limit}')
            report['pass'] = False
    report['store_frames'] = store
    total = sum(store.values())
    report['store_chain_bytes'] = total
    print(f'store chain sum: {total} B (limit {STORE_CHAIN_BYTES})')
    if total > STORE_CHAIN_BYTES:
        report['blame'].append(f'store chain {total} > {STORE_CHAIN_BYTES}')
        report['pass'] = False

    if report['blame']:
        for line in report['blame']:
            print('FAIL ' + line)
    else:
        print('PASS verified read has no per-read memory wiring')
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(__import__('json').dumps(report, indent=2) + '\n')
    return 0 if report['pass'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
