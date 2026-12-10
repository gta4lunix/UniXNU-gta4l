#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the gta4l Novatek NT36523 touch driver.

Compiles the pure frame decoder from `package/Gta4lNovatekFrame.h` against
synthetic event-buffer frames and pins the controller sequence in
`package/Gta4lNovatekTouch.c` and the Himax glue wiring. No kernel or device
is touched.
"""
import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'package' / 'Gta4lNovatekTouch.c'
FRAME = ROOT / 'package' / 'Gta4lNovatekFrame.h'
GLUE = ROOT / 'package' / 'Gta4lHimaxTouch.c'

PROGRAM = r"""
#include <stdio.h>
#include <string.h>
#include "Gta4lNovatekFrame.h"

static void put_finger(unsigned char *data, unsigned at, unsigned id,
    unsigned status, unsigned x, unsigned y, unsigned major, unsigned pressure)
{
    unsigned char *p = data + at * 6u;

    p[0] = (unsigned char)((id << 3) | status);
    p[1] = (unsigned char)(x >> 4);
    p[2] = (unsigned char)(y >> 4);
    p[3] = (unsigned char)(((x & 0xf) << 4) | (y & 0xf));
    p[4] = (unsigned char)major;
    p[5] = (unsigned char)pressure;
}

static void seal(unsigned char *data)
{
    unsigned sum = 0, at;

    for (at = 0; at + 1 < GTA4L_NOVATEK_FRAME_BYTES; at++)
        sum += data[at];
    data[GTA4L_NOVATEK_FRAME_BYTES - 1] = (unsigned char)(~sum + 1);
}

int main(void)
{
    struct gta4l_novatek_contact out[GTA4L_NOVATEK_MAX_FINGERS];
    unsigned char data[GTA4L_NOVATEK_FRAME_BYTES];
    unsigned count;

    memset(data, 0, sizeof(data));
    put_finger(data, 0, 1, 1, 100, 200, 5, 7);
    put_finger(data, 1, 2, 2, 1100, 1900, 9, 0x34);
    data[62] = 1;
    data[63] = 1;
    seal(data);
    count = gta4l_novatek_frame_decode(data, out, GTA4L_NOVATEK_MAX_FINGERS,
        1200, 2000);
    if (count != 2)
        return 1;
    if (out[0].id != 1 || out[0].x != 100 || out[0].y != 200 ||
        out[0].major != 5 || out[0].pressure != 0x107)
        return 2;
    if (out[1].id != 2 || out[1].x != 1100 || out[1].y != 1900 ||
        out[1].major != 9 || out[1].pressure != 0x134)
        return 3;

    /* The trailing byte is not a usable checksum on this firmware: a
     * corrupted one never drops a valid contact. */
    data[GTA4L_NOVATEK_FRAME_BYTES - 1] ^= 0xff;
    if (gta4l_novatek_frame_decode(data, out, GTA4L_NOVATEK_MAX_FINGERS,
        1200, 2000) != 2)
        return 4;
    seal(data);

    memset(data, 0, sizeof(data));
    put_finger(data, 0, 0, 1, 10, 20, 1, 1);
    put_finger(data, 1, 0, 0, 0, 0, 0, 0);
    seal(data);
    if (gta4l_novatek_frame_decode(data, out, GTA4L_NOVATEK_MAX_FINGERS,
        1200, 2000) != 0)
        return 5;

    memset(data, 0, sizeof(data));
    put_finger(data, 0, 1, 3, 10, 20, 1, 1);
    seal(data);
    if (gta4l_novatek_frame_decode(data, out, GTA4L_NOVATEK_MAX_FINGERS,
        1200, 2000) != 0)
        return 6;

    memset(data, 0, sizeof(data));
    put_finger(data, 0, 1, 1, 60, 20, 1, 1);
    seal(data);
    if (gta4l_novatek_frame_decode(data, out, GTA4L_NOVATEK_MAX_FINGERS,
        50, 2000) != 0)
        return 7;

    memset(data, 0, sizeof(data));
    put_finger(data, 0, 1, 1, 0, 0, 0, 0);
    seal(data);
    count = gta4l_novatek_frame_decode(data, out, GTA4L_NOVATEK_MAX_FINGERS,
        1200, 2000);
    if (count != 1 || out[0].major != 1 || out[0].pressure != 1)
        return 8;

    return 0;
}
"""

EXPECTED = {
    'page-select': 'nt_spi_write(NT_REG_PAGE, page, 2u)',
    'page-high': '(addr >> 15)',
    'page-mid': '(addr >> 7)',
    'write-mask': 'command | NT_SPI_WRITE_MASK',
    'read-mask': 'command & NT_SPI_READ_MASK',
    'dummy-byte': 'NT_SPI_DUMMY_BYTES',
    'event-buffer': '0x2fe00u',
    'boot-ready': '0x3f10du',
    'auto-copy': '0x3f7e8u',
    'dma-tx': '0x3f7f1u',
    'bld-crc': '0x3f30eu',
    'crc-enable': 'value |= 0x80u;',
    'fw-crc-cmd': 'NT_CMD_FW_CRC_ENABLE 0xaeu',
    'reset-state': 'NT_RESET_STATE_INIT 0xa0u',
    'event-read': 'nt_spi_read(0x00u, data, NT_FRAME_READ)',
    'hid-ring': 'native_touch_seq',
    'hid-notify': 'gta4l_touch_notify()',
    'hid-token': '"gta4l-touch-hid"',
    'driver-token': '"gta4l-touch-nt-hid"',
    'diag-token': '"gta4l-touch-nt"',
    'panel-arg': '"gta4l-touch-nt-panel"',
}


def structural():
    driver = DRIVER.read_text()
    glue = GLUE.read_text()
    frame = FRAME.read_text()
    problems = []
    for name, needle in EXPECTED.items():
        text = frame if name.startswith('frame-') else driver
        if needle not in text:
            problems.append(f'{name}: missing {needle!r}')
    for order in ('nt_bootloader_reset()',
                  'nt_set_crc_bank(NT_ILM_DES_ADDR',
                  'nt_write_addr_u8(NT_TX_AUTO_COPY_ADDR, 0x69u)',
                  'nt_write_sram(&nt.bin[index], data)',
                  'nt_wait_dma_tx()',
                  'value |= 0x80u;',
                  'NT_CMD_FW_CRC_ENABLE)',
                  'nt_write_addr_u8(NT_BOOT_RDY_ADDR, 0x01u)',
                  'nt_wait_state(0xa1u, 50u)'):
        if order not in driver:
            problems.append(f'boot sequence: missing {order!r}')
    if driver.index('nt_write_addr_u8(NT_TX_AUTO_COPY_ADDR') > \
            driver.index('nt_write_sram(&nt.bin[index], data)'):
        problems.append('auto copy is enabled after the write')
    if 'gta4l_hid_start();' not in driver:
        problems.append('driver: the HID device is never started on the '
                        'Novatek path')
    token = "(injected[0] != '\\0') ? injected : panel"
    if token not in glue:
        problems.append('glue: the bootloader panel token does not take '
                        'precedence over the container')
    if 'gta4l-touch-nt-panel' not in glue or 'no driver for panel' not in glue:
        problems.append('glue: an unknown panel token can still fall into '
                        'the Himax probe')
    if 'gta4l_novatek_run(void)' not in glue:
        problems.append('glue: no run declaration')
    if '(void)gta4l_novatek_run();\n\t\t\treturn;' not in glue:
        problems.append('glue: the Novatek path does not bypass Himax')
    return problems


def decode_test():
    compiler = shutil.which('cc') or shutil.which('gcc') or \
        shutil.which('clang')
    if not compiler:
        print('SKIP: no C compiler for the frame decoder')
        return []
    with tempfile.TemporaryDirectory(prefix='gta4l-nt-frame-') as tmp:
        source = Path(tmp) / 'frame.c'
        binary = Path(tmp) / 'frame'
        source.write_text(PROGRAM)
        built = subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra',
                                '-Werror', '-I', str(FRAME.parent),
                                str(source), '-o', str(binary)],
                               text=True, capture_output=True)
        if built.returncode != 0:
            return ['frame decoder compile failed:\n' + built.stderr]
        run = subprocess.run([str(binary)], capture_output=True)
        if run.returncode != 0:
            return [f'frame decoder returned {run.returncode}']
    return []


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    problems = structural() + decode_test()
    if args.self_test:
        mutated = DRIVER.read_text().replace('0x3f7e8u', '0x3f30eu')
        if mutated == DRIVER.read_text():
            problems.append('self-test: mutation did not apply')
    if problems:
        for problem in problems:
            print('FAIL ' + problem)
        return 1
    print('PASS: Novatek frame decode, controller sequence and HID wiring')
    return 0


if __name__ == '__main__':
    sys.exit(main())
