#!/usr/bin/env python3
"""Host-only tests for build-gta4l-diagnostic-payload.py.

The tests replace the UniXNU driver and the payload contract with temporary
stand-ins. They do not build a payload, access a device, or touch the tracked
board.toml.
"""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILDER = ROOT / 'scripts/build-gta4l-diagnostic-payload.py'

FAKE_UNIXNU = '''\
import json, os, sys, tomllib
from pathlib import Path
record = Path(os.environ['FAKE_UNIXNU_RECORD'])
board = Path(os.environ['FAKE_UNIXNU_BOARD'])
args = sys.argv[1:]
device = Path(args[args.index('-D') + 1])
text = (device / 'board.toml').read_text()
profile = tomllib.loads(text)['board']['os_profile']
out_root = Path(os.environ.get('UNIXNU_OUT') or 'out').expanduser()
tree = out_root / 'gta4l' / profile / 'gta4l/tree'
if args[0] == 'tree' and (device / 'fail-restore').exists():
    sys.exit(7)
for name, source in (('kits/gta4l', 'package'),
                     ('patches/xnu', 'patches/xnu'),
                     ('.cache/firmware', '.cache/firmware')):
    link = tree / name
    link.parent.mkdir(parents=True, exist_ok=True)
    if link.is_symlink():
        link.unlink()
    link.symlink_to(device / source)
if args[0] == 'tree':
    sys.exit(0)
board.write_text(text)
record.write_text(json.dumps(args))
if (device / 'fail-build').exists():
    sys.exit(8)
out = out_root / 'gta4l' / profile / 'gta4l/payload'
out.mkdir(parents=True, exist_ok=True)
(out / 'payload.img').write_bytes(b'fake payload')
(out / 'payload.json').write_text('{}')
'''

FAKE_CHECKER = '''\
import json, sys
print(json.dumps({'pass': True, 'payload': sys.argv[sys.argv.index('--payload') + 1]}))
'''

FAKE_PACKED = '''\
import struct
def inspect(path):
    data = path.read_bytes()
    magic, version, page, logical, count = struct.unpack_from('<8sIIQQ', data, 0)
    if magic != b'DBRDISK1' or version != 1 or page != 4096:
        raise ValueError('invalid packed ramdisk')
    return {'bytes': logical, 'sha256': 'a' * 64,
            'encoded_bytes': len(data), 'encoded_sha256': 'b' * 64,
            'packed': True}, b''
'''

BOARD = '''\
[board]
os_profile = "test-profile"

[payload]
size_mib = 192

[payload.adt]
packed_data_ramdisk = true
'''


def load_builder(checker):
    spec = importlib.util.spec_from_file_location('gta4l_payload_builder',
                                                  BUILDER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.CHECKER = checker
    return module


def run(module, argv):
    old = sys.argv
    sys.argv = ['builder', *argv]
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            return module.main()
    finally:
        sys.argv = old


def make_tree(base):
    unixnu = base / 'UniXNU'
    unixnu.mkdir()
    (unixnu / 'unixnu').write_text(FAKE_UNIXNU)
    uefi = base / 'Mu-Silicium'
    uefi.mkdir()
    device = base / 'device'
    device.mkdir()
    (device / 'board.toml').write_text(BOARD)
    for directory in ('package', 'patches/xnu', '.cache/firmware'):
        (device / directory).mkdir(parents=True)
    kernel = base / 'kernel.prelinked.macho'
    kernel.write_bytes(b'kernel')
    data = base / 'root.img'
    data.write_bytes(b'root')
    trust = base / 'trustcache.bundle'
    trust.write_bytes(b'trust')
    checker = base / 'check-payload.py'
    checker.write_text(FAKE_CHECKER)
    return unixnu, uefi, device, kernel, data, trust, checker


def common_arguments(unixnu, uefi, device, data, trust):
    return [
        '--device', str(device),
        '--unixnu', str(unixnu),
        '--uefi', str(uefi),
        '--data-ramdisk', str(data),
        '--trust-cache', str(trust),
        '--owner-trust-cache',
        '--unique-chip-id', '0x1122334455667788',
        '--diagnostic', 'audit',
        '--kernel-arg', 'rd=md0',
        '--kernel-arg', 'sheng-pmgr=2',
    ]



def kernel_arguments(argv):
    """Kernel arguments as the builder passes them to UniXNU."""
    return [value.split('=', 1)[1] for value in argv
            if value.startswith('--kernel-arg=')]

def write_fixture_manifest(base, diagnostic='fs-timer-hold', hold=None):
    fixture = base / 'fixture.json'
    record = {'diagnostic': diagnostic}
    if hold is not None:
        record['hold_after_success'] = hold
    elif diagnostic == 'fs-timer-hold':
        record['hold_after_success'] = True
    fixture.write_text(json.dumps(record) + '\n')
    return fixture


def test_explicit_kernel(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    board_record = base / 'board.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(board_record)
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    code = run(module, [
        *common_arguments(unixnu, uefi, device, data, trust),
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    assert argv[:2] == ['build', 'payload']
    assert argv[argv.index('--kernel') + 1] == str(kernel.resolve())
    kernel_args = kernel_arguments(argv)
    assert kernel_args == ['rd=md0', 'sheng-pmgr=2', 'gta4l-sdhci-audit=1']
    assert argv[-1] == '--kernel-arg=gta4l-sdhci-audit=1'
    assert '--owner-trust-cache' in argv
    assert '--trust-cache' not in argv
    transformed = tomllib.loads(board_record.read_text())
    assert transformed['payload']['size_mib'] == 80
    assert transformed['payload']['adt']['packed_data_ramdisk'] is False
    data_manifest = json.loads(manifest.read_text())
    assert data_manifest['kernel'] == {
        'path': str(kernel.resolve()),
        'sha256': hashlib.sha256(b'kernel').hexdigest(),
    }
    assert data_manifest['kernel_args'] == ['rd=md0', 'sheng-pmgr=2']
    assert data_manifest['diagnostic_argument'] == 'gta4l-sdhci-audit=1'
    assert data_manifest['packed_data_ramdisk'] is False
    assert data_manifest['source_board_sha256'] != \
        data_manifest['diagnostic_board_sha256']
    assert data_manifest['output']['sha256'] == \
        hashlib.sha256(b'fake payload').hexdigest()
    assert data_manifest['payload_contract']['pass'] is True
    assert data_manifest['command'][0] == sys.executable
    assert output.read_bytes() == b'fake payload'
    print('PASS explicit kernel, argument order, transformed board and manifest')


def test_board_argument_strip(base):
    module = load_builder(base / 'check-payload.py')
    board = '''\
[payload]
size_mib = 192
kernel_args = [
    "serial=3",
    # kept comment
    "sheng-pmgr=2",
    "gta4l-cpufreq=1",
    "gta4l-emmc-block=3",
    "gta4l-emmc-windows=1",
    "gta4l-emmc-verify=1",
    "gta4l-emmc-dma=1",
    "gta4l-emmc-root=1",
    "gta4l-data-persist=3",
    "gta4l-data-canary=2",
    "gta4l-store-verify=0",
    "gta4l-sdhci-audit=1",
]

[payload.adt]
packed_data_ramdisk = true
'''
    parsed = tomllib.loads(module.set_diagnostic_board(board, 80))
    assert parsed['payload']['size_mib'] == 80
    args = parsed['payload']['kernel_args']
    assert args == ['serial=3', 'sheng-pmgr=2', 'gta4l-cpufreq=1'], args
    assert parsed['payload']['adt']['packed_data_ramdisk'] is False
    print('PASS board store and diagnostic arguments are stripped')


def test_default_kernel(base):
    unixnu, uefi, device, _kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    code = run(module, [
        *common_arguments(unixnu, uefi, device, data, trust),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    assert '--kernel' not in argv
    assert json.loads(manifest.read_text())['kernel'] is None
    print('PASS default kernel omits --kernel and records a null manifest entry')


def test_missing_kernel(base):
    unixnu, uefi, device, _kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    module = load_builder(checker)
    try:
        run(module, [
            *common_arguments(unixnu, uefi, device, data, trust),
            '--kernel', str(base / 'missing.macho'),
            '--output', str(base / 'payload.img'),
            '--manifest', str(base / 'payload.manifest.json'),
        ])
    except SystemExit as exc:
        assert 'kernel not found' in str(exc), exc
    else:
        raise AssertionError('missing kernel was accepted')
    print('PASS missing kernel is rejected before the build')


def check_emmc_probe(base, number):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    name = f'emmc-probe-{number}'
    argument = f'gta4l-emmc-probe={number}'
    args[args.index('--diagnostic') + 1] = name
    code = run(module, [
        *args,
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    kernel_args = kernel_arguments(argv)
    assert kernel_args[-1] == argument
    assert json.loads(manifest.read_text())['diagnostic_argument'] == \
        argument
    print(f'PASS {name} maps to {argument}')


def test_emmc_probe_4(base):
    check_emmc_probe(base, 4)


def test_emmc_probe_5(base):
    check_emmc_probe(base, 5)


def test_emmc_probe_6(base):
    check_emmc_probe(base, 6)


def test_emmc_probe_7(base):
    check_emmc_probe(base, 7)


def test_emmc_probe_8(base):
    check_emmc_probe(base, 8)


def test_emmc_probe_9(base):
    check_emmc_probe(base, 9)


def test_emmc_probe_10(base):
    check_emmc_probe(base, 10)


def test_emmc_probe_11(base):
    check_emmc_probe(base, 11)


def test_emmc_probe_12(base):
    check_emmc_probe(base, 12)


def test_emmc_probe_13(base):
    check_emmc_probe(base, 13)


def test_emmc_probe_14(base):
    check_emmc_probe(base, 14)


def test_emmc_probe_15(base):
    check_emmc_probe(base, 15)


def test_emmc_probe_16(base):
    check_emmc_probe(base, 16)


def test_emmc_block_1(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1'
    code = run(module, [
        *args,
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    kernel_args = kernel_arguments(argv)
    assert kernel_args[-1] == 'gta4l-emmc-block=1'
    assert json.loads(manifest.read_text())['diagnostic_argument'] == \
        'gta4l-emmc-block=1'
    print('PASS emmc-block-1 maps to gta4l-emmc-block=1')


def test_emmc_block_3(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3'
    code = run(module, [
        *args,
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    kernel_args = kernel_arguments(argv)
    assert kernel_args[-1] == 'gta4l-emmc-block=3'
    assert json.loads(manifest.read_text())['diagnostic_argument'] == \
        'gta4l-emmc-block=3'
    print('PASS emmc-block-3 maps to gta4l-emmc-block=3')


def check_observation_personality(base, personality, block_mode,
                                  modifier='partobs', modifier_value='1'):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base)
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = personality
    code = run(module, [
        *args,
        '--data-ramdisk-manifest', str(fixture),
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    kernel_args = kernel_arguments(argv)
    modifier_argument = f'gta4l-emmc-{modifier}={modifier_value}'
    assert kernel_args[-2:] == [f'gta4l-emmc-block={block_mode}',
                                modifier_argument], kernel_args
    argument = f'gta4l-emmc-block={block_mode} {modifier_argument}'
    manifest_record = json.loads(manifest.read_text())
    assert manifest_record['diagnostic_argument'] == argument
    assert manifest_record['data_ramdisk']['diagnostic'] == 'fs-timer-hold'
    assert manifest_record['data_ramdisk']['hold_after_success'] is True
    print(f'PASS {personality} maps to {argument} with the hold fixture')


def test_partobs_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-partobs'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError('the early-panic fixture was accepted for partobs')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS partobs rejects the early-panic fs-timer fixture')


def test_partobs_rejects_missing_fixture_manifest(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1-partobs'
    try:
        run(module, [
            *args,
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert '--data-ramdisk-manifest' in str(error), error
    else:
        raise AssertionError('partobs was accepted without a fixture manifest')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS partobs rejects a missing fixture manifest')


def test_fixture_manifest_hold_mismatch(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    fixture = write_fixture_manifest(base, 'fs-timer-hold', hold=False)
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-partobs'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(base / 'payload.img'),
            '--manifest', str(base / 'payload.manifest.json'),
        ])
    except SystemExit as error:
        assert 'disagrees' in str(error), error
    else:
        raise AssertionError('a conflicting hold flag was accepted')
    print('PASS fixture manifest hold/diagnostic mismatch is rejected')


def test_emmc_block_1_partobs(base):
    check_observation_personality(base, 'emmc-block-1-partobs', 1)


def test_emmc_block_3_partobs(base):
    check_observation_personality(base, 'emmc-block-3-partobs', 3)


def test_emmc_block_1_partcmp(base):
    check_observation_personality(base, 'emmc-block-1-partcmp', 1,
                                  'partcmp')


def test_emmc_block_3_partcmp(base):
    check_observation_personality(base, 'emmc-block-3-partcmp', 3,
                                  'partcmp')


def test_emmc_block_1_partread(base):
    check_observation_personality(base, 'emmc-block-1-partread', 1,
                                  'partread')


def test_emmc_block_3_partread(base):
    check_observation_personality(base, 'emmc-block-3-partread', 3,
                                  'partread')


def test_emmc_block_1_deblock(base):
    check_observation_personality(base, 'emmc-block-1-deblock', 1,
                                  'deblock')


def test_emmc_block_3_deblock(base):
    check_observation_personality(base, 'emmc-block-3-deblock', 3,
                                  'deblock')


def test_emmc_block_1_breakup(base):
    check_observation_personality(base, 'emmc-block-1-breakup', 1,
                                  'breakup')


def test_emmc_block_3_breakup(base):
    check_observation_personality(base, 'emmc-block-3-breakup', 3,
                                  'breakup')


def test_emmc_block_1_sweep(base):
    check_observation_personality(base, 'emmc-block-1-sweep', 1, 'sweep')


def test_emmc_block_3_sweep(base):
    check_observation_personality(base, 'emmc-block-3-sweep', 3, 'sweep')


def test_emmc_block_3_consume(base):
    check_observation_personality(base, 'emmc-block-3-consume', 3, 'consume')


def test_emmc_block_3_width4(base):
    check_observation_personality(base, 'emmc-block-3-width4', 3, 'width', 4)


def test_emmc_block_3_widthhold(base):
    check_observation_personality(base, 'emmc-block-3-widthhold', 3,
                                  'widthhold')


def test_emmc_block_3_widthpub(base):
    check_observation_personality(base, 'emmc-block-3-widthpub', 3,
                                  'widthpub')


def test_emmc_block_3_speed(base):
    check_observation_personality(base, 'emmc-block-3-speed', 3, 'speed')


def test_emmc_block_3_bulk(base):
    check_observation_personality(base, 'emmc-block-3-bulk', 3, 'bulk')


def test_emmc_block_3_windows(base):
    check_observation_personality(base, 'emmc-block-3-windows', 3,
                                  'windows')


def test_emmc_block_3_verify(base):
    check_observation_personality(base, 'emmc-block-3-verify', 3,
                                  'verify')


def test_emmc_block_3_vread(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base)
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-vread'
    code = run(module, [
        *args,
        '--data-ramdisk-manifest', str(fixture),
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    kernel_args = kernel_arguments(argv)
    expected = ['gta4l-emmc-block=3', 'gta4l-emmc-windows=1',
                'gta4l-emmc-verify=1', 'gta4l-emmc-dma=1',
                'gta4l-emmc-vread=1']
    assert kernel_args[-5:] == expected, kernel_args
    manifest_record = json.loads(manifest.read_text())
    assert manifest_record['diagnostic_argument'] == ' '.join(expected)
    assert manifest_record['data_ramdisk']['diagnostic'] == 'fs-timer-hold'
    assert manifest_record['data_ramdisk']['hold_after_success'] is True
    print('PASS emmc-block-3-vread maps to the five-token VREAD rung')


def test_emmc_block_3_root(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    index = args.index('--data-ramdisk')
    del args[index:index + 2]
    index = args.index('rd=md0')
    del args[index - 1:index + 1]
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-root'
    code = run(module, [
        *args,
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    assert '--data-ramdisk' not in argv
    assert '--data-ramdisk-manifest' not in argv
    kernel_args = kernel_arguments(argv)
    expected = ['gta4l-emmc-block=3', 'gta4l-emmc-windows=1',
                'gta4l-emmc-verify=1', 'gta4l-emmc-dma=1',
                'gta4l-emmc-root=1']
    assert kernel_args[-5:] == expected, kernel_args
    assert 'rd=md0' not in kernel_args
    manifest_record = json.loads(manifest.read_text())
    assert manifest_record['diagnostic_argument'] == ' '.join(expected)
    assert manifest_record['data_ramdisk'] is None
    print('PASS emmc-block-3-root maps to the five-token root rung without a '
          'Data ramdisk')


def test_emmc_block_3_root_rejects_data_ramdisk(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-root'
    try:
        run(module, [
            *args,
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'do not pass --data-ramdisk' in str(error), error
    else:
        raise AssertionError('the root personality accepted a Data ramdisk')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS emmc-block-3-root refuses a Data ramdisk')


def test_emmc_block_3_root_data(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    packed_module = unixnu / 'drivers/DarwinBoot/Test'
    packed_module.mkdir(parents=True)
    (packed_module / 'packed_ramdisk.py').write_text(FAKE_PACKED)
    packed = base / 'owner-data-32.dbr'
    packed.write_bytes(struct.pack('<8sIIQQ', b'DBRDISK1', 1, 4096,
                                   33554432, 0))
    seed = base / 'seed.json'
    seed.write_text(json.dumps({
        'sha256': 'a' * 64,
        'bytes': 33554432,
        'volume_uuid': 'A3168F05-0F99-42FE-AA9F-F0276C1AFBB1',
        'seed': 'test owner Data',
        'guest_mutable': True,
        'owner_keybag_created': False,
        'os_inputs_modified': False,
    }) + '\n')
    record = base / 'argv.json'
    board_record = base / 'board.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(board_record)
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--data-ramdisk') + 1] = str(packed)
    index = args.index('rd=md0')
    del args[index - 1:index + 1]
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-root-data'
    args += ['--data-seed-manifest', str(seed)]
    code = run(module, [
        *args,
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    transformed = tomllib.loads(board_record.read_text())
    assert transformed['payload']['adt']['packed_data_ramdisk'] is True
    argv = json.loads(record.read_text())
    assert '--data-ramdisk' in argv
    kernel_args = kernel_arguments(argv)
    expected = ['gta4l-emmc-block=3', 'gta4l-emmc-windows=1',
                'gta4l-emmc-verify=1', 'gta4l-emmc-dma=1',
                'gta4l-emmc-root=1']
    assert kernel_args[-5:] == expected, kernel_args
    assert 'rd=md0' not in kernel_args
    manifest_record = json.loads(manifest.read_text())
    assert manifest_record['packed_data_ramdisk'] is True
    assert manifest_record['data_seed']['volume_uuid'] == \
        'A3168F05-0F99-42FE-AA9F-F0276C1AFBB1'
    assert manifest_record['data_seed']['packed']['packed'] is True
    print('PASS emmc-block-3-root-data maps to the five-token root rung with '
          'a packed owner Data seed')


def test_emmc_block_3_root_data_rejects_raw(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    seed = base / 'seed.json'
    seed.write_text(json.dumps({
        'sha256': hashlib.sha256(data.read_bytes()).hexdigest(),
        'bytes': data.stat().st_size,
        'volume_uuid': 'A3168F05-0F99-42FE-AA9F-F0276C1AFBB1',
        'seed': 'raw',
        'guest_mutable': True,
        'owner_keybag_created': False,
        'os_inputs_modified': False,
    }) + '\n')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-root-data'
    args += ['--data-seed-manifest', str(seed)]
    try:
        run(module, [
            *args,
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'packed DBRDISK1 seed' in str(error), error
    else:
        raise AssertionError('root-data accepted a raw Data seed')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS emmc-block-3-root-data refuses a raw Data seed')


def test_emmc_block_3_root_data_launchd_policy(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    packed_module = unixnu / 'drivers/DarwinBoot/Test'
    packed_module.mkdir(parents=True)
    (packed_module / 'packed_ramdisk.py').write_text(FAKE_PACKED)
    packed = base / 'owner-data-32.dbr'
    packed.write_bytes(struct.pack('<8sIIQQ', b'DBRDISK1', 1, 4096,
                                   33554432, 0))
    module = load_builder(checker)
    policy_bytes = plistlib.dumps({'com.apple.watchdogd': True},
                                  fmt=plistlib.FMT_BINARY)
    policy_sha = hashlib.sha256(policy_bytes).hexdigest()
    seed_path = base / 'seed.json'
    report_path = base / 'seed-build.json'
    report = {
        'source_raw_sha256': module.BASE_SEED_RAW_SHA256,
        'output_raw_logical_bytes': 33554432,
        'output_raw_sha256': 'a' * 64,
        'output_dbr_sha256': hashlib.sha256(packed.read_bytes()).hexdigest(),
        'source_regular_files': 40,
        'source_regular_bytes': 611715 + len(policy_bytes),
        'tree_added': ['/db/com.apple.xpc.launchd/disabled.plist'],
        'tree_removed': [],
        'tree_changed': [],
        'policy': {
            'path': '/private/var/db/com.apple.xpc.launchd/disabled.plist',
            'plist': {'com.apple.watchdogd': True},
            'uid': 0,
            'gid': 0,
            'mode': '0644',
            'bytes': len(policy_bytes),
        },
        'policy_bytes_sha256': policy_sha,
        'run_as_uid': 0,
        'mounted_with_owners': True,
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    report_sha = hashlib.sha256(report_path.read_bytes()).hexdigest()
    manifest = {
        'sha256': 'a' * 64,
        'bytes': 33554432,
        'volume_uuid': 'A3168F05-0F99-42FE-AA9F-F0276C1AFBB1',
        'seed': 'test owner Data with the watchdogd override',
        'guest_mutable': True,
        'owner_keybag_created': False,
        'os_inputs_modified': False,
        'source_regular_files': 40,
        'source_regular_bytes': 611715 + len(policy_bytes),
        'launchd_disabled': {
            'path': '/private/var/db/com.apple.xpc.launchd/disabled.plist',
            'plist': {'com.apple.watchdogd': True},
            'uid': 0,
            'gid': 0,
            'mode': '0644',
            'bytes': len(policy_bytes),
            'sha256': policy_sha,
            'tree_added': ['/db/com.apple.xpc.launchd/disabled.plist'],
            'tree_removed': [],
            'tree_changed': [],
            'builder_report_sha256': report_sha,
        },
    }
    seed_path.write_text(json.dumps(manifest) + '\n')

    def try_build(name, manifest_text, report_text, extra):
        path = base / f'{name}.json'
        path.write_text(manifest_text)
        report_arg = []
        if report_text is not None:
            report = base / f'{name}-report.json'
            report.write_text(report_text)
            report_arg = ['--data-seed-report', str(report)]
        output = base / f'{name}.img'
        out_manifest = base / f'{name}.manifest.json'
        args = common_arguments(unixnu, uefi, device, data, trust)
        args[args.index('--data-ramdisk') + 1] = str(packed)
        index = args.index('rd=md0')
        del args[index - 1:index + 1]
        args[args.index('--diagnostic') + 1] = 'emmc-block-3-root-data'
        args += ['--data-seed-manifest', str(path), *report_arg, *extra]
        try:
            code = run(module, [
                *args,
                '--kernel', str(kernel),
                '--output', str(output),
                '--manifest', str(out_manifest),
            ])
        except SystemExit as error:
            return str(error)
        assert code == 0
        return json.loads(out_manifest.read_text())

    built = try_build('good', json.dumps(manifest) + '\n',
                      report_path.read_text(),
                      ['--require-launchd-watchdog-policy'])
    assert isinstance(built, dict), built
    assert built['data_seed']['launchd_disabled']['uid'] == 0, built
    assert built['data_seed']['report']['sha256'] == report_sha, built
    print('PASS root-data accepts exactly the root-owned watchdogd override')

    missing = try_build('missing', json.dumps(manifest) + '\n', None, [])
    assert 'requires --data-seed-report' in missing, missing
    changed = dict(report)
    changed['tree_changed'] = ['/db/com.apple.xpc.launchd']
    changed_report = json.dumps(changed, indent=2) + '\n'
    seed_with_changed_report = json.loads(json.dumps(manifest))
    seed_with_changed_report['launchd_disabled'][
        'builder_report_sha256'] = hashlib.sha256(
            changed_report.encode()).hexdigest()
    wrong = try_build('changed', json.dumps(seed_with_changed_report) + '\n',
                      changed_report, ['--require-launchd-watchdog-policy'])
    assert 'removed or changed' in wrong, wrong
    nonroot = json.loads(json.dumps(manifest))
    nonroot['launchd_disabled']['uid'] = 501
    bad = try_build('nonroot', json.dumps(nonroot) + '\n',
                    report_path.read_text(),
                    ['--require-launchd-watchdog-policy'])
    assert 'uid must be 0' in bad, bad
    plain = json.loads(json.dumps(manifest))
    del plain['launchd_disabled']
    required = try_build('plain', json.dumps(plain) + '\n', None,
                         ['--require-launchd-watchdog-policy'])
    assert 'needs the exact' in required, required
    print('PASS root-data refuses a missing report, a changed tree and a '
          'non-root policy')


def test_emmc_block_3_live(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    record = base / 'argv.json'
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base)
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-live'
    code = run(module, [
        *args,
        '--data-ramdisk-manifest', str(fixture),
        '--kernel', str(kernel),
        '--output', str(output),
        '--manifest', str(manifest),
    ])
    assert code == 0
    argv = json.loads(record.read_text())
    kernel_args = kernel_arguments(argv)
    expected = ['gta4l-emmc-block=3', 'gta4l-emmc-bulk=1',
                'gta4l-emmc-dma=1', 'gta4l-emmc-live=1']
    assert kernel_args[-4:] == expected, kernel_args
    argument = ' '.join(expected)
    manifest_record = json.loads(manifest.read_text())
    assert manifest_record['diagnostic_argument'] == argument
    assert manifest_record['data_ramdisk']['diagnostic'] == 'fs-timer-hold'
    assert manifest_record['data_ramdisk']['hold_after_success'] is True
    print(f'PASS emmc-block-3-live maps to {argument} with the hold fixture')


def test_partcmp_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1-partcmp'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError('the early-panic fixture was accepted for partcmp')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS partcmp rejects the early-panic fs-timer fixture')


def test_partread_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1-partread'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for partread')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS partread rejects the early-panic fs-timer fixture')


def test_deblock_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1-deblock'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for deblock')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS deblock rejects the early-panic fs-timer fixture')


def test_breakup_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1-breakup'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for breakup')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS breakup rejects the early-panic fs-timer fixture')


def test_sweep_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-1-sweep'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for sweep')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS sweep rejects the early-panic fs-timer fixture')


def test_consume_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-consume'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for consume')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS consume rejects the early-panic fs-timer fixture')


def test_width4_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-width4'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for width4')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS width4 rejects the early-panic fs-timer fixture')


def test_widthhold_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-widthhold'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for widthhold')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS widthhold rejects the early-panic fs-timer fixture')


def test_widthpub_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-widthpub'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for widthpub')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS widthpub rejects the early-panic fs-timer fixture')


def test_speed_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-speed'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for speed')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS speed rejects the early-panic fs-timer fixture')


def test_bulk_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-bulk'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for bulk')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS bulk rejects the early-panic fs-timer fixture')


def test_live_rejects_early_panic_fixture(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    os.environ['FAKE_UNIXNU_RECORD'] = str(base / 'argv.json')
    os.environ['FAKE_UNIXNU_BOARD'] = str(base / 'board.json')
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    fixture = write_fixture_manifest(base, 'fs-timer')
    module = load_builder(checker)
    args = common_arguments(unixnu, uefi, device, data, trust)
    args[args.index('--diagnostic') + 1] = 'emmc-block-3-live'
    try:
        run(module, [
            *args,
            '--data-ramdisk-manifest', str(fixture),
            '--kernel', str(kernel),
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    except SystemExit as error:
        assert 'fs-timer-hold' in str(error), error
    else:
        raise AssertionError(
            'the early-panic fixture was accepted for live')
    assert not output.exists()
    assert not manifest.exists()
    print('PASS live rejects the early-panic fs-timer fixture')


def test_diagnostic_contract(_base):
    spec = importlib.util.spec_from_file_location(
        'gta4l_payload_checker', ROOT / 'scripts/check-gta4l-payload.py')
    checker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checker)

    def checks(args, expected='any'):
        return checker.diagnostic_contract(args, expected)

    good = checks('rd=md0 gta4l-emmc-block=1', 'emmc-block-1')
    assert all(good.values()), good
    chunked = checks('rd=md0 gta4l-emmc-block=3', 'emmc-block-3')
    assert all(chunked.values()), chunked
    duplicate = checks('gta4l-emmc-block=1 gta4l-emmc-block=1')
    assert duplicate['exactly_one_diagnostic_argument']
    assert not duplicate['exactly_one_block_mode_token']
    duplicate_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-block=3')
    assert duplicate_chunked['exactly_one_diagnostic_argument']
    assert not duplicate_chunked['exactly_one_block_mode_token']
    mixed = checks('gta4l-emmc-probe=1 gta4l-emmc-block=1')
    assert not mixed['exactly_one_diagnostic_argument']
    mixed_chunked = checks('gta4l-emmc-probe=1 gta4l-emmc-block=3')
    assert not mixed_chunked['exactly_one_diagnostic_argument']
    malformed_probe = checks('gta4l-emmc-block=1 gta4l-emmc-probe=99')
    assert malformed_probe['exactly_one_diagnostic_argument']
    assert not malformed_probe['no_probe_token_in_block_mode']
    stray_block = checks('gta4l-emmc-probe=1 gta4l-emmc-block=2')
    assert stray_block['exactly_one_diagnostic_argument']
    assert not stray_block['no_block_token_outside_block_mode']
    deferred = checks('gta4l-emmc-block=2')
    assert not deferred['exactly_one_diagnostic_argument']
    wrong = checks('gta4l-emmc-block=1', 'emmc-probe-1')
    assert not wrong['emmc-probe-1_diagnostic_selected']
    observed = checks('rd=md0 gta4l-emmc-block=1 gta4l-emmc-partobs=1',
                      'emmc-block-1-partobs')
    assert all(observed.values()), observed
    observed_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-partobs=1', 'emmc-block-3-partobs')
    assert all(observed_chunked.values()), observed_chunked
    orphan = checks('gta4l-emmc-probe=1 gta4l-emmc-partobs=1')
    assert not orphan['no_partobs_token_outside_block_mode']
    duplicate_partobs = checks(
        'gta4l-emmc-block=1 gta4l-emmc-partobs=1 gta4l-emmc-partobs=1',
        'emmc-block-1-partobs')
    assert not duplicate_partobs['at_most_one_partobs_token']
    bad_value = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=2',
                       'emmc-block-1-partobs')
    assert not bad_value['partobs_value_one']
    assert not bad_value['emmc-block-1-partobs_diagnostic_selected']
    plain_expected = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=1',
                            'emmc-block-1')
    assert not plain_expected['emmc-block-1_diagnostic_selected']
    missing_partobs = checks('gta4l-emmc-block=1', 'emmc-block-1-partobs')
    assert not missing_partobs['emmc-block-1-partobs_diagnostic_selected']
    compared = checks('rd=md0 gta4l-emmc-block=1 gta4l-emmc-partcmp=1',
                      'emmc-block-1-partcmp')
    assert all(compared.values()), compared
    compared_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-partcmp=1', 'emmc-block-3-partcmp')
    assert all(compared_chunked.values()), compared_chunked
    orphan_partcmp = checks('gta4l-emmc-probe=1 gta4l-emmc-partcmp=1')
    assert not orphan_partcmp['no_partcmp_token_outside_block_mode']
    duplicate_partcmp = checks(
        'gta4l-emmc-block=1 gta4l-emmc-partcmp=1 gta4l-emmc-partcmp=1',
        'emmc-block-1-partcmp')
    assert not duplicate_partcmp['at_most_one_partcmp_token']
    bad_partcmp_value = checks('gta4l-emmc-block=1 gta4l-emmc-partcmp=2',
                               'emmc-block-1-partcmp')
    assert not bad_partcmp_value['partcmp_value_one']
    assert not bad_partcmp_value[
        'emmc-block-1-partcmp_diagnostic_selected']
    both_modifiers = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=1 '
                            'gta4l-emmc-partcmp=1')
    assert not both_modifiers['partobs_partcmp_exclusive']
    plain_partcmp_expected = checks(
        'gta4l-emmc-block=1 gta4l-emmc-partcmp=1', 'emmc-block-1')
    assert not plain_partcmp_expected['emmc-block-1_diagnostic_selected']
    missing_partcmp = checks('gta4l-emmc-block=1', 'emmc-block-1-partcmp')
    assert not missing_partcmp['emmc-block-1-partcmp_diagnostic_selected']
    read = checks('rd=md0 gta4l-emmc-block=1 gta4l-emmc-partread=1',
                  'emmc-block-1-partread')
    assert all(read.values()), read
    read_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-partread=1',
        'emmc-block-3-partread')
    assert all(read_chunked.values()), read_chunked
    orphan_partread = checks('gta4l-emmc-probe=1 gta4l-emmc-partread=1')
    assert not orphan_partread['no_partread_token_outside_block_mode']
    duplicate_partread = checks(
        'gta4l-emmc-block=1 gta4l-emmc-partread=1 gta4l-emmc-partread=1',
        'emmc-block-1-partread')
    assert not duplicate_partread['at_most_one_partread_token']
    bad_partread_value = checks('gta4l-emmc-block=1 gta4l-emmc-partread=2',
                                'emmc-block-1-partread')
    assert not bad_partread_value['partread_value_one']
    assert not bad_partread_value[
        'emmc-block-1-partread_diagnostic_selected']
    partread_partobs = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=1 '
                              'gta4l-emmc-partread=1')
    assert not partread_partobs['partread_partobs_exclusive']
    partread_partcmp = checks('gta4l-emmc-block=1 gta4l-emmc-partcmp=1 '
                              'gta4l-emmc-partread=1')
    assert not partread_partcmp['partread_partcmp_exclusive']
    plain_partread_expected = checks(
        'gta4l-emmc-block=1 gta4l-emmc-partread=1', 'emmc-block-1')
    assert not plain_partread_expected['emmc-block-1_diagnostic_selected']
    missing_partread = checks('gta4l-emmc-block=1', 'emmc-block-1-partread')
    assert not missing_partread[
        'emmc-block-1-partread_diagnostic_selected']
    deblocked = checks('rd=md0 gta4l-emmc-block=1 gta4l-emmc-deblock=1',
                       'emmc-block-1-deblock')
    assert all(deblocked.values()), deblocked
    deblocked_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-deblock=1',
        'emmc-block-3-deblock')
    assert all(deblocked_chunked.values()), deblocked_chunked
    orphan_deblock = checks('gta4l-emmc-probe=1 gta4l-emmc-deblock=1')
    assert not orphan_deblock['no_deblock_token_outside_block_mode']
    duplicate_deblock = checks(
        'gta4l-emmc-block=1 gta4l-emmc-deblock=1 gta4l-emmc-deblock=1',
        'emmc-block-1-deblock')
    assert not duplicate_deblock['at_most_one_deblock_token']
    bad_deblock_value = checks('gta4l-emmc-block=1 gta4l-emmc-deblock=2',
                               'emmc-block-1-deblock')
    assert not bad_deblock_value['deblock_value_one']
    assert not bad_deblock_value[
        'emmc-block-1-deblock_diagnostic_selected']
    deblock_partobs = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=1 '
                             'gta4l-emmc-deblock=1')
    assert not deblock_partobs['deblock_partobs_exclusive']
    deblock_partcmp = checks('gta4l-emmc-block=1 gta4l-emmc-partcmp=1 '
                             'gta4l-emmc-deblock=1')
    assert not deblock_partcmp['deblock_partcmp_exclusive']
    deblock_partread = checks('gta4l-emmc-block=1 gta4l-emmc-partread=1 '
                              'gta4l-emmc-deblock=1')
    assert not deblock_partread['deblock_partread_exclusive']
    plain_deblock_expected = checks(
        'gta4l-emmc-block=1 gta4l-emmc-deblock=1', 'emmc-block-1')
    assert not plain_deblock_expected['emmc-block-1_diagnostic_selected']
    missing_deblock = checks('gta4l-emmc-block=1', 'emmc-block-1-deblock')
    assert not missing_deblock[
        'emmc-block-1-deblock_diagnostic_selected']
    broken = checks('rd=md0 gta4l-emmc-block=1 gta4l-emmc-breakup=1',
                    'emmc-block-1-breakup')
    assert all(broken.values()), broken
    broken_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-breakup=1',
        'emmc-block-3-breakup')
    assert all(broken_chunked.values()), broken_chunked
    orphan_breakup = checks('gta4l-emmc-probe=1 gta4l-emmc-breakup=1')
    assert not orphan_breakup['no_breakup_token_outside_block_mode']
    duplicate_breakup = checks(
        'gta4l-emmc-block=1 gta4l-emmc-breakup=1 gta4l-emmc-breakup=1',
        'emmc-block-1-breakup')
    assert not duplicate_breakup['at_most_one_breakup_token']
    bad_breakup_value = checks('gta4l-emmc-block=1 gta4l-emmc-breakup=2',
                               'emmc-block-1-breakup')
    assert not bad_breakup_value['breakup_value_one']
    assert not bad_breakup_value[
        'emmc-block-1-breakup_diagnostic_selected']
    breakup_partobs = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=1 '
                             'gta4l-emmc-breakup=1')
    assert not breakup_partobs['breakup_partobs_exclusive']
    breakup_partcmp = checks('gta4l-emmc-block=1 gta4l-emmc-partcmp=1 '
                             'gta4l-emmc-breakup=1')
    assert not breakup_partcmp['breakup_partcmp_exclusive']
    breakup_partread = checks('gta4l-emmc-block=1 gta4l-emmc-partread=1 '
                              'gta4l-emmc-breakup=1')
    assert not breakup_partread['breakup_partread_exclusive']
    breakup_deblock = checks('gta4l-emmc-block=1 gta4l-emmc-deblock=1 '
                             'gta4l-emmc-breakup=1')
    assert not breakup_deblock['breakup_deblock_exclusive']
    plain_breakup_expected = checks(
        'gta4l-emmc-block=1 gta4l-emmc-breakup=1', 'emmc-block-1')
    assert not plain_breakup_expected['emmc-block-1_diagnostic_selected']
    missing_breakup = checks('gta4l-emmc-block=1', 'emmc-block-1-breakup')
    assert not missing_breakup[
        'emmc-block-1-breakup_diagnostic_selected']
    broken_sweep = checks('rd=md0 gta4l-emmc-block=1 gta4l-emmc-sweep=1',
                          'emmc-block-1-sweep')
    assert all(broken_sweep.values()), broken_sweep
    broken_sweep_chunked = checks(
        'gta4l-emmc-block=3 gta4l-emmc-sweep=1',
        'emmc-block-3-sweep')
    assert all(broken_sweep_chunked.values()), broken_sweep_chunked
    orphan_sweep = checks('gta4l-emmc-probe=1 gta4l-emmc-sweep=1')
    assert not orphan_sweep['no_sweep_token_outside_block_mode']
    duplicate_sweep = checks(
        'gta4l-emmc-block=1 gta4l-emmc-sweep=1 gta4l-emmc-sweep=1',
        'emmc-block-1-sweep')
    assert not duplicate_sweep['at_most_one_sweep_token']
    bad_sweep_value = checks('gta4l-emmc-block=1 gta4l-emmc-sweep=2',
                             'emmc-block-1-sweep')
    assert not bad_sweep_value['sweep_value_one']
    assert not bad_sweep_value['emmc-block-1-sweep_diagnostic_selected']
    sweep_partobs = checks('gta4l-emmc-block=1 gta4l-emmc-partobs=1 '
                           'gta4l-emmc-sweep=1')
    assert not sweep_partobs['sweep_partobs_exclusive']
    sweep_partcmp = checks('gta4l-emmc-block=1 gta4l-emmc-partcmp=1 '
                           'gta4l-emmc-sweep=1')
    assert not sweep_partcmp['sweep_partcmp_exclusive']
    sweep_partread = checks('gta4l-emmc-block=1 gta4l-emmc-partread=1 '
                            'gta4l-emmc-sweep=1')
    assert not sweep_partread['sweep_partread_exclusive']
    sweep_deblock = checks('gta4l-emmc-block=1 gta4l-emmc-deblock=1 '
                           'gta4l-emmc-sweep=1')
    assert not sweep_deblock['sweep_deblock_exclusive']
    sweep_breakup = checks('gta4l-emmc-block=1 gta4l-emmc-breakup=1 '
                           'gta4l-emmc-sweep=1')
    assert not sweep_breakup['sweep_breakup_exclusive']
    plain_sweep_expected = checks(
        'gta4l-emmc-block=1 gta4l-emmc-sweep=1', 'emmc-block-1')
    assert not plain_sweep_expected['emmc-block-1_diagnostic_selected']
    missing_sweep = checks('gta4l-emmc-block=1', 'emmc-block-1-sweep')
    assert not missing_sweep['emmc-block-1-sweep_diagnostic_selected']
    good_consume = checks('gta4l-emmc-block=3 gta4l-emmc-consume=1',
                          'emmc-block-3-consume')
    assert all(good_consume.values()), good_consume
    orphan_consume = checks('gta4l-emmc-probe=1 gta4l-emmc-consume=1')
    assert not orphan_consume['no_consume_token_outside_block_mode']
    duplicate_consume = checks(
        'gta4l-emmc-block=3 gta4l-emmc-consume=1 '
        'gta4l-emmc-consume=1', 'emmc-block-3-consume')
    assert not duplicate_consume['at_most_one_consume_token']
    bad_consume_value = checks('gta4l-emmc-block=3 gta4l-emmc-consume=2',
                               'emmc-block-3-consume')
    assert not bad_consume_value['consume_value_one']
    assert not bad_consume_value['emmc-block-3-consume_diagnostic_selected']
    consume_block_one = checks('gta4l-emmc-block=1 gta4l-emmc-consume=1')
    assert not consume_block_one['consume_requires_block_three']
    consume_partobs = checks('gta4l-emmc-block=3 gta4l-emmc-partobs=1 '
                             'gta4l-emmc-consume=1')
    assert not consume_partobs['consume_partobs_exclusive']
    consume_partcmp = checks('gta4l-emmc-block=3 gta4l-emmc-partcmp=1 '
                             'gta4l-emmc-consume=1')
    assert not consume_partcmp['consume_partcmp_exclusive']
    consume_partread = checks('gta4l-emmc-block=3 gta4l-emmc-partread=1 '
                              'gta4l-emmc-consume=1')
    assert not consume_partread['consume_partread_exclusive']
    consume_deblock = checks('gta4l-emmc-block=3 gta4l-emmc-deblock=1 '
                             'gta4l-emmc-consume=1')
    assert not consume_deblock['consume_deblock_exclusive']
    consume_breakup = checks('gta4l-emmc-block=3 gta4l-emmc-breakup=1 '
                             'gta4l-emmc-consume=1')
    assert not consume_breakup['consume_breakup_exclusive']
    consume_sweep = checks('gta4l-emmc-block=3 gta4l-emmc-sweep=1 '
                           'gta4l-emmc-consume=1')
    assert not consume_sweep['consume_sweep_exclusive']
    plain_consume_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-consume=1', 'emmc-block-3')
    assert not plain_consume_expected['emmc-block-3_diagnostic_selected']
    missing_consume = checks('gta4l-emmc-block=3', 'emmc-block-3-consume')
    assert not missing_consume['emmc-block-3-consume_diagnostic_selected']
    good_width = checks('gta4l-emmc-block=3 gta4l-emmc-width=4',
                        'emmc-block-3-width4')
    assert all(good_width.values()), good_width
    orphan_width = checks('gta4l-emmc-probe=1 gta4l-emmc-width=4')
    assert not orphan_width['no_width_token_outside_block_mode']
    duplicate_width = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 gta4l-emmc-width=4',
        'emmc-block-3-width4')
    assert not duplicate_width['at_most_one_width_token']
    for width in ('0', '1', '2', '3', '5', '8'):
        bad_width_value = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-width={width}',
            'emmc-block-3-width4')
        assert not bad_width_value['width_value_four'], bad_width_value
        assert not bad_width_value[
            'emmc-block-3-width4_diagnostic_selected'], bad_width_value
    width_block_one = checks('gta4l-emmc-block=1 gta4l-emmc-width=4',
                             'emmc-block-3-width4')
    assert not width_block_one['width_requires_block_three']
    assert not width_block_one['emmc-block-3-width4_diagnostic_selected']
    width_duplicate_block = checks(
        'gta4l-emmc-block=3 gta4l-emmc-block=3 gta4l-emmc-width=4',
        'emmc-block-3-width4')
    assert not width_duplicate_block['exactly_one_block_mode_token']
    width_with_probe = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-block=3 gta4l-emmc-width=4',
        'emmc-block-3-width4')
    assert not width_with_probe['no_probe_token_in_block_mode']
    assert not width_with_probe[
        'emmc-block-3-width4_diagnostic_selected']
    missing_width = checks('gta4l-emmc-block=3', 'emmc-block-3-width4')
    assert not missing_width['emmc-block-3-width4_diagnostic_selected']
    plain_width_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4', 'emmc-block-3')
    assert not plain_width_expected['emmc-block-3_diagnostic_selected']
    for modifier, key in (
            ('partobs', 'width_partobs_exclusive'),
            ('partcmp', 'width_partcmp_exclusive'),
            ('partread', 'width_partread_exclusive'),
            ('deblock', 'width_deblock_exclusive'),
            ('breakup', 'width_breakup_exclusive'),
            ('sweep', 'width_sweep_exclusive'),
            ('consume', 'width_consume_exclusive')):
        conflict = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-width=4', 'emmc-block-3-width4')
        assert not conflict[key], conflict
        assert not conflict[
            'emmc-block-3-width4_diagnostic_selected'], conflict
        smuggled = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-width=4', f'emmc-block-3-{modifier}')
        assert not smuggled[
            f'emmc-block-3-{modifier}_diagnostic_selected'], smuggled
    good_widthhold = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1',
        'emmc-block-3-widthhold')
    assert all(good_widthhold.values()), good_widthhold
    orphan_widthhold = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-widthhold=1')
    assert not orphan_widthhold['no_widthhold_token_outside_block_mode']
    duplicate_widthhold = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-widthhold=1', 'emmc-block-3-widthhold')
    assert not duplicate_widthhold['at_most_one_widthhold_token']
    for value in ('0', '2', '-1', '', 'true'):
        bad_widthhold_value = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-widthhold={value}',
            'emmc-block-3-widthhold')
        assert not bad_widthhold_value['widthhold_value_one'], \
            bad_widthhold_value
        assert not bad_widthhold_value[
            'emmc-block-3-widthhold_diagnostic_selected'], \
            bad_widthhold_value
    widthhold_block_one = checks(
        'gta4l-emmc-block=1 gta4l-emmc-widthhold=1',
        'emmc-block-3-widthhold')
    assert not widthhold_block_one['widthhold_requires_block_three']
    assert not widthhold_block_one[
        'emmc-block-3-widthhold_diagnostic_selected']
    widthhold_duplicate_block = checks(
        'gta4l-emmc-block=3 gta4l-emmc-block=3 '
        'gta4l-emmc-widthhold=1', 'emmc-block-3-widthhold')
    assert not widthhold_duplicate_block['exactly_one_block_mode_token']
    widthhold_with_probe = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-block=3 gta4l-emmc-widthhold=1',
        'emmc-block-3-widthhold')
    assert not widthhold_with_probe['no_probe_token_in_block_mode']
    assert not widthhold_with_probe[
        'emmc-block-3-widthhold_diagnostic_selected']
    missing_widthhold = checks(
        'gta4l-emmc-block=3', 'emmc-block-3-widthhold')
    assert not missing_widthhold[
        'emmc-block-3-widthhold_diagnostic_selected']
    plain_widthhold_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1', 'emmc-block-3')
    assert not plain_widthhold_expected['emmc-block-3_diagnostic_selected']
    for modifier, key in (
            ('partobs', 'widthhold_partobs_exclusive'),
            ('partcmp', 'widthhold_partcmp_exclusive'),
            ('partread', 'widthhold_partread_exclusive'),
            ('deblock', 'widthhold_deblock_exclusive'),
            ('breakup', 'widthhold_breakup_exclusive'),
            ('sweep', 'widthhold_sweep_exclusive'),
            ('consume', 'widthhold_consume_exclusive')):
        conflict = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-widthhold=1', 'emmc-block-3-widthhold')
        assert not conflict[key], conflict
        assert not conflict[
            'emmc-block-3-widthhold_diagnostic_selected'], conflict
        smuggled = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-widthhold=1', f'emmc-block-3-{modifier}')
        assert not smuggled[
            f'emmc-block-3-{modifier}_diagnostic_selected'], smuggled
    width_widthhold_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-widthhold=1', 'emmc-block-3-widthhold')
    assert not width_widthhold_conflict['widthhold_width_exclusive']
    assert not width_widthhold_conflict[
        'emmc-block-3-widthhold_diagnostic_selected']
    width4_with_widthhold = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-widthhold=1', 'emmc-block-3-width4')
    assert not width4_with_widthhold[
        'emmc-block-3-width4_diagnostic_selected']
    good_widthpub = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1',
        'emmc-block-3-widthpub')
    assert all(good_widthpub.values()), good_widthpub
    orphan_widthpub = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-widthpub=1')
    assert not orphan_widthpub['no_widthpub_token_outside_block_mode']
    duplicate_widthpub = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1 '
        'gta4l-emmc-widthpub=1', 'emmc-block-3-widthpub')
    assert not duplicate_widthpub['at_most_one_widthpub_token']
    for value in ('0', '2', '-1', '', 'true'):
        bad_widthpub_value = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-widthpub={value}',
            'emmc-block-3-widthpub')
        assert not bad_widthpub_value['widthpub_value_one'], \
            bad_widthpub_value
        assert not bad_widthpub_value[
            'emmc-block-3-widthpub_diagnostic_selected'], \
            bad_widthpub_value
    widthpub_block_one = checks(
        'gta4l-emmc-block=1 gta4l-emmc-widthpub=1',
        'emmc-block-3-widthpub')
    assert not widthpub_block_one['widthpub_requires_block_three']
    assert not widthpub_block_one[
        'emmc-block-3-widthpub_diagnostic_selected']
    widthpub_duplicate_block = checks(
        'gta4l-emmc-block=3 gta4l-emmc-block=3 '
        'gta4l-emmc-widthpub=1', 'emmc-block-3-widthpub')
    assert not widthpub_duplicate_block['exactly_one_block_mode_token']
    widthpub_with_probe = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-block=3 gta4l-emmc-widthpub=1',
        'emmc-block-3-widthpub')
    assert not widthpub_with_probe['no_probe_token_in_block_mode']
    assert not widthpub_with_probe[
        'emmc-block-3-widthpub_diagnostic_selected']
    missing_widthpub = checks(
        'gta4l-emmc-block=3', 'emmc-block-3-widthpub')
    assert not missing_widthpub[
        'emmc-block-3-widthpub_diagnostic_selected']
    plain_widthpub_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1', 'emmc-block-3')
    assert not plain_widthpub_expected['emmc-block-3_diagnostic_selected']
    for modifier in ('partobs', 'partcmp', 'partread', 'deblock', 'breakup',
                     'sweep', 'consume'):
        key = f'widthpub_{modifier}_exclusive'
        conflict = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-widthpub=1', 'emmc-block-3-widthpub')
        assert not conflict[key], conflict
        assert not conflict[
            'emmc-block-3-widthpub_diagnostic_selected'], conflict
        smuggled = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-widthpub=1', f'emmc-block-3-{modifier}')
        assert not smuggled[
            f'emmc-block-3-{modifier}_diagnostic_selected'], smuggled
    widthpub_width_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-widthpub=1', 'emmc-block-3-widthpub')
    assert not widthpub_width_conflict['widthpub_width_exclusive']
    assert not widthpub_width_conflict[
        'emmc-block-3-widthpub_diagnostic_selected']
    width4_with_widthpub = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-widthpub=1', 'emmc-block-3-width4')
    assert not width4_with_widthpub[
        'emmc-block-3-width4_diagnostic_selected']
    widthpub_widthhold_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-widthpub=1', 'emmc-block-3-widthpub')
    assert not widthpub_widthhold_conflict[
        'widthpub_widthhold_exclusive']
    assert not widthpub_widthhold_conflict[
        'emmc-block-3-widthpub_diagnostic_selected']
    widthhold_with_widthpub = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-widthpub=1', 'emmc-block-3-widthhold')
    assert not widthhold_with_widthpub[
        'emmc-block-3-widthhold_diagnostic_selected']
    good_speed = checks(
        'gta4l-emmc-block=3 gta4l-emmc-speed=1', 'emmc-block-3-speed')
    assert all(good_speed.values()), good_speed
    orphan_speed = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-speed=1')
    assert not orphan_speed['no_speed_token_outside_block_mode']
    duplicate_speed = checks(
        'gta4l-emmc-block=3 gta4l-emmc-speed=1 '
        'gta4l-emmc-speed=1', 'emmc-block-3-speed')
    assert not duplicate_speed['at_most_one_speed_token']
    for value in ('0', '2', '-1', '', 'true'):
        bad_speed_value = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-speed={value}',
            'emmc-block-3-speed')
        assert not bad_speed_value['speed_value_one'], bad_speed_value
        assert not bad_speed_value[
            'emmc-block-3-speed_diagnostic_selected'], bad_speed_value
    speed_block_one = checks(
        'gta4l-emmc-block=1 gta4l-emmc-speed=1',
        'emmc-block-3-speed')
    assert not speed_block_one['speed_requires_block_three']
    assert not speed_block_one['emmc-block-3-speed_diagnostic_selected']
    speed_duplicate_block = checks(
        'gta4l-emmc-block=3 gta4l-emmc-block=3 '
        'gta4l-emmc-speed=1', 'emmc-block-3-speed')
    assert not speed_duplicate_block['exactly_one_block_mode_token']
    speed_with_probe = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-block=3 gta4l-emmc-speed=1',
        'emmc-block-3-speed')
    assert not speed_with_probe['no_probe_token_in_block_mode']
    assert not speed_with_probe[
        'emmc-block-3-speed_diagnostic_selected']
    missing_speed = checks(
        'gta4l-emmc-block=3', 'emmc-block-3-speed')
    assert not missing_speed['emmc-block-3-speed_diagnostic_selected']
    plain_speed_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-speed=1', 'emmc-block-3')
    assert not plain_speed_expected['emmc-block-3_diagnostic_selected']
    for modifier in ('partobs', 'partcmp', 'partread', 'deblock', 'breakup',
                     'sweep', 'consume'):
        key = f'speed_{modifier}_exclusive'
        conflict = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-speed=1', 'emmc-block-3-speed')
        assert not conflict[key], conflict
        assert not conflict[
            'emmc-block-3-speed_diagnostic_selected'], conflict
        smuggled = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-speed=1', f'emmc-block-3-{modifier}')
        assert not smuggled[
            f'emmc-block-3-{modifier}_diagnostic_selected'], smuggled
    speed_width_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-speed=1', 'emmc-block-3-speed')
    assert not speed_width_conflict['speed_width_exclusive']
    speed_width_conflict_two = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-speed=1', 'emmc-block-3-width4')
    assert not speed_width_conflict_two[
        'emmc-block-3-width4_diagnostic_selected']
    speed_widthhold_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-speed=1', 'emmc-block-3-speed')
    assert not speed_widthhold_conflict['speed_widthhold_exclusive']
    speed_widthpub_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1 '
        'gta4l-emmc-speed=1', 'emmc-block-3-speed')
    assert not speed_widthpub_conflict['speed_widthpub_exclusive']
    widthpub_with_speed = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1 '
        'gta4l-emmc-speed=1', 'emmc-block-3-widthpub')
    assert not widthpub_with_speed[
        'emmc-block-3-widthpub_diagnostic_selected']
    widthhold_with_speed = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-speed=1', 'emmc-block-3-widthhold')
    assert not widthhold_with_speed[
        'emmc-block-3-widthhold_diagnostic_selected']
    good_bulk = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert all(good_bulk.values()), good_bulk
    orphan_bulk = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-bulk=1')
    assert not orphan_bulk['no_bulk_token_outside_block_mode']
    duplicate_bulk = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert not duplicate_bulk['at_most_one_bulk_token']
    for value in ('0', '2', '-1', '', 'true'):
        bad_bulk_value = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-bulk={value}',
            'emmc-block-3-bulk')
        assert not bad_bulk_value['bulk_value_one'], bad_bulk_value
        assert not bad_bulk_value[
            'emmc-block-3-bulk_diagnostic_selected'], bad_bulk_value
    bulk_block_one = checks(
        'gta4l-emmc-block=1 gta4l-emmc-bulk=1',
        'emmc-block-3-bulk')
    assert not bulk_block_one['bulk_requires_block_three']
    assert not bulk_block_one['emmc-block-3-bulk_diagnostic_selected']
    bulk_duplicate_block = checks(
        'gta4l-emmc-block=3 gta4l-emmc-block=3 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert not bulk_duplicate_block['exactly_one_block_mode_token']
    bulk_with_probe = checks(
        'gta4l-emmc-probe=1 gta4l-emmc-block=3 gta4l-emmc-bulk=1',
        'emmc-block-3-bulk')
    assert not bulk_with_probe['no_probe_token_in_block_mode']
    assert not bulk_with_probe[
        'emmc-block-3-bulk_diagnostic_selected']
    missing_bulk = checks(
        'gta4l-emmc-block=3', 'emmc-block-3-bulk')
    assert not missing_bulk['emmc-block-3-bulk_diagnostic_selected']
    plain_bulk_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1', 'emmc-block-3')
    assert not plain_bulk_expected['emmc-block-3_diagnostic_selected']
    for modifier in ('partobs', 'partcmp', 'partread', 'deblock', 'breakup',
                     'sweep', 'consume'):
        key = f'bulk_{modifier}_exclusive'
        conflict = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
        assert not conflict[key], conflict
        assert not conflict[
            'emmc-block-3-bulk_diagnostic_selected'], conflict
        smuggled = checks(
            f'gta4l-emmc-block=3 gta4l-emmc-{modifier}=1 '
            'gta4l-emmc-bulk=1', f'emmc-block-3-{modifier}')
        assert not smuggled[
            f'emmc-block-3-{modifier}_diagnostic_selected'], smuggled
    bulk_width_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert not bulk_width_conflict['bulk_width_exclusive']
    assert not bulk_width_conflict[
        'emmc-block-3-bulk_diagnostic_selected']
    bulk_width_conflict_two = checks(
        'gta4l-emmc-block=3 gta4l-emmc-width=4 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-width4')
    assert not bulk_width_conflict_two[
        'emmc-block-3-width4_diagnostic_selected']
    bulk_widthhold_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert not bulk_widthhold_conflict['bulk_widthhold_exclusive']
    bulk_widthpub_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert not bulk_widthpub_conflict['bulk_widthpub_exclusive']
    bulk_speed_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-speed=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-bulk')
    assert not bulk_speed_conflict['bulk_speed_exclusive']
    speed_with_bulk = checks(
        'gta4l-emmc-block=3 gta4l-emmc-speed=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-speed')
    assert not speed_with_bulk[
        'emmc-block-3-speed_diagnostic_selected']
    widthpub_with_bulk = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthpub=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-widthpub')
    assert not widthpub_with_bulk[
        'emmc-block-3-widthpub_diagnostic_selected']
    widthhold_with_bulk = checks(
        'gta4l-emmc-block=3 gta4l-emmc-widthhold=1 '
        'gta4l-emmc-bulk=1', 'emmc-block-3-widthhold')
    assert not widthhold_with_bulk[
        'emmc-block-3-widthhold_diagnostic_selected']
    good_live = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-live=1', 'emmc-block-3-live')
    assert all(good_live.values()), good_live
    live_missing_dma = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-live=1',
        'emmc-block-3-live')
    assert not live_missing_dma['live_requires_dma']
    assert not live_missing_dma[
        'emmc-block-3-live_diagnostic_selected']
    live_missing_bulk = checks(
        'gta4l-emmc-block=3 gta4l-emmc-dma=1 gta4l-emmc-live=1',
        'emmc-block-3-live')
    assert not live_missing_bulk['live_requires_bulk']
    assert not live_missing_bulk[
        'emmc-block-3-live_diagnostic_selected']
    live_block_one = checks(
        'gta4l-emmc-block=1 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-live=1', 'emmc-block-3-live')
    assert not live_block_one['live_requires_block_three']
    assert not live_block_one[
        'emmc-block-3-live_diagnostic_selected']
    slow_without_live = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-slow=1')
    assert not slow_without_live['slow_requires_live']
    live_with_slow = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-live=1 gta4l-emmc-slow=1', 'emmc-block-3-live')
    assert not live_with_slow['emmc-block-3-live_diagnostic_selected']
    orphan_live = checks('gta4l-emmc-probe=1 gta4l-emmc-live=1')
    assert not orphan_live['no_live_token_outside_block_mode']
    duplicate_live = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-live=1 gta4l-emmc-live=1', 'emmc-block-3-live')
    assert not duplicate_live['at_most_one_live_token']
    live_speed_conflict = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-live=1 gta4l-emmc-speed=1', 'emmc-block-3-live')
    assert not live_speed_conflict['live_speed_exclusive']
    assert not live_speed_conflict[
        'emmc-block-3-live_diagnostic_selected']
    plain_live_expected = checks(
        'gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-live=1', 'emmc-block-3')
    assert not plain_live_expected['emmc-block-3_diagnostic_selected']
    good_verify = checks(
        'gta4l-emmc-block=3 gta4l-emmc-windows=1 gta4l-emmc-verify=1 '
        'gta4l-emmc-dma=1', 'emmc-block-3-verify')
    assert all(good_verify.values()), good_verify
    missing_verify = checks(
        'gta4l-emmc-block=3 gta4l-emmc-windows=1 gta4l-emmc-dma=1',
        'emmc-block-3-verify')
    assert not missing_verify['emmc-block-3-verify_diagnostic_selected'], \
        missing_verify
    root_args = ('gta4l-emmc-block=3 gta4l-emmc-windows=1 '
                 'gta4l-emmc-verify=1 gta4l-emmc-dma=1 '
                 'gta4l-emmc-root=1')
    root = checks(root_args, 'emmc-block-3-root')
    assert all(root.values()), root
    root_rd = checks(root_args + ' rd=md0', 'emmc-block-3-root')
    assert not root_rd['emmc-block-3-root_no_ramdisk_override'], root_rd
    root_rootdev = checks(root_args + ' rootdev=md0', 'emmc-block-3-root')
    assert not root_rootdev[
        'emmc-block-3-root_no_ramdisk_override'], root_rootdev
    root_block_one = checks(
        root_args.replace('gta4l-emmc-block=3', 'gta4l-emmc-block=1'),
        'emmc-block-3-root')
    assert not root_block_one['root_requires_block_three'], root_block_one
    assert not root_block_one[
        'emmc-block-3-root_diagnostic_selected'], root_block_one
    root_missing_windows = checks(
        root_args.replace('gta4l-emmc-windows=1 ', ''),
        'emmc-block-3-root')
    assert not root_missing_windows[
        'root_requires_windows_verify_dma'], root_missing_windows
    assert not root_missing_windows[
        'emmc-block-3-root_diagnostic_selected'], root_missing_windows
    root_missing_verify = checks(
        root_args.replace('gta4l-emmc-verify=1 ', ''),
        'emmc-block-3-root')
    assert not root_missing_verify[
        'root_requires_windows_verify_dma'], root_missing_verify
    assert not root_missing_verify[
        'emmc-block-3-root_diagnostic_selected'], root_missing_verify
    root_missing_dma = checks(
        root_args.replace('gta4l-emmc-dma=1', ''),
        'emmc-block-3-root')
    assert not root_missing_dma[
        'root_requires_windows_verify_dma'], root_missing_dma
    assert not root_missing_dma[
        'emmc-block-3-root_diagnostic_selected'], root_missing_dma
    root_vread = checks(root_args + ' gta4l-emmc-vread=1',
                        'emmc-block-3-root')
    assert not root_vread['root_excludes_vread'], root_vread
    assert not root_vread[
        'emmc-block-3-root_diagnostic_selected'], root_vread
    root_duplicate = checks(root_args + ' gta4l-emmc-root=1',
                           'emmc-block-3-root')
    assert not root_duplicate['at_most_one_root_token'], root_duplicate
    assert not root_duplicate[
        'emmc-block-3-root_diagnostic_selected'], root_duplicate
    root_value = checks(root_args.replace('gta4l-emmc-root=1',
                                          'gta4l-emmc-root=2'),
                        'emmc-block-3-root')
    assert not root_value['root_value_one'], root_value
    assert not root_value[
        'emmc-block-3-root_diagnostic_selected'], root_value
    root_bulk = checks(root_args + ' gta4l-emmc-bulk=1',
                       'emmc-block-3-root')
    assert not root_bulk['root_no_other_modifier'], root_bulk
    assert not root_bulk[
        'emmc-block-3-root_diagnostic_selected'], root_bulk
    root_no_block = checks(
        'gta4l-emmc-windows=1 gta4l-emmc-verify=1 gta4l-emmc-dma=1 '
        'gta4l-emmc-root=1', 'emmc-block-3-root')
    assert not root_no_block['exactly_one_diagnostic_argument'], \
        root_no_block
    assert not root_no_block[
        'emmc-block-3-root_diagnostic_selected'], root_no_block
    root_on_windows = checks(root_args, 'emmc-block-3-windows')
    assert not root_on_windows[
        'emmc-block-3-windows_diagnostic_selected'], root_on_windows
    root_data = checks(root_args, 'emmc-block-3-root-data')
    assert all(root_data.values()), root_data
    root_data_rd = checks(root_args + ' rd=md0',
                          'emmc-block-3-root-data')
    assert not root_data_rd[
        'emmc-block-3-root-data_no_ramdisk_override'], root_data_rd
    empty = checks('')
    assert not empty['exactly_one_diagnostic_argument']
    assert not empty['unixnu_toml_has_xnu_args']
    print('PASS diagnostic family and block-token contract cases')


def test_s5v_launchd_policy(base):
    dbr = base / 'seed-s5v.dbr'
    dbr.write_bytes(b'fake S5v packed seed')
    module = load_builder(FAKE_CHECKER)
    policy_path = module.WATCHDOG_POLICY_PATH
    tree_path = module.WATCHDOG_POLICY_TREE_PATH
    policy = {
        'path': policy_path,
        'plist': module.S5V_POLICY,
        'uid': 0, 'gid': 0, 'mode': '0644',
        'bytes': len(module.S5V_POLICY_BYTES),
        'sha256': module.S5V_POLICY_SHA256,
        'tree_added': [], 'tree_removed': [],
        'tree_changed': [tree_path],
        'variant': module.S5V_VARIANT,
        'builder_report_sha256': '0' * 64,
    }
    seed = {
        'bytes': 67108864, 'sha256': 'a' * 64,
        'volume_uuid': 'A3168F05-0F99-42FE-AA9F-F0276C1AFBB1',
        'source_regular_files': module.S5T_SEED_REGULAR_FILES,
        'source_regular_bytes': module.S5T_SEED_REGULAR_BYTES,
        'output_regular_files': module.S5T_SEED_REGULAR_FILES,
        'output_regular_bytes': module.S5V_SEED_REGULAR_BYTES,
        'os_inputs_modified': False,
        'parent': {
            'raw_sha256': module.S5T_SEED_RAW_SHA256,
            'dbr_sha256': module.S5T_SEED_DBR_SHA256,
            'policy_sha256': module.WATCHDOG_POLICY_SHA256,
        },
        'launchd_disabled': policy,
    }
    report = {
        'variant': module.S5V_VARIANT,
        'source_raw_sha256': module.S5T_SEED_RAW_SHA256,
        'source_raw_logical_bytes': 67108864,
        'source_dbr_sha256': module.S5T_SEED_DBR_SHA256,
        'source_policy': {
            'path': policy_path, 'plist': module.WATCHDOG_POLICY,
            'uid': 0, 'gid': 0, 'mode': '0644',
            'bytes': len(module.WATCHDOG_POLICY_BYTES),
            'sha256': module.WATCHDOG_POLICY_SHA256,
        },
        'output_raw_sha256': 'a' * 64,
        'output_raw_logical_bytes': 67108864,
        'output_dbr_sha256': hashlib.sha256(dbr.read_bytes()).hexdigest(),
        'apfs_container_bytes': 67108864,
        'volume_uuid': seed['volume_uuid'],
        'output_regular_files': module.S5T_SEED_REGULAR_FILES,
        'output_regular_bytes': module.S5V_SEED_REGULAR_BYTES,
        'tree_added': [], 'tree_removed': [], 'tree_changed': [tree_path],
        'policy': {key: value for key, value in policy.items()
                   if key not in ('tree_added', 'tree_removed',
                                  'tree_changed', 'variant',
                                  'builder_report_sha256')},
        'policy_bytes_sha256': module.S5V_POLICY_SHA256,
        'mounted_with_owners': True,
    }
    module.check_launchd_watchdog_policy(seed, report, '0' * 64, dbr,
                                         's5v')
    print('PASS S5v seed accepts exactly the root-owned three-label policy')

    extra = json.loads(json.dumps(seed))
    extra['launchd_disabled']['plist']['com.apple.bluetoothd'] = True
    try:
        module.check_launchd_watchdog_policy(extra, report, '0' * 64, dbr,
                                             's5v')
    except SystemExit as error:
        assert 'plist' in str(error), error
    else:
        raise AssertionError('an extra launchd label was accepted')
    changed = json.loads(json.dumps(report))
    changed['tree_changed'] = [tree_path, '/db/extra']
    try:
        module.check_launchd_watchdog_policy(seed, changed, '0' * 64, dbr,
                                             's5v')
    except SystemExit as error:
        assert 'change only' in str(error), error
    else:
        raise AssertionError('an extra S5v tree change was accepted')
    wrong_parent = json.loads(json.dumps(seed))
    wrong_parent['parent']['raw_sha256'] = 'b' * 64
    try:
        module.check_launchd_watchdog_policy(wrong_parent, report, '0' * 64,
                                             dbr, 's5v')
    except SystemExit as error:
        assert 'parent provenance' in str(error), error
    else:
        raise AssertionError('a wrong S5v parent was accepted')
    print('PASS S5v seed refuses an extra label, an extra tree change and '
          'a wrong parent')


def test_s5n_growth_policy(base):
    module = load_builder(FAKE_CHECKER)
    dbr = base / 'owner-data-64.dbr'
    dbr.write_bytes(struct.pack('<8sIIQQ', b'DBRDISK1', 1, 4096,
                                67108864, 0))
    policy_bytes = plistlib.dumps({'com.apple.watchdogd': True},
                                  fmt=plistlib.FMT_BINARY)
    policy_sha = hashlib.sha256(policy_bytes).hexdigest()
    policy = {
        'path': '/private/var/db/com.apple.xpc.launchd/disabled.plist',
        'plist': {'com.apple.watchdogd': True},
        'uid': 0, 'gid': 0, 'mode': '0644',
        'bytes': len(policy_bytes), 'sha256': policy_sha,
        'tree_added': ['/db/com.apple.xpc.launchd/disabled.plist'],
        'tree_removed': [], 'tree_changed': [],
        'builder_report_sha256': '0' * 64,
    }
    seed = {
        'bytes': 67108864, 'sha256': 'a' * 64,
        'source_regular_files': module.S5N_SEED_REGULAR_FILES,
        'source_regular_bytes': module.S5N_SEED_REGULAR_BYTES,
        'os_inputs_modified': False,
        'growth': {
            'source_raw_sha256': module.S5N_SEED_RAW_SHA256,
            'pre_policy_raw_sha256': module.BASE_SEED_RAW_SHA256,
            'target_logical_bytes': 67108864,
            'apfs_container_bytes': 67108864,
            'volume_uuid_preserved': True,
            'tree_added': [], 'tree_removed': [], 'tree_changed': [],
        },
        'launchd_disabled': policy,
    }
    report = {
        'source_raw_sha256': module.S5N_SEED_RAW_SHA256,
        'pre_policy_raw_sha256': module.BASE_SEED_RAW_SHA256,
        'pre_policy_tree_delta': {
            'added': ['/db/com.apple.xpc.launchd/disabled.plist'],
            'removed': [], 'changed': [],
        },
        'output_raw_sha256': 'a' * 64,
        'output_raw_logical_bytes': 67108864,
        'output_dbr_sha256': hashlib.sha256(dbr.read_bytes()).hexdigest(),
        'source_regular_files': module.S5N_SEED_REGULAR_FILES,
        'source_regular_bytes': module.S5N_SEED_REGULAR_BYTES,
        'tree_added': [], 'tree_removed': [], 'tree_changed': [],
        'policy': {key: value for key, value in policy.items()
                   if key not in ('tree_added', 'tree_removed',
                                  'tree_changed',
                                  'builder_report_sha256')},
        'policy_bytes_sha256': policy_sha,
        'run_as_uid': 501,
        'mounted_with_owners': True,
    }
    module.check_launchd_watchdog_policy(seed, report, '0' * 64, dbr,
                                         's5n-growth')
    print('PASS S5n-grown seed accepts the unchanged watchdogd policy')

    changed = json.loads(json.dumps(report))
    changed['tree_added'] = ['/evil']
    try:
        module.check_launchd_watchdog_policy(seed, changed, '0' * 64, dbr,
                                             's5n-growth')
    except SystemExit as error:
        assert 'preserve the whole file tree' in str(error), error
    else:
        raise AssertionError('a changed growth tree was accepted')
    missing = json.loads(json.dumps(report))
    missing['pre_policy_tree_delta']['added'] = []
    try:
        module.check_launchd_watchdog_policy(seed, missing, '0' * 64, dbr,
                                             's5n-growth')
    except SystemExit as error:
        assert 'historical delta' in str(error), error
    else:
        raise AssertionError('missing historical policy delta accepted')
    no_uuid = json.loads(json.dumps(seed))
    no_uuid['growth']['volume_uuid_preserved'] = False
    try:
        module.check_launchd_watchdog_policy(no_uuid, report, '0' * 64,
                                             dbr, 's5n-growth')
    except SystemExit as error:
        assert 'volume UUID' in str(error), error
    else:
        raise AssertionError('lost volume UUID accepted')
    print('PASS S5n-grown seed refuses a changed tree, missing '
          'pre-policy delta and lost UUID')


def test_tree_restoration(base):
    for mode in ('success', 'build-failure', 'checker-failure', 'keep',
                 'restore-failure'):
        case = base / mode
        case.mkdir()
        unixnu, uefi, device, kernel, data, trust, checker = make_tree(case)
        os.environ['FAKE_UNIXNU_RECORD'] = str(case / 'argv.json')
        os.environ['FAKE_UNIXNU_BOARD'] = str(case / 'board.json')
        if mode == 'build-failure':
            (device / 'fail-build').touch()
        if mode == 'checker-failure':
            checker.write_text('import sys; sys.exit(9)\n')
        if mode == 'restore-failure':
            (device / 'fail-restore').touch()
        module = load_builder(checker)
        argv = [*common_arguments(unixnu, uefi, device, data, trust),
                '--kernel', str(kernel), '--output', str(case / 'payload.img'),
                '--manifest', str(case / 'manifest.json')]
        if mode == 'keep':
            argv.append('--keep-workdir')
        failed = False
        with contextlib.redirect_stderr(io.StringIO()):
            try:
                run(module, argv)
            except (SystemExit, subprocess.CalledProcessError):
                failed = True
        assert failed == (mode.endswith('failure')), mode
        payload_args = json.loads((case / 'argv.json').read_text())
        temporary = Path(payload_args[payload_args.index('-D') + 1]).parent
        tree = unixnu / 'out/gta4l/test-profile/gta4l/tree'
        for name, source in (('kits/gta4l', 'package'),
                             ('patches/xnu', 'patches/xnu'),
                             ('.cache/firmware', '.cache/firmware')):
            link = tree / name
            assert link.exists(), (mode, name, 'dangling link')
            expected = temporary / device.name if mode == 'restore-failure' else device
            assert link.resolve() == (expected / source).resolve(), (mode, name)
        assert temporary.exists() == (mode in ('keep', 'restore-failure')), mode
        if temporary.exists():
            # This directory belongs exclusively to this fixture.
            shutil.rmtree(temporary)
    print('PASS tree restored on success/build/checker failure and keep; '
          'restore failure returns error and retains temporary sources')


def test_temporary_link_guard(base):
    unixnu, uefi, device, _kernel, _data, _trust, checker = make_tree(base)
    # A falsely successful tree command must not permit deleting live sources.
    (unixnu / 'unixnu').write_text('pass\n')
    tree = unixnu / 'out/gta4l/test-profile/gta4l/tree'
    tree.mkdir(parents=True)
    workdir = base / 'temporary'
    workdir.mkdir()
    (tree / 'leftover').symlink_to(workdir / 'missing-source')
    module = load_builder(checker)
    try:
        module.restore_device_tree(unixnu, device, tree, workdir)
    except RuntimeError as error:
        assert 'temporary source link' in str(error)
    else:
        raise AssertionError('leftover temporary source link accepted')
    print('PASS falsely successful restoration with temporary link rejected')



def test_s6g_gate(tmp):
    module = load_builder(ROOT / 'scripts/check-gta4l-payload.py')
    plain_files = []
    for path, (digest, uid, gid, mode, size, state) in \
            module.S5Z23_PREFS.items():
        plain_files.append({'path': path, 'sha256': digest, 'uid': uid,
                            'gid': gid, 'mode': mode, 'bytes': size,
                            'state': state})
    plain = {
        'values': module.PLAIN_FRAMEBUFFER_VALUES,
        'files': plain_files,
        'mobile_global': {'AppleLocale': 'en_US', 'AppleLanguages': ['en'],
                          **{key: False for key in
                             module.PLAIN_FRAMEBUFFER_VALUES}},
    }
    data = {'metadata_repair': {'m': 1}, 'skip_setup': {'s': 1}}
    seed = {
        'variant': module.S6G_VARIANT,
        'sha256': module.S6G_RAW_SHA256,
        'bytes': module.S6G_LOGICAL_BYTES,
        'volume_uuid': module.DATA_VOLUME_UUID,
        'parent': {'raw_sha256': module.S5Z23_RAW_SHA256,
                   'dbr_sha256': module.S5Z23_DBR_SHA256,
                   'policy_sha256': module.S5V_POLICY_SHA256},
        'packed_metadata': {'packed': True,
                            'sha256': module.S6G_RAW_SHA256,
                            'encoded_sha256': module.S6G_DBR_SHA256,
                            'encoded_bytes': module.S6G_DBR_BYTES},
        'growth': {'source_raw_sha256': module.S5Z23_RAW_SHA256,
                   'target_logical_bytes': module.S6G_LOGICAL_BYTES,
                   'apfs_container_bytes': module.S6G_LOGICAL_BYTES,
                   'volume_uuid_preserved': True,
                   'tree_inventory_sha256': module.S5Z23_TREE_SHA256,
                   'tool_sha256': module.S6G_GROW_TOOL_SHA256},
        'metadata_repair': data['metadata_repair'],
        'skip_setup': data['skip_setup'],
        'plain_framebuffer': plain,
    }
    root = {'User ID': '0', 'Group ID': '0', 'Mode': 'drwxr-xr-x'}
    report = {
        'variant': module.S6G_VARIANT,
        'source_raw_sha256': module.S5Z23_RAW_SHA256,
        'source_dbr_sha256': module.S5Z23_DBR_SHA256,
        'source_raw_logical_bytes': module.S5Z23_LOGICAL_BYTES,
        'output_raw_sha256': module.S6G_RAW_SHA256,
        'output_dbr_sha256': module.S6G_DBR_SHA256,
        'output_dbr_bytes': module.S6G_DBR_BYTES,
        'output_raw_logical_bytes': module.S6G_LOGICAL_BYTES,
        'output_bytes': module.S6G_LOGICAL_BYTES,
        'apfs_container_bytes': module.S6G_LOGICAL_BYTES,
        'volume_uuid': module.DATA_VOLUME_UUID,
        'tree_added': [], 'tree_removed': [], 'tree_changed': [],
        'tree_inventory_before_sha256': module.S5Z23_TREE_SHA256,
        'tree_inventory_after_sha256': module.S5Z23_TREE_SHA256,
        'tree_entries': module.S5Z23_TREE_ENTRIES,
        'source_regular_files': module.S5Z23_OUTPUT_REGULAR_FILES,
        'source_regular_bytes': module.S5Z23_OUTPUT_REGULAR_BYTES,
        'output_regular_files': module.S5Z23_OUTPUT_REGULAR_FILES,
        'output_regular_bytes': module.S5Z23_OUTPUT_REGULAR_BYTES,
        'mounted_with_owners': True, 'pass': True, 'remount_verified': True,
        'fseventsd_removed': True, 'fseventsd_absent': True,
        'root': root, 'root_before': root, 'root_after': root,
        'metadata_repair': data['metadata_repair'],
        'skip_setup': data['skip_setup'],
        'plain_framebuffer': plain,
    }
    module.check_s6g_chain(seed, report, 'test')
    for key, value in (('output_dbr_bytes', 1),
                       ('tree_entries', 1),
                       ('output_regular_bytes', 1),
                       ('apfs_container_bytes', module.S5Z23_LOGICAL_BYTES)):
        broken = json.loads(json.dumps(report))
        broken[key] = value
        try:
            module.check_s6g_chain(seed, broken, 'test')
        except SystemExit:
            continue
        raise AssertionError(f'S6g accepted broken {key}')
    print('PASS S6g 6 GiB grow gate')


def test_boot_splash_options_and_out_dir(base):
    unixnu, uefi, device, kernel, data, trust, checker = make_tree(base)
    (device / 'board.toml').write_text('''\
[board]
os_profile = "test-profile"

[payload]
size_mib = 192
entry_probe_no_bars = false
kernel_args = [
    "-v",
    "serial=3",
]

[payload.adt]
packed_data_ramdisk = true
''')
    record = base / 'argv.json'
    board_record = base / 'board.json'
    custom_out = base / 'custom-out'
    output = base / 'payload.img'
    manifest = base / 'payload.manifest.json'
    old_env = {k: os.environ.get(k) for k in (
        'FAKE_UNIXNU_RECORD', 'FAKE_UNIXNU_BOARD', 'UNIXNU_OUT')}
    os.environ['FAKE_UNIXNU_RECORD'] = str(record)
    os.environ['FAKE_UNIXNU_BOARD'] = str(board_record)
    os.environ['UNIXNU_OUT'] = str(custom_out)
    try:
        module = load_builder(checker)
        code = run(module, [
            *common_arguments(unixnu, uefi, device, data, trust),
            '--kernel', str(kernel),
            '--quiet-boot',
            '--no-entry-bars',
            '--output', str(output),
            '--manifest', str(manifest),
        ])
    finally:
        for k, v in old_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
    assert code == 0
    transformed = tomllib.loads(board_record.read_text())
    assert transformed['payload']['entry_probe_no_bars'] is True
    assert '-v' not in transformed['payload']['kernel_args']
    assert 'serial=3' in transformed['payload']['kernel_args']
    data_manifest = json.loads(manifest.read_text())
    assert data_manifest['quiet_boot'] is True
    assert data_manifest['no_entry_bars'] is True
    assert not (unixnu / 'out').exists()
    tree = custom_out / 'gta4l/test-profile/gta4l/tree'
    assert (tree / 'kits/gta4l').resolve() == (device / 'package').resolve()
    print('PASS quiet-boot, no-entry-bars, and UNIXNU_OUT restoration')


def main():
    tests = (test_explicit_kernel, test_default_kernel, test_missing_kernel,
             test_board_argument_strip,
             test_boot_splash_options_and_out_dir,
             test_emmc_probe_4, test_emmc_probe_5, test_emmc_probe_6,
             test_emmc_probe_7, test_emmc_probe_8, test_emmc_probe_9,
             test_emmc_probe_10, test_emmc_probe_11, test_emmc_probe_12,
             test_emmc_probe_13, test_emmc_probe_14, test_emmc_probe_15,
             test_emmc_probe_16, test_emmc_block_1, test_emmc_block_3,
             test_emmc_block_1_partobs, test_emmc_block_3_partobs,
             test_emmc_block_1_partcmp, test_emmc_block_3_partcmp,
             test_emmc_block_1_partread, test_emmc_block_3_partread,
             test_emmc_block_1_deblock, test_emmc_block_3_deblock,
             test_emmc_block_1_breakup, test_emmc_block_3_breakup,
             test_emmc_block_1_sweep, test_emmc_block_3_sweep,
             test_emmc_block_3_consume, test_emmc_block_3_width4,
             test_emmc_block_3_widthhold, test_emmc_block_3_widthpub,
             test_emmc_block_3_speed, test_emmc_block_3_bulk,
             test_emmc_block_3_windows, test_emmc_block_3_vread,
             test_emmc_block_3_root,
             test_emmc_block_3_root_rejects_data_ramdisk,
             test_emmc_block_3_root_data,
             test_emmc_block_3_root_data_rejects_raw,
             test_emmc_block_3_root_data_launchd_policy,
             test_s5v_launchd_policy,
             test_s5n_growth_policy,
             test_s6g_gate,
             test_emmc_block_3_live,
             test_partobs_rejects_early_panic_fixture,
             test_partcmp_rejects_early_panic_fixture,
             test_partread_rejects_early_panic_fixture,
             test_deblock_rejects_early_panic_fixture,
             test_breakup_rejects_early_panic_fixture,
             test_sweep_rejects_early_panic_fixture,
             test_consume_rejects_early_panic_fixture,
             test_width4_rejects_early_panic_fixture,
             test_widthhold_rejects_early_panic_fixture,
             test_widthpub_rejects_early_panic_fixture,
             test_speed_rejects_early_panic_fixture,
             test_bulk_rejects_early_panic_fixture,
             test_live_rejects_early_panic_fixture,
             test_partobs_rejects_missing_fixture_manifest,
             test_fixture_manifest_hold_mismatch,
             test_diagnostic_contract, test_tree_restoration,
             test_temporary_link_guard)
    for test in tests:
        with tempfile.TemporaryDirectory(prefix='gta4l-payload-test-') as tmp:
            test(Path(tmp))
    print('PASS gta4l diagnostic payload builder tests')
    return 0


if __name__ == '__main__':
    sys.exit(main())
