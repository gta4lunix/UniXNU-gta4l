#!/usr/bin/env python3
"""Static checks for the gta4l read-only handoff audit.

The test is independent of the tablet. It proves that the probe is boot-arg
gated before any mapping, that the only MMIO store is the documented SPMI
observer command word, and that the allowlisted PMIC/DSI addresses are the
ones in docs/buttons-audit.md and docs/brightness-audit.md.
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

EXPECTED = {
    'SPMI_CORE_BASE': 0x01c40000,
    'SPMI_CORE_SIZE': 0x3000,
    'SPMI_OBS_BASE': 0x03e00000,
    'SPMI_OBS_SIZE': 0x100000,
    'MDSS_BASE': 0x05e00000,
    'DSI0_BASE': 0x05e94000,
    'DSI_PHY_BASE': 0x05e94400,
    'DISP_CC_BASE': 0x05f00000,
    'PM6125_PON_STATUS': 0x0810,
    'PM6125_GPIO5_STATUS': 0xc410,
}


def source_and_header():
    for base in (ROOT / 'kits/gta4l', ROOT / 'package'):
        source = base / 'Gta4lHandoffAudit.c'
        header = base / 'Gta4lHandoffAudit.h'
        if source.is_file() and header.is_file():
            return source, header
    raise AssertionError('handoff audit source/header not found')


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def macro(header_text, name):
    match = re.search(rf'^#define\s+GTA4L_{name}\s+'
                      rf'(0x[0-9A-Fa-f]+|\d+)u?\s*$', header_text, re.M)
    assert match, f'missing macro {name}'
    return int(match.group(1), 0)


def validate(header_text, source_text):
    for name, value in EXPECTED.items():
        assert macro(header_text, name) == value, name
    arg = re.search(r'^#define\s+GTA4L_HANDOFF_AUDIT_ARG\s+"([^"]+)"',
                    header_text, re.M)
    assert arg and arg.group(1) == 'gta4l-handoff-audit'

    code = strip_comments(source_text)
    stores = re.findall(r'gta4l_write32\s*\(([^;]+)\)\s*;', code)
    assert len(stores) == 1, f'expected one MMIO store, found {len(stores)}'
    store = stores[0]
    assert 'GTA4L_SPMI_OBS_CMD' in store, store
    assert 'channel' in store, store

    run = code[code.index('gta4l_handoff_audit_run(void)\n{'):]
    assert run.index('PE_parse_boot_argn') < run.index('gta4l_spmi_open()')
    start = code[code.index('gta4l_buttons_start('):]
    assert start.index('PE_parse_boot_argn') < start.index('gta4l_buttons_launched')

    # Reject raw MMIO stores and arbitrary write helpers; the one
    # gta4l_write32 call above is the only permitted store.
    assert not re.search(r'\*\(volatile[^)]*\)\s*=', code), 'raw MMIO store'
    assert not re.search(r'\bwrite[lq]\s*\(', code), 'arbitrary MMIO write'
    assert 'pmic_arb' not in code.lower(), 'arbiter state machine copied in'

    assert 'GTA4L-HANDOFF OK' in source_text
    assert 'panic(' in code
    for line in source_text.splitlines():
        if 'kprintf' in line:
            assert 'GTA4L-BTN' in line, line


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    source, header = source_and_header()
    header_text = header.read_text()
    source_text = source.read_text()
    validate(header_text, source_text)

    if args.self_test:
        bad = source_text.replace(
            'gta4l_write32(channel, GTA4L_SPMI_OBS_CMD, command);',
            'gta4l_write32(channel, GTA4L_SPMI_OBS_STATUS, 0);')
        assert bad != source_text
        try:
            validate(header_text, bad)
        except AssertionError:
            pass
        else:
            raise AssertionError('self-test did not reject a status write')
        print('PASS: single observer-command store self-test')
    else:
        print('PASS: gate order, allowlisted addresses and single store')


if __name__ == '__main__':
    try:
        main()
    except AssertionError as error:
        print(f'FAIL: {error}', file=sys.stderr)
        raise SystemExit(1)
