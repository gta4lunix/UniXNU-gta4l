#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode one gta4l eMMC log window into text and a JSON summary.

The window is the last 4096 4 KiB blocks of userdata, pulled by
``scripts/pull-gta4l-log.sh``. Two header slots alternate by generation;
data blocks after them carry the generation, a sequence number, the msgbuf
offset of their first byte and a CRC32 over the payload. The decoder picks
the newest valid header, keeps the blocks of that generation, reports holes
and torn blocks, and writes the readable text in sequence order.

It reads only the file named on the command line.
"""
import argparse
import json
import struct
import sys
import zlib
from pathlib import Path

BLOCK_BYTES = 4096
WINDOW_BLOCKS = 4096
HEADER_BLOCKS = 2
DATA_BLOCKS = WINDOW_BLOCKS - HEADER_BLOCKS
HEADER_MAGIC = 0x484C3447  # "G4LH" on media
BLOCK_MAGIC = 0x424C3447  # "G4LB" on media
VERSION = 1
HEADER_BYTES = 64
HEADER_CRC_BYTES = 60
HEADER_CRC_OFF = 60
BLOCK_HEADER_BYTES = 32
PAYLOAD_BYTES = BLOCK_BYTES - BLOCK_HEADER_BYTES
FLAG_TRUNCATED = 1
FLAG_START = 2


def u16(block, offset):
    return struct.unpack_from('<H', block, offset)[0]


def u32(block, offset):
    return struct.unpack_from('<I', block, offset)[0]


def u64(block, offset):
    return struct.unpack_from('<Q', block, offset)[0]


def header(block, index):
    """Return a header dict for one 4 KiB slot, or None if it is not valid."""
    if u32(block, 0) != HEADER_MAGIC:
        return None
    if u16(block, 4) != VERSION or u16(block, 6) != HEADER_BYTES:
        return None
    generation = u32(block, 8)
    if generation == 0:
        return None
    if u32(block, 24) != WINDOW_BLOCKS or u32(block, 28) != DATA_BLOCKS:
        return None
    if u32(block, 36) != BLOCK_BYTES or u32(block, 40) != PAYLOAD_BYTES:
        return None
    if u32(block, HEADER_CRC_OFF) != zlib.crc32(block[:HEADER_CRC_BYTES]):
        return None
    first_lba = u64(block, 16)
    if first_lba % 8:
        return None
    return {
        'slot': index,
        'generation': generation,
        'seq': u32(block, 32),
        'first_lba': first_lba,
        'window_blocks': WINDOW_BLOCKS,
        'data_blocks': DATA_BLOCKS,
    }


def newest(image):
    slots = []
    for index in range(HEADER_BLOCKS):
        block = image[index * BLOCK_BYTES:(index + 1) * BLOCK_BYTES]
        decoded = header(block, index)
        if decoded is not None:
            slots.append(decoded)
    if not slots:
        return None
    return max(slots, key=lambda item: item['generation'])


def data_block(block):
    if u32(block, 0) != BLOCK_MAGIC:
        return None
    if u16(block, 4) != VERSION or u16(block, 6) != BLOCK_HEADER_BYTES:
        return None
    generation = u32(block, 8)
    if generation == 0:
        return None
    length = u16(block, 20)
    if length > PAYLOAD_BYTES:
        return None
    payload = block[BLOCK_HEADER_BYTES:BLOCK_HEADER_BYTES + length]
    if u32(block, 24) != zlib.crc32(payload):
        return None
    return {
        'generation': generation,
        'seq': u32(block, 12),
        'msgbuf_offset': u32(block, 16),
        'bytes': length,
        'flags': u16(block, 22),
        'payload': payload,
    }


def decode(data):
    if len(data) != WINDOW_BLOCKS * BLOCK_BYTES:
        raise SystemExit(f'window is {len(data)} bytes, want '
                         f'{WINDOW_BLOCKS * BLOCK_BYTES}')
    head = newest(data)
    if head is None:
        raise SystemExit('no valid log-window header')
    blocks = []
    torn = 0
    for index in range(HEADER_BLOCKS, WINDOW_BLOCKS):
        raw = data[index * BLOCK_BYTES:(index + 1) * BLOCK_BYTES]
        if raw[:4] != b'G4LB':
            continue
        block = data_block(raw)
        if block is None:
            # A rejected block from an older boot is stale, not torn for
            # this generation. The generation field sits in the first
            # sector, so it survives a partial write often enough to tell.
            if u32(raw, 8) == head['generation']:
                torn += 1
            continue
        if block['generation'] == head['generation']:
            blocks.append(block)
    blocks.sort(key=lambda item: item['seq'])
    sequences = [item['seq'] for item in blocks]
    missing = []
    if sequences:
        present = set(sequences)
        for seq in range(sequences[0], sequences[-1] + 1):
            if seq not in present:
                missing.append(seq)
    text = b''.join(item['payload'] for item in blocks)
    text = text.lstrip(b'\x00')
    summary = {
        'generation': head['generation'],
        'header_slot': head['slot'],
        'header_seq': head['seq'],
        'first_lba': head['first_lba'],
        'blocks': len(blocks),
        'bytes': len(text),
        'first_seq': sequences[0] if sequences else None,
        'last_seq': sequences[-1] if sequences else None,
        'missing': missing[:32],
        'missing_count': len(missing),
        'torn_blocks': torn,
        'truncated_blocks': sum(1 for item in blocks
                                if item['flags'] & FLAG_TRUNCATED),
        'start_marker': any(item['flags'] & FLAG_START for item in blocks),
    }
    return summary, text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('window', type=Path, help='16 MiB log.bin')
    parser.add_argument('--text', type=Path, help='write the decoded text')
    parser.add_argument('--json', type=Path, help='write the summary')
    args = parser.parse_args()

    data = args.window.read_bytes()
    summary, text = decode(data)
    text_path = args.text or args.window.with_suffix('.log')
    json_path = args.json or args.window.with_suffix('.json')
    text_path.write_bytes(text)
    json_path.write_text(json.dumps(summary, indent=2) + '\n')
    print(f"generation {summary['generation']} slot "
          f"{summary['header_slot']}: {summary['blocks']} blocks, "
          f"{summary['bytes']} bytes, {summary['missing_count']} missing, "
          f"{summary['torn_blocks']} torn")
    print(f'text {text_path}')
    print(f'json {json_path}')


if __name__ == '__main__':
    main()
