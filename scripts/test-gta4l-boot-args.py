#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the gta4l 18.7.12 built-in boot-argument defaults.

The 18.7.12 command line is capped at 1,000 bytes by DarwinBoot/XNU's
1,024-byte CommandLine ABI. Board-stable system routing lives in
configs/gta4l_18_bootargs and is compiled into the kernel; the XNU patch
makes PE_parse_boot_argn fall back to it only when a key is absent from
the command line. Confirmed gta4l hardware services default on in their
drivers, so boot arguments are reserved for system policy and
diagnostic/logging controls. This gate pins:

  - the defaults file (valid names, unique keys, no dash flags, exact
    shared system routing, no confirmed hardware enable keys);
  - the short 18 command line and its disjointness from the defaults;
  - the effective argument set, command-line precedence and the
    1,024-byte buffer budget with the live panel suffix;
  - the hardcoded default-on hardware services and their opt-outs;
  - the archive, defconfig force-load, patch series entries and XNU patch;
  - the unchanged 17.7.11 command line and diagnostic budget.

With --effective PAYLOAD_JSON it instead sizes the boot-time line for the
kernel_args a built payload actually carries: the configured line, the
longest supported panel token and every missing default. It fails above
1,022 bytes. Gta4lBootArgs.c silently skips a default that does not fit
in 1,023 (losing offline-mobile-graphics-load=1 this way stopped two
diagnostic boots), and NativeMetal's kern.bootargs readers fail at 1,023.

No kernel, image or device is touched.
"""
import argparse
import re
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'board.toml'
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'
DEFCONFIG = ROOT / 'configs' / 'gta4l_18_defconfig'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-builtin-bootargs.patch'
SERIES = [ROOT / 'patches' / 'xnu' / 'series-18',
          ROOT / 'patches' / 'xnu' / 'series-18-core']
SOURCE = ROOT / 'package' / 'Gta4lBootArgs.c'
BUILD = ROOT / 'scripts' / 'build-gta4l-boot-args.py'

DEAD = {'fb-base', 'fb-width', 'fb-height', 'fb-stride', 'panel-rot'}
SHARED_DEFAULTS = {
    'disable-watchdogd': '1',
    'disable-jobs': ('com.apple.locationd,com.apple.identityservicesd,'
                     'com.apple.fairplayd.A2'),
    'armcpu-timer-intid': '19',
    'sheng-smp': '1',
    'armcpu-self-ipi': '1',
    'armcpu-spi-ipi': '1',
    'armcpu-spi-ipi-base': '536',
    'staged-apps': '1',
    'dk': '0',
    'offline-mobile-graphics-load': '1',
}
HARDWARE_KEYS = {
    'sheng-pmgr', 'offline-key-events', 'aks', 'aks-sls',
    'gta4l-cpufreq', 'gta4l-emmc-ddr52', 'gta4l-emmc-block',
    'gta4l-emmc-windows', 'gta4l-emmc-verify', 'gta4l-emmc-dma',
    'gta4l-emmc-root', 'gta4l-backlight', 'gta4l-panel-power',
    'gta4l-touch', 'gta4l-touch-hid', 'gta4l-touch-poll',
    'gta4l-touch-reset', 'gta4l-touch-spimode', 'sheng-touch-hid',
    'gta4l-legacy-display', 'offline-legacy-phase', 'offline-legacy-gop',
    'offline-legacy-unit-scale', 'offline-legacy-pm',
    'offline-legacy-validate', 'offline-legacy-transfer',
    'offline-legacy-cpu-present', 'offline-legacy-register',
    'sheng-vsync', 'sheng-vsync-fixed', 'gta4l-buttons-hid',
    'gta4l-chg-persist', 'gta4l-battery', 'gta4l-usb',
    'gta4l-usb-stack', 'gta4l-usb-delay', 'gta4l-r1',
}


def defaults_list():
    args = []
    for number, line in enumerate(DEFAULTS.read_text().splitlines(), 1):
        text = line.split('#', 1)[0].strip()
        if not text:
            continue
        if not re.fullmatch(r'[A-Za-z0-9_.\-]+(=[A-Za-z0-9_.,/\-:=]+)?', text):
            raise ValueError(f'{DEFAULTS}:{number}: bad argument {text}')
        if text.startswith('-'):
            raise ValueError(f'{DEFAULTS}:{number}: dash flag {text}')
        if '=' not in text:
            raise ValueError(f'{DEFAULTS}:{number}: needs key=value {text}')
        args.append(text)
    return args


LONGEST_PANEL = 'gta4l-touch-nt-panel=hx83102e_tianma_tianma_al'
# The kernel keeps 1,023 bytes plus the NUL, but NativeMetal's
# sysctlbyname("kern.bootargs") readers pass 1,023 bytes for the line and its
# NUL, so at 1,023 bytes they get ENOMEM and all their options read as unset.
NATIVE_METAL_LIMIT = 1022


def merge(command_line, defaults, limit=1024):
    """Replay gta4l_boot_args_effective: (line, dropped defaults)."""
    line = command_line[:limit - 1]
    dropped = []
    for arg in defaults:
        key = arg.partition('=')[0]
        if key in {a.partition('=')[0] for a in line.split()}:
            continue
        if len(line) + 1 + len(arg) < limit:
            line += ' ' + arg
        else:
            dropped.append(arg)
    return line, dropped


def check_effective(report):
    import json
    args = json.loads(Path(report).read_text())['kernel_args']
    configured = args if isinstance(args, str) else ' '.join(args)
    command_line = configured + ' ' + LONGEST_PANEL
    keys = {a.partition('=')[0] for a in command_line.split()}
    needed = len(command_line) + sum(
        1 + len(d) for d in defaults_list() if d.partition('=')[0] not in keys)
    line, dropped = merge(command_line, defaults_list())
    print(f'boot args effective: configured {len(configured)} B, with the '
          f'longest panel token and every default {needed} B, limit '
          f'{NATIVE_METAL_LIMIT} B, headroom {NATIVE_METAL_LIMIT - needed} B')
    if needed > NATIVE_METAL_LIMIT:
        raise SystemExit(
            f'boot-args budget failed: {needed} B > {NATIVE_METAL_LIMIT} B '
            f'(kernel drops {" ".join(dropped) or "nothing yet"}, panel token '
            f'{"intact" if LONGEST_PANEL in line else "truncated"}); shorten the '
            'configured line')


def lookup(pairs, key):
    """XNU boot-arg lookup: exact key name, first list wins."""
    for pair in pairs:
        name, _, value = pair.partition('=')
        if name == key:
            return value if '=' in pair else '1'
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    parser.add_argument('--effective', type=Path, metavar='PAYLOAD_JSON',
                        help='check the kernel_args of a built payload report')
    args = parser.parse_args()
    if args.effective:
        check_effective(args.effective)
        return
    paths = [BOARD, DEFAULTS, DEFCONFIG, PATCH, SOURCE, BUILD, *SERIES]
    for path in paths:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    bad = []
    board = tomllib.loads(BOARD.read_text())
    cmdline = board['os_overrides']['ipados-18.7.12-22H390']['payload']['kernel_args']
    defaults = defaults_list()
    keys = [arg.partition('=')[0] for arg in defaults]
    if len(set(keys)) != len(keys):
        bad.append('duplicate default keys')
    default_map = {arg.partition('=')[0]: arg.partition('=')[2] for arg in defaults}
    if default_map != SHARED_DEFAULTS:
        bad.append('unexpected 18 defaults: ' + ' '.join(defaults))
    if set(keys) & HARDWARE_KEYS:
        bad.append('confirmed hardware key still in defaults: ' +
                   ', '.join(sorted(set(keys) & HARDWARE_KEYS)))
    cmd_keys = [arg.partition('=')[0] for arg in cmdline]
    if len(set(cmd_keys)) != len(cmd_keys):
        bad.append('duplicate command-line keys')
    overlap = set(keys) & set(cmd_keys)
    if overlap:
        bad.append('default duplicates command line: ' + ', '.join(sorted(overlap)))
    if set(cmd_keys) & DEAD or set(keys) & DEAD:
        bad.append('dead framebuffer argument still present')
    if any(key in ('gta4l-log', 'gta4l-data-persist', 'gta4l-boot-logo')
           for key in keys):
        bad.append('gta4l-log/gta4l-data-persist/gta4l-boot-logo must stay on the command line')
    if cmd_keys != ['serial', 'gta4l-boot-logo', 'cpus', 'gta4l-data-persist',
                    'gta4l-key-fixture', 'debug', 'keepsym', '-no_corpses']:
        bad.append('unexpected 18 command line: ' + ' '.join(cmdline))
    if set(cmd_keys) & HARDWARE_KEYS:
        bad.append('confirmed hardware key still on 18 command line: ' +
                   ', '.join(sorted(set(cmd_keys) & HARDWARE_KEYS)))
    effective = cmdline + defaults
    for key, value in SHARED_DEFAULTS.items():
        if lookup(effective, key) != value:
            bad.append(f'effective {key}={value} missing')
    # Precedence: command-line value wins over the default.
    override = ['sheng-smp=0'] + defaults
    if lookup(override, 'sheng-smp') != '0':
        bad.append('command line does not override default')
    if lookup(override, 'disable-watchdogd') != '1':
        bad.append('unrelated default changed by override')
    # Exact key names: touch does not match touch-hid and vice versa.
    if lookup(['gta4l-touch=0'], 'gta4l-touch-hid') is not None:
        bad.append('prefix collision')
    if lookup(defaults, 'disable-jobs') != SHARED_DEFAULTS['disable-jobs']:
        bad.append('comma value not preserved')
    if len(' '.join(effective)) > 1000:
        bad.append('effective arguments exceed 1000 bytes')
    # A diagnostic payload adds only logging/probe controls. UniXNU also
    # appends the live panel token at boot, so budget the longest supported
    # suffix and keep the full effective line below the hard 1,024-byte
    # GTA4L_BOOT_LINE_LENGTH buffer so trailing defaults are never truncated.
    diagnostics = ['gta4l-log=1', 'gta4l-buttons-log=1',
                   'gta4l-handoff-audit=1', 'gta4l-usb-return=600']
    live_panel = 'gta4l-touch-nt-panel=hx83102e_tianma_tianma_al'
    payload_cmd = [a for a in diagnostics
                   if a.partition('=')[0] not in set(cmd_keys)] + cmdline + [live_panel]
    payload_keys = {a.partition('=')[0] for a in payload_cmd}
    payload_effective = payload_cmd + [
        d for d in defaults if d.partition('=')[0] not in payload_keys]
    source_text = SOURCE.read_text()
    match = re.search(r'#define\s+GTA4L_BOOT_LINE_LENGTH\s+(\d+)u?', source_text)
    if not match:
        bad.append('Gta4lBootArgs.c lacks GTA4L_BOOT_LINE_LENGTH')
        line_limit = 0
    else:
        line_limit = int(match.group(1))
        if line_limit != 1024:
            bad.append(f'GTA4L_BOOT_LINE_LENGTH is {line_limit}, must stay 1024')
        if len(' '.join(payload_effective)) >= line_limit:
            bad.append(
                f'diagnostic effective arguments {len(" ".join(payload_effective))} B '
                f'exceed GTA4L_BOOT_LINE_LENGTH {line_limit}')
    if any(key in HARDWARE_KEYS for key in payload_keys):
        bad.append('diagnostic payload still carries hardware enable keys')
    for key in ('gta4l-log', 'gta4l-buttons-log', 'gta4l-boot-logo'):
        if lookup(payload_effective, key) != '1':
            bad.append(f'diagnostic effective {key}=1 missing')

    # Confirmed hardware services default on in code (boot args drive only
    # diagnostics/logging or explicit opt-out overrides).
    code_checks = {
        'package/Gta4lHandoffAudit.c': [
            'int enabled = 1;', 'int backlight = 1;', 'gta4l_buttons_log',
            'GTA4L_BUTTONS_LOG_ARG'],
        'package/Gta4lBattery.c': [
            'int enabled = 1;', 'int persist = 1;', 'persist = 1;'],
        'package/Gta4lHimaxTouch.c': [
            'int value = 1;',
            'gta4l_touch_hid = (parsed && (value == 0)) ? 0u : 1u;',
            'gta4l_touch_poll = (parsed && (value == 0)) ? 0u : 1u;',
            'gta4l_touch_reset_gpio = (parsed && (value == 0)) ? 0u : 1u;'],
        'package/Gta4lHidProbe.cpp': [
            'unsigned touch = 1;', 'gta4l_buttons_logging()'],
        'package/NativeHidInput.cpp': [
            'unsigned touch=1;', 'touchEnabled=(touch==1);',
            'gta4l_buttons_logging()'],
        'package/Gta4lEmmcBlock.cpp': [
            'blockTokens = 1;',
            'value = GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED;',
            'uint32_t ddr52 = 2u;'],
        'package/Gta4lUsb.c': [
            'int mask = (int)GTA4L_USB_STAGE_ALL;',
            'unsigned return_seconds = 0;',
            'u4_wanted = u4_stack != 0;'],
        'package/Gta4lUsbDevice.cpp': [
            'unsigned delay = 150;', 'unsigned stack_enabled = 1;'],
        'package/Gta4lReset.c': ['int enabled = 1;'],
        'package/ShengPlatformPower.cpp': ['unsigned mode = 2;'],
        'package/Gta4lKeyStoreProbe.cpp': [
            'unsigned value = 1;', 'unsigned value = 3;',
            'unsigned enabled = 1, state = 1, original = 0;',
            'gta4l-key-fixture', 'fixture_mode = fixture == 1;'],
        'patches/xnu-11417/gta4l-s5z35-cpufreq.patch': [
            'uint32_t mode = 1;', '(mode == 0U)'],
        'patches/xnu/gta4l-s5z35-cpufreq.patch': [
            'uint32_t mode = 1;', '(mode == 0U)'],
        'patches/xnu-11417/gta4l-legacy-display-probe.patch': [
            'int gta4l_display = 1;'],
        'scripts/build-gta4l-legacy-display-22H390.py': [
            'unsigned enabled = 1;', 'unsigned phase = 4;',
            'unsigned optValidate = 1, optTransfer = 1, optRetire = 0, optCpuPresent = 1;',
            'unsigned optVsyncHz = 60, optVsyncFixed = 1;',
            'static uint32_t panelPower = 1;',
            'PE_parse_boot_argn("gta4l-zoom", &zoom'],
    }
    for relative, needles in code_checks.items():
        path = ROOT / relative
        if not path.is_file():
            bad.append(f'missing helper-default source: {relative}')
            continue
        text = path.read_text()
        for needle in needles:
            if needle not in text:
                bad.append(f'{relative} lost default-on marker: {needle}')
    if 'return_seconds = 180u;' in (ROOT / 'package' / 'Gta4lUsb.c').read_text():
        bad.append('gta4l-usb auto-return must stay a diagnostic opt-in')
    if 'int persist = 0;' in (ROOT / 'package' / 'Gta4lBattery.c').read_text():
        bad.append('charger persistence regressed to default off')
    if 'tokens = 0;' in (ROOT / 'package' / 'Gta4lHimaxTouch.c').read_text()[:3000]:
        bad.append('Himax touch regressed to default off')

    cmd17 = board['payload']['kernel_args']
    if len(' '.join(cmd17)) > 1000:
        bad.append('17 command line exceeds 1000 bytes')
    diagnostic17 = ' '.join(cmd17 + ['gta4l-log=1'])
    if len(diagnostic17) >= 1024:
        bad.append(f'17 diagnostic arguments {len(diagnostic17)} B exceed 1024')
    keys17 = [arg.partition('=')[0] for arg in cmd17]
    if len(set(keys17)) != len(keys17):
        bad.append('duplicate 17 command-line keys')
    if any(key in DEAD for key in keys17):
        bad.append('17 command line still has a dead framebuffer argument')
    for key, value in {
        'gta4l-cpufreq': '1', 'aks-sls': '3', 'cpus': '8',
        'gta4l-data-persist': '3', 'gta4l-usb': '31',
        'gta4l-usb-stack': '1', 'gta4l-usb-delay': '150',
        'gta4l-usb-return': '600', 'gta4l-r1': '1',
        'gta4l-chg-persist': '1',
        'gta4l-touch': '1', 'gta4l-touch-hid': '1', 'dk': '0',
        'offline-legacy-gop': '1', 'sheng-vsync': '60',
    }.items():
        if lookup(cmd17, key) != value:
            bad.append(f'17 {key}={value} missing')
    if lookup(cmd17, 'disable-jobs') != SHARED_DEFAULTS['disable-jobs']:
        bad.append('17 disable-jobs missing or changed')
    archives = board['os_overrides']['ipados-18.7.12-22H390']['kernel']['archives']
    if 'build-gta4l-boot-args.py' not in archives:
        bad.append('archive missing from 18 archives')
    if 'build-gta4l-boot-args.py' in board['kernel']['archives']:
        bad.append('archive must not enter the 17 kernel')
    if 'libGta4lBootArgs.a' not in DEFCONFIG.read_text():
        bad.append('force-load missing from gta4l_18_defconfig')
    if 'libGta4lBootArgs.a' in (ROOT / 'configs' / 'gta4l_defconfig').read_text():
        bad.append('force-load must not enter the 17 defconfig')
    for series in SERIES:
        if 'gta4l-builtin-bootargs.patch' not in series.read_text():
            bad.append(f'{series.name} lacks the patch')
    patch = PATCH.read_text()
    for needle in ('gta4l_boot_args_effective', 'pexpert/arm/pe_bootargs.c',
                   'gta4l_boot_args_log', 'bsd/kern/bsd_init.c'):
        if needle not in patch:
            bad.append(f'patch lacks {needle}')
    if 'gta4l_boot_args_effective' not in source_text:
        bad.append('source lacks gta4l_boot_args_effective')
    if 'gta4l_boot_args_has_key' not in source_text:
        bad.append('source lacks command-line key filter')
    if 'PE_parse_boot_argn_internal' in patch:
        bad.append('patch must not duplicate the parser fallback')
    if bad:
        raise SystemExit('boot-args gate failed: ' + '; '.join(bad))
    print(f'PASS gta4l 18/17 boot args: 18 cmdline {len(cmdline)} args '
          f'{len(" ".join(cmdline))} B, defaults {len(defaults)} args '
          f'{len(" ".join(defaults))} B, diagnostic {len(" ".join(payload_effective))} B '
          f'< {line_limit} B; 17 cmdline {len(cmd17)} args '
          f'{len(" ".join(cmd17))} B, diagnostic {len(diagnostic17)} B')


if __name__ == '__main__':
    main()
