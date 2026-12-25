#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static and host tests for the gta4l Rung U1 USB bring-up.

Stage bits on gta4l-usb: 1 read-only audit, 2 GCC/BCR/QUSB2 PHY init,
4 QSCRATCH/DWC3 HS device start. The native stack is on by default; the
mask argument overrides it and 0 disables it. Auto-return is diagnostic only
(gta4l-usb-return=SECONDS). No PMIC write; the PMI632 check is an observer
read and gates the PHY reset on APSD done and the VBUS override on USBIN
plug + APSD done.
"""
import argparse
import json
import re
import shutil
import subprocess
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'package'
HEADER = PACKAGE / 'Gta4lUsbCore.h'
CORE = PACKAGE / 'Gta4lUsbCore.c'
MAIN = PACKAGE / 'Gta4lUsb.c'
BUILD = ROOT / 'scripts' / 'build-gta4l-usb.py'
TEST_C = ROOT / 'scripts' / 'test-gta4l-usb-core.c'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-usb.patch'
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


def body(code, signature):
    start = code.index(signature)
    return code[start:code.index('\n}\n', start)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [HEADER, CORE, MAIN, BUILD, TEST_C, PATCH, BOARD, DEFCONFIG,
             DEFCONFIG17, DEFAULTS, *SERIES18, *SERIES17]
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

    assert '#define GTA4L_USB_ARG "gta4l-usb"' in header
    assert '#define GTA4L_USB_STAGE_AUDIT 0x1u' in header
    assert '#define GTA4L_USB_STAGE_PHY 0x2u' in header
    assert '#define GTA4L_USB_STAGE_DWC3 0x4u' in header
    assert '#define GTA4L_USB_STAGE_ENUM 0x8u' in header
    assert '#define GTA4L_USB_STAGE_NATIVE 0x10u' in header
    assert '#define GTA4L_USB_STAGE_ALL 0x1fu' in header
    assert 'gta4l_usb_qusb2_tune2' in header and 'gta4l_usb_dsts_is_hs' in header
    assert 'gta4l_usb_gadget_start' in header and 'struct gta4l_usb_bus' in header
    assert '#include "Gta4lUsbCore.h"' in core and 'IOKit' not in core
    assert 'panic(' not in core
    assert '0x0fu' in core and 'correction < -10' in core
    assert 'GTA4L_USB_VENDOR_ID 0x1209u' in header
    assert 'GTA4L_USB_PRODUCT_ID 0x0001u' in header
    for needle in ('"gta4l-u2"', '"gta4l CDC ACM"', 'usb32_device_desc',
                   'usb32_config_desc', 'usb32_line_coding', 'usb32_dep_cmd',
                   'usb32_arm_setup', 'usb32_arm_data_in', 'usb32_arm_data_out',
                   'usb32_arm_status', 'usb32_stall_restart', 'usb32_inspect_setup',
                   'usb32_event_word', 'USB32_DEPCMD_SETEPCONFIG',
                   'USB32_DEPCMD_SETTRANSFRESOURCE', 'USB32_TRB_CTRL_CHN',
                   'USB32_TRB_STATUS_SETUP_PENDING', 'USB32_TRBCTL_NORMAL', 'USB32_TRB_CTRL_LST', 'USB32_TRB_BULK_OUT',
                   'USB32_TRB_BULK_IN', 'bulk out armed', 'usb32_bulk_on',
                   'usb32_bulk_off', 'reset bulk off', 'tty line state',
                   'USB32_DEPCMD_ENDTRANSFER', 'usb32_end_transfer',
                   'end bulk out', 'end bulk in', 'out_rsc', 'in_rsc',
                   'USB32_EP_BULK_OUT 2u', 'USB32_EP_BULK_IN 3u',
                   'USB32_EP_INTR_IN 5u', 'usb32_arm_bulk_out',
                   'usb32_send_bulk_in', 'usb32_feed_line',
                   'command reboot.recovery', 'command ping', 'pong\\n',
                   'reboot_requested'):
        assert needle in core, needle

    assert 'PE_parse_boot_argn(GTA4L_USB_ARG, &mask, sizeof(mask))' in code
    assert 'mask &= (int)GTA4L_USB_STAGE_ALL' in code
    assert 'IOSleep(8000)' in code and 'gta4l_log_flush_now' in code
    assert 'gta4l-usb-return' in code and 'usb_return_thread' in code
    assert 'unsigned return_seconds = 0;' in code
    assert 'return_seconds = 180u;' not in code, 'auto-return must stay opt-in'
    assert 'int mask = (int)GTA4L_USB_STAGE_ALL;' in code
    assert 'panic(' not in code
    # Stage gating in the thread.
    thread = body(code, 'usb_thread(void *arg, wait_result_t wait_result)\n{')
    for needle in ('if (mask & GTA4L_USB_STAGE_AUDIT)',
                   'usb_audit();',
                   'if (mask & GTA4L_USB_STAGE_PHY)',
                   'phy_ok = usb_stage_gcc_phy();',
                   'if (mask & GTA4L_USB_STAGE_NATIVE)',
                   'gta4l_usb_native_start();',
                   'if (mask & GTA4L_USB_STAGE_DWC3)',
                   'usb_stage_dwc3(mask);'):
        assert needle in thread, needle
    # Audit is read-only apart from the SPMI observer read command word.
    audit = body(code, 'usb_audit(void)\n{')
    assert 'usb_write32' not in audit and 'usb_rmw' not in audit
    spmi_r = body(code, 'usb_spmi_read8(struct usb_spmi *s, uint32_t ppid, uint32_t offset)\n{')
    assert spmi_r.count('usb_write32(') == 1
    assert 'USB_SPMI_OBS_CMD' in spmi_r and 'command' in spmi_r
    for bad in ('usb_spmi_write', 'USB_PMI632_CHG', 'SPMI_CMD_WRITE', '0x088f',
                '0x003d3000', '3d3000', '0x0c12565c', 'reboot_kernel',
                'PE_halt_restart', 'misc', 'p46'):
        assert bad not in code, bad
    # PMI632 gates: APSD done before resets; USBIN plug + APSD done for VBUS.
    assert 'USB_PMI632_APSD_DONE' in code and 'USB_PMI632_USBIN_PLUGIN' in code
    assert 'phy abort apsd-busy' in main_c
    assert 'vbus_ok = pmi_ok &&' in code
    assert 'dwc3 vbus=%d' in main_c
    # GCC/QUSB2/DWC3 registers pinned to the documented board values.
    for needle in ('USB_GCC_BASE 0x01400000u', 'USB_GCC_GDSC 0x0001a004u',
                   'USB_GCC_BCR_USB30 0x0001a000u',
                   'USB_GCC_BCR_QUSB2 0x0001c000u',
                   'USB_GCC_BCR_AHB2PHY 0x0001d000u',
                   'USB_GCC_AHB2PHY_USB_CFG 0x0001d008u',
                   'USB_QUSB2_BASE 0x01613000u', 'USB_EUD_BASE 0x01612000u',
                   'USB_TCSR_CLAMP_BASE 0x003cb000u', 'USB_TCSR_CLAMP_OFF 0x250u',
                   'USB_EFUSE_BASE 0x01b40000u', 'USB_EFUSE_TUNE2_OFF 0x258u',
                   'USB_DWC3_BASE 0x04e00000u', 'USB_DWC3_GSNPSID 0xc120u',
                   'USB_QSCRATCH_BASE 0x04ef8800u',
                   'USB_SMMU_STREAM_SID 0x120u',
                   'USB_QSCRATCH_GENERAL_CFG 0x08u',
                   'USB_SCRATCH_HS_PHY_CTRL 0x10u',
                   'USB_SCRATCH_SS_PHY_CTRL 0x30u',
                   'USB_QUSB2_PORT_POWERDOWN 0xb4u',
                   '0xf8u', '0x30u', '0x81u', '0xc7u', '0x79u', '0x21u',
                   '0x14u', '0x80u', '0x9fu', '0x00u',
                   'USB_QUSB2_DISABLE', 'USB_QUSB2_ENABLE'):
        assert needle in code, needle
    seq = body(code, 'usb_qusb2_init_seq[] = {')
    assert seq.count('USB_QUSB2_') >= 11 and seq.count('},') >= 11
    phy = body(code, 'usb_stage_gcc_phy(void)\n{')
    for needle in ('APSD_DONE', 'USB_PMI632_USBIN_PLUGIN', 'usb_branch_enable',
                   'usb_bcr_reset', 'USB_GCC_BCR_AHB2PHY', 'USB_GCC_BCR_USB30',
                   'USB_GCC_BCR_QUSB2', 'USB_TCSR_CLAMP_OFF',
                   'usb_qusb2_init_seq', 'gta4l_usb_qusb2_tune2',
                   'USB_QUSB2_PLL_LOCK', 'phy done'):
        assert needle in phy, needle
    assert 'GTA4L_USB_STAGE_ENUM' in code and 'gta4l_usb_gadget_poll' in code
    assert 'FlushPoC_DcacheRegion' in code and 'usb_bus_flush' in code
    assert 'usb_gadget_prepare' in main_c and 'enum poll done' in main_c
    assert 'GTA4L_USB_DATA_SIZE' in code and 'usb.gadget.reboot_requested' in code
    assert 'gta4l_reset_recovery()' in code and 'enum command reboot.recovery' in code
    assert 'gta4l_usb_gadget_init(&usb.gadget' in main_c
    dwc3 = body(code, 'usb_stage_dwc3(unsigned int mask)\n{')
    for needle in ('USB_QSCRATCH_GENERAL_CFG', 'PIPE_UTMI_CLK_SEL',
                   'PIPE3_PHYSTATUS_SW', 'PIPE_UTMI_CLK_DIS', 'vbus_ok',
                   'IOMallocContiguous', 'USB_DWC3_DCTL_CSFTRST',
                   'USB_DWC3_GUSB2PHYCFG', 'USB_DWC3_GCTL_PRTCAP_DEVICE',
                   'USB_DWC3_GEVNTADRLO', 'USB_DWC3_DCFG',
                   'USB_DWC3_DCTL_RUN_STOP', 'gta4l_usb_dsts_is_hs',
                   'dwc3 done hs=', 'usb_dump_smmu_banks',
                   'usb_dump_smmu_fault(1u)', 'dwc3 evcnt=%08x',
                   'dwc3 ev0=%08x %08x %08x %08x', 'GTA4L_USB_STAGE_ENUM',
                   'usb_gadget_prepare', 'gta4l_usb_gadget_poll',
                   'enum poll start', 'enum poll done'):
        assert needle in dwc3, needle
    # Only usb_write32 stores; allowlist every call site.
    raw = re.findall(r'\*\(volatile uint32_t \*\)\([^;]+\)\s*=\s*([^;]+);', code)
    assert len(raw) == 1 and 'value' in raw[0], raw
    assert not re.search(r'\bwrite[lq]\s*\(', code), 'arbitrary MMIO write'
    writes = re.findall(r'usb_write32\(([^;]+)\)\s*;', code)
    allowed = (
        'USB_SPMI_OBS_CMD', 'base, offset, value', 'before | 1u',
        'offset, 1u', 'offset, 0u', 'USB_TCSR_CLAMP_OFF',
        'USB_QUSB2_PORT_POWERDOWN', 'usb_qusb2_init_seq[i]',
        'USB_QUSB2_PORT_TUNE2', 'USB_QUSB2_PLL_TEST',
        'USB_DWC3_GEVNTADRLO', 'USB_DWC3_GEVNTADRHI', 'USB_DWC3_GEVNTSIZ',
        'USB_DWC3_GEVNTCOUNT', 'USB_DWC3_DCTL', 'usb.dwc3, offset, value',
    )
    assert len(writes) >= 14, writes
    for call in writes:
        assert any(a in call for a in allowed), f'unlisted store: {call}'
    assert not re.search(r'usb_write32\([^)]*USB_DWC3_DCFG', code), 'DCFG via rmw'
    assert not re.search(r'usb_write32\([^;]*USB_SMMU', code), 'SMMU must stay read-only'
    for needle in ('dwc3 smmu bank%u cbar=%08x sctlr=%08x tcr=%08x',
                   'dwc3 smmu gfsr=%08x gfsynr=%08x/%08x/%08x',
                   'dwc3 smmu cb%u fsr=%08x fsynr0=%08x far=%08x%08x'):
        assert needle in code, needle
    assert not re.search(r'usb_write32\([^)]*USB_GCC_GDSC', code), 'no GDSC write'

    build = BUILD.read_text()
    assert 'Gta4lUsbCore.c' in build and 'Gta4lUsb.c' in build
    assert 'libGta4lUsb.a' in build and 'ar' in build
    board = tomllib.loads(BOARD.read_text())
    archives18 = board['os_overrides']['ipados-18.7.12-22H390']['kernel']['archives']
    archives17 = board['kernel']['archives']
    assert 'build-gta4l-usb.py' in archives18
    assert 'build-gta4l-usb-device.py' in archives18
    assert 'build-gta4l-usb.py' in archives17
    assert 'build-gta4l-usb-device.py' in archives17
    device_cpp = (PACKAGE / 'Gta4lUsbDevice.cpp').read_text()
    assert 'IOTimerEventSource::timerEventSource' in device_cpp
    assert 'kIOTimerEventSourceOptionsPriorityWorkLoop' in device_cpp
    assert 'IOTimerEventSource' in device_cpp and 'u4_timer_action' in device_cpp
    for retired in ('DebugLevel', 'u4_mux_dump', 'u4_log_hex'):
        assert retired not in device_cpp, retired
    device_build = (ROOT / 'scripts' / 'build-gta4l-usb-device.py').read_text()
    fixture = json.loads((ROOT / 'scripts' / 'usb-device-22H390.json').read_text())
    assert len(fixture['slots']) == 235
    assert fixture['vtable'] == '0xfffffff006e8c2e0'
    assert fixture['bindings']['startStack'] == '0xfffffff0061856ac'
    fixture17 = json.loads((ROOT / 'scripts' / 'usb-device-21H461.json').read_text())
    assert len(fixture17['slots']) == 234
    assert fixture17['vtable'] == '0xfffffff006e81da0'
    assert fixture17['instance_size'] == '0x228'
    assert fixture17['bindings']['startStack'] == '0xfffffff006181428'
    assert fixture17['slots'][221] == fixture17['bindings']['startStack']
    assert fixture17['slots'][224] == fixture17['bindings']['handlePlatformInterest']
    assert fixture['slots'][222] == fixture['bindings']['startStack']
    assert fixture['slots'][225] == fixture['bindings']['handlePlatformInterest']
    assert "vtable = int(fixture['vtable'], 16) + slide" in device_build
    assert '{vtable - 16:#x}' in device_build and 'slots[0] - 16' not in device_build
    assert 'handlePlatformInterest' in device_build and 'handlePlatformInterest' in device_cpp
    assert 'GTA4L_USB_ABI_21H461' in device_build and 'GTA4L_USB_ABI_21H461' in device_cpp
    for needle in ('configuration-string', 'standardBringup', 'gta4l-usb-stack',
                   'vendor-id', '0x5acu', 'product-id', '0x12abu',
                   'product-string', 'iPad', 'manufacturer-string',
                   'Apple Inc.', 'gta4l_usbdev_publish',
                   'gta4l_osk_lookup', 'OSRuntimeInitializeCPP',
                   'com.apple.driver.usb.AppleUSBCommon',
                   'com.apple.iokit.IOUSBDeviceFamily',
                   'com.apple.driver.AppleUSBDeviceMux'):
        assert needle in device_cpp, needle
    assert 'if (!gta4lUsbKextInit(\"com.apple.iokit.IOUSBDeviceFamily\"))' in device_cpp
    assert device_cpp.index('gta4lUsbKextInit') < device_cpp.index('OSMetaClass::preModLoad')
    handler = body(device_cpp, 'Gta4lUsbDevice::handlePlatformInterest(void *refCon, uint32_t messageType,\n    IOService *provider, void *argument, uint64_t argSize)\n{')
    assert 'return kIOReturnSuccess;' in handler and 'opaque205' not in handler
    assert 'build/gta4l-usb/libGta4lUsb.a' in DEFCONFIG.read_text()
    assert 'build/gta4l-usb-device/libGta4lUsbDevice.a' in DEFCONFIG.read_text()
    assert 'build/gta4l-usb/libGta4lUsb.a' in DEFCONFIG17.read_text()
    assert 'build/gta4l-usb-device/libGta4lUsbDevice.a' in DEFCONFIG17.read_text()
    defaults = [line.split('#', 1)[0].strip()
                for line in DEFAULTS.read_text().splitlines()]
    assert not any(x.startswith('gta4l-usb') for x in defaults), 'USB defaults live in code'
    cmd17 = board['payload']['kernel_args']
    assert 'gta4l-usb=31' in cmd17 and 'gta4l-usb-stack=1' in cmd17
    assert len(' '.join(cmd17)) <= 1000
    device_cpp = (ROOT / 'package' / 'Gta4lUsbDevice.cpp').read_text()
    assert 'unsigned delay = 150;' in device_cpp
    assert 'unsigned stack_enabled = 1;' in device_cpp
    for series in SERIES18:
        text = series.read_text()
        assert 'gta4l-usb.patch' in text, series.name
        lines = [l for l in text.splitlines() if l.strip() and not l.startswith('#')]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert (lines[-1].endswith('gta4l-usb.patch') or
                (lines[-1].endswith('gta4l-wifi-probe.patch') and
                 lines[-2].endswith('gta4l-usb.patch')) or
                (lines[-1].endswith('gta4l-wifi-network-family.patch') and
                 lines[-2].endswith('gta4l-wifi-probe.patch') and
                 lines[-3].endswith('gta4l-usb.patch'))
        ), f'{series.name}: usb patch must precede the Wi-Fi probe patch'
    for series in SERIES17:
        lines = [l for l in series.read_text().splitlines()
                 if l.strip() and not l.startswith('#')]
        # The G1 GPU probe hook may follow the Wi-Fi tail.
        lines = [l for l in lines if not l.endswith('gta4l-gpu-probe.patch')]
        assert 'gta4l-union-statfs-fsid.patch' in lines, series.name
        assert 'gta4l-options-nvram.patch' in lines, series.name
        assert 'device:patches/xnu-10063/gta4l-reset.patch' in lines, series.name
        assert 'device:patches/xnu-10063/gta4l-usb.patch' in lines, series.name
        assert lines[-5:] == [
            'device:patches/xnu-10063/gta4l-usb.patch',
            'device:patches/xnu/gta4l-wifi-probe.patch',
            'device:patches/xnu-10063/gta4l-wifi-supplicant-mount.patch',
            'device:patches/xnu-10063/gta4l-interface-namer.patch',
            'device:patches/xnu-10063/gta4l-wifi-network-family.patch',
        ], series.name
    patch = PATCH.read_text()
    assert 'gta4l_usb_start();' in patch and 'bsd_init.c' in patch
    patch17 = (ROOT / 'patches' / 'xnu-10063' / 'gta4l-usb.patch').read_text()
    assert 'gta4l_usb_start();' in patch17 and 'bsd_init.c' in patch17

    compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    assert compiler, 'host C compiler required for the USB core test'
    with tempfile.TemporaryDirectory(prefix='gta4l-usb-') as tmp:
        exe = Path(tmp) / 'test-gta4l-usb-core'
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-I', str(PACKAGE), str(TEST_C), str(CORE),
                        '-o', str(exe)], check=True)
        result = subprocess.run([str(exe)], check=True, text=True,
                                stdout=subprocess.PIPE)
        assert result.stdout.startswith('PASS gta4l usb core')

    print('PASS gta4l U2 USB: read-only audit, PMI-gated PHY, DWC3 HS start, '
          'EP0 CDC-ACM enumeration (1209:0001), bulk ping/reboot.recovery, '
          'opt-in gta4l-usb, and 17/18 wiring with 22H390/21H461 fixtures')


if __name__ == '__main__':
    main()
