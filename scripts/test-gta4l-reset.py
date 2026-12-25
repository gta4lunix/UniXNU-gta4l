#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static and host tests for the gta4l Rung R1 recovery reboot.

The button sequence is Volume-Up tap, Volume-Down tap, then hold Power
(3 s; Power alone has no PMIC S2 reset enabled). Only the allowlisted PON
SOFT_RB_SPARE byte (EE0-owned APID, GEN2), the IMEM recovery cookie and
PSCI SYSTEM_RESET may be written; the trigger defaults on in code and
gta4l-r1=0 opts out.
"""
import argparse
import re
import shutil
import subprocess
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'package'
HEADER = PACKAGE / 'Gta4lResetCore.h'
CORE = PACKAGE / 'Gta4lResetCore.c'
MAIN = PACKAGE / 'Gta4lReset.c'
HANDOFF_H = PACKAGE / 'Gta4lHandoffAudit.h'
HANDOFF_C = PACKAGE / 'Gta4lHandoffAudit.c'
BUILD = ROOT / 'scripts' / 'build-gta4l-reset.py'
TEST_C = ROOT / 'scripts' / 'test-gta4l-reset-core.c'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-reset.patch'
OPTIONS_PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-options-nvram.patch'
SERIES18 = [ROOT / 'patches' / 'xnu' / 'series-18',
            ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = [ROOT / 'patches' / 'xnu' / 'series']
BOARD = ROOT / 'board.toml'
DEFCONFIG = ROOT / 'configs' / 'gta4l_18_defconfig'
DEFCONFIG17 = ROOT / 'configs' / 'gta4l_defconfig'
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [HEADER, CORE, MAIN, HANDOFF_H, HANDOFF_C, BUILD, TEST_C, PATCH,
             OPTIONS_PATCH, BOARD, DEFCONFIG, DEFCONFIG17, DEFAULTS,
             *SERIES18, *SERIES17]
    for path in paths:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return

    header = HEADER.read_text()
    core = CORE.read_text()
    main_c = MAIN.read_text()
    code = strip_comments(main_c)

    assert '#define GTA4L_RESET_ARG "gta4l-r1"' in header
    assert '#define GTA4L_RESET_HOLD_NS 3000000000ull' in header
    assert '#define GTA4L_RESET_IMEM_RECOVERY 0x77665502u' in header
    assert '#define GTA4L_RESET_IMEM_RESTART_OFF 0x65cu' in header
    assert '#define GTA4L_RESET_PON_REASON_RECOVERY 0x01u' in header
    assert 'struct gta4l_reset_sm' in header and 'gta4l_reset_step' in header
    assert 'gta4l_reset_pon_spare' in header
    assert '#include "Gta4lResetCore.h"' in core and 'IOKit' not in core
    assert 'panic(' not in core
    assert 'GTA4L_RESET_HOLD_NS' in core and 'GTA4L_RESET_WINDOW_NS' in core
    assert '0x7fu' in core and '0x01u' in core

    assert '#include <sys/reboot.h>' in main_c
    assert '#include "Gta4lHandoffAudit.h"' in main_c
    assert '#include "Gta4lResetCore.h"' in main_c
    assert 'gta4l_log_flush_now' in main_c and 'panic(' not in main_c
    assert 'PE_halt_restart' in main_c
    assert '__atomic_compare_exchange_n(&PE_halt_restart' in code
    assert '__ATOMIC_ACQ_REL' in code and '__ATOMIC_ACQUIRE' in code
    assert 'static void r1_thread(void *, wait_result_t) __attribute__((noreturn));' in code
    assert 'reboot_kernel(RB_AUTOBOOT | RB_QUICK, "recovery")' in code
    assert 'proc_shutdown' not in code
    assert 'GTA4L_RESET_ARG' in code and 'PE_parse_boot_argn(GTA4L_RESET_ARG' in code
    assert '__atomic_store_n(&r1_armed, 1, __ATOMIC_RELEASE)' in code
    assert '__atomic_load_n(&r1_armed, __ATOMIC_ACQUIRE)' in code
    assert 'int\ngta4l_reset_recovery(void)' in code and 'gta4l_reset_recovery' in header
    assert 'int\ngta4l_reset_recovery_pending(void)' in code
    assert 'gta4l_reset_recovery_pending' in header
    assert 'PEReadNVRAMProperty' in code and '"auto-boot"' in code
    assert 'r1_auto_boot_off_seen' in code and 'r1_auto_boot_off()' in code
    assert "'f'" in code and "'a'" in code and "'l'" in code and "'s'" in code and "'e'" in code
    assert 'r1_ready' in code
    assert 'smc #0' in code
    assert 'RST_PSCI_SYSTEM_RESET' in code and 'RST_PSCI_SYSTEM_OFF' in code
    # PON allowlist: only the PON PPID, EE0-owned APID, GEN2 subtype and spare.
    assert 'RST_SPMI_PON_PPID 0x008u' in code
    assert 'RST_SPMI_PON_SPARE 0x8fu' in code
    assert 'RST_SPMI_PON_SUBTYPE_GEN2 0x04u' in code
    assert 'offset != RST_SPMI_PON_SPARE' in code
    assert 'owner == 0u' in code
    assert 'RST_SPMI_OWNERSHIP + 4u * apid' in code
    assert 'RST_SPMI_CHNLS_BASE 0x01e00000u' in code
    assert 'RST_SPMI_CHNLS_STRIDE 0x10000u' in code
    assert 'r1_spmi_read8(s, RST_SPMI_PON_SUBTYPE)' in code
    assert 'want = (int)gta4l_reset_pon_spare(' in code
    assert 'rb == want' in code
    assert 'imem_rb == GTA4L_RESET_IMEM_RECOVERY' in code
    # Refuse anything outside the approved R1 write set.
    for bad in ('0x003d3000', '3d3000', 'TCSR', 'tcsr', 'misc', 'BCB',
                '0x0c12501c', '0x5au', '0x5bu', 'PS_HOLD',
                'RST_IMEM_RESTART_OFF +', 'dload', 'eMMC', 'emmc'):
        assert bad not in code, bad
    # Only the approved stores exist: observer read command word, PON
    # WDATA0, PON write command word and the IMEM recovery cookie (normal
    # R1 path plus the panic-context path).
    stores = re.findall(r'r1_write32\(([^;]+)\)\s*;', code)
    assert len(stores) == 5, f'expected 5 r1_write32 stores, found {len(stores)}: {stores}'
    assert 's->obs_ch, RST_SPMI_OBS_CMD, command' in stores[0], stores[0]
    assert 's->wr_ch, RST_SPMI_WDATA0, value & 0xffu' in stores[1], stores[1]
    assert 's->wr_ch, RST_SPMI_OBS_CMD, command' in stores[2], stores[2]
    for imem in (stores[3], stores[4]):
        assert 'r1.imem' in imem and 'GTA4L_RESET_IMEM_RESTART_OFF' in imem
        assert 'GTA4L_RESET_IMEM_RECOVERY' in imem
    assert 'void\ngta4l_panic_recovery(void)' in code
    pb = code[code.index('gta4l_panic_recovery(void)\n{'):]
    pb = pb[:pb.index('\n}\n')]
    assert 'r1_ready' in pb and 'RST_SPMI_PON_SPARE' in pb
    assert 'GTA4L_RESET_PON_REASON_RECOVERY' in pb
    assert 'GTA4L_RESET_IMEM_RECOVERY' in pb and 'RST_PSCI_SYSTEM_RESET' in pb
    for bad in ('kprintf(', 'gta4l_log_flush_now', 'reboot_kernel', 'IOSleep',
                'IODelay'):
        assert bad not in pb, bad
    raw = re.findall(r'\*\(volatile uint32_t \*\)\([^;]+\)\s*=\s*([^;]+);', code)
    assert len(raw) == 1 and 'value' in raw[0], raw
    assert not re.search(r'\bwrite[lq]\s*\(', code), 'arbitrary MMIO write'
    hs = code.index('r1_halt_restart(unsigned int type)\n{')
    hbody = code[hs:code.index('\n}\n', hs)]
    assert 'if (armed)' in hbody
    assert hbody.index('if (armed)') < hbody.index('r1_spmi_write8(&r1')
    assert hbody.index('if (armed)') < hbody.index('r1_write32(r1.imem')
    assert hbody.index('r1_spmi_write8(&r1') < hbody.index('r1_write32(r1.imem')
    assert hbody.index('rc == 0 && rb == want') < hbody.index('r1_write32(r1.imem')
    assert hbody.index('imem_rb == GTA4L_RESET_IMEM_RECOVERY') < hbody.index('GTA4L-R1 reset recovery=')
    start_fn = code.index('gta4l_reset_start(void)\n{')
    sbody = code[start_fn:]
    assert sbody.index('PE_parse_boot_argn(GTA4L_RESET_ARG') < sbody.index('__atomic_compare_exchange_n(&PE_halt_restart')

    # Shared 17/18 button code stays untouched; read its exported HID mask.
    assert 'gta4l_buttons_pressed_mask' not in HANDOFF_H.read_text()
    assert 'gta4l_buttons_pressed_mask' not in HANDOFF_C.read_text()
    assert 'gta4l-r1' not in HANDOFF_C.read_text()
    assert 'uint32_t hid = gta4l_buttons_state[2];' in code
    assert 'GTA4L_BUTTONS_HID_POWER' in code and 'GTA4L_BUTTONS_HID_VOLDOWN' in code
    assert 'GTA4L_BUTTONS_HID_VOLUP' in code
    assert 'gta4l_buttons_start' not in code and 'gta4l_buttons_pressed_mask' not in code

    build = BUILD.read_text()
    assert 'Gta4lResetCore.c' in build and 'Gta4lReset.c' in build
    assert 'libGta4lReset.a' in build and 'ar' in build

    board = tomllib.loads(BOARD.read_text())
    archives18 = board['os_overrides']['ipados-18.7.12-22H390']['kernel']['archives']
    assert 'build-gta4l-reset.py' in archives18
    assert 'build-gta4l-reset.py' in board['kernel']['archives']
    defconfig = DEFCONFIG.read_text()
    assert 'build/gta4l-reset/libGta4lReset.a' in defconfig
    assert 'build/gta4l-reset/libGta4lReset.a' in DEFCONFIG17.read_text()
    cmd17 = board['payload']['kernel_args']
    assert 'gta4l-r1=1' in cmd17 and 'gta4l-usb=31' in cmd17
    assert len(' '.join(cmd17)) <= 1000
    defaults = [line.split('#', 1)[0].strip()
                for line in DEFAULTS.read_text().splitlines()]
    assert not any(x.startswith('gta4l-r1') for x in defaults), 'gta4l-r1 defaults on in code'
    assert 'int enabled = 1;' in main_c
    cmd18 = board['os_overrides']['ipados-18.7.12-22H390']['payload']['kernel_args']
    assert not any(x.startswith(('gta4l-r1', 'gta4l-usb')) for x in cmd18)
    for series in SERIES18:
        text = series.read_text()
        assert 'gta4l-reset.patch' in text, series.name
        idx = [i for i, l in enumerate(text.splitlines()) if 'gta4l-reset.patch' in l][0]
        lines = [l for l in text.splitlines() if l.strip() and not l.startswith('#')]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert 'device:patches/xnu/gta4l-reset.patch' in lines
        if 'device:patches/xnu/gta4l-usb.patch' in lines:
            assert lines.index('device:patches/xnu/gta4l-reset.patch') < lines.index('device:patches/xnu/gta4l-usb.patch')
            assert (lines[-1].endswith('gta4l-usb.patch') or
                    (lines[-1].endswith('gta4l-wifi-probe.patch') and
                     lines[-2].endswith('gta4l-usb.patch')) or
                    (lines[-1].endswith('gta4l-wifi-network-family.patch') and
                     lines[-2].endswith('gta4l-wifi-probe.patch') and
                     lines[-3].endswith('gta4l-usb.patch')))
        else:
            assert lines[-1].endswith('gta4l-reset.patch')
    for series in SERIES17:
        lines = [l for l in series.read_text().splitlines()
                 if l.strip() and not l.startswith('#')]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert 'gta4l-options-nvram.patch' in lines, series.name
        assert 'device:patches/xnu-10063/gta4l-reset.patch' in lines, series.name
        assert 'device:patches/xnu-10063/gta4l-usb.patch' in lines, series.name
        assert lines.index('gta4l-options-nvram.patch') < lines.index(
            'device:patches/xnu-10063/gta4l-reset.patch')
        assert lines.index('device:patches/xnu-10063/gta4l-reset.patch') < lines.index(
            'device:patches/xnu-10063/gta4l-usb.patch')
    patch17 = (ROOT / 'patches' / 'xnu-10063' / 'gta4l-reset.patch').read_text()
    assert 'gta4l_reset_start();' in patch17 and 'kern_shutdown.c' in patch17
    assert 'gta4l_reset_recovery_pending' in patch17 and 'howto |= RB_QUICK;' in patch17
    patch = PATCH.read_text()
    assert 'gta4l_reset_start();' in patch
    assert 'bsd_init.c' in patch
    assert 'kern_shutdown.c' in patch
    assert 'gta4l_reset_recovery_pending' in patch and 'howto |= RB_QUICK;' in patch
    options_patch = OPTIONS_PATCH.read_text()
    assert 'IOPlatformExpert.cpp' in options_patch
    assert 'options' in options_patch and 'return NULL;' in options_patch
    for series in SERIES18:
        lines = [l for l in series.read_text().splitlines()
                 if l.strip() and not l.startswith('#')]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert 'device:patches/xnu/gta4l-options-nvram.patch' in lines, series.name
        assert (lines.index('device:patches/xnu/gta4l-options-nvram.patch') <
                lines.index('device:patches/xnu/gta4l-reset.patch')), series.name
    print('PASS gta4l reset: R1 button/EnterRecovery, PON+IMEM+PSCI, RB_QUICK, 17/18 wiring')

    compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    assert compiler, 'host C compiler required for the reset core test'
    with tempfile.TemporaryDirectory(prefix='gta4l-reset-') as tmp:
        exe = Path(tmp) / 'test-gta4l-reset-core'
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-I', str(PACKAGE), str(TEST_C), str(CORE),
                        '-o', str(exe)], check=True)
        result = subprocess.run([str(exe)], check=True, text=True,
                                stdout=subprocess.PIPE)
        assert result.stdout.startswith('PASS gta4l reset core')

    print('PASS gta4l R1 recovery reboot: button sequence, PON/IMEM/PSCI allowlist, '
          'EnterRecovery auto-boot, default-on gta4l-r1 opt-out and 17/18 wiring')


if __name__ == '__main__':
    main()
