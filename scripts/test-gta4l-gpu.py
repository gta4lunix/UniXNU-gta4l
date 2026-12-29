#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static and host tests for the gta4l Adreno 610 GPU G1/G2/G3 code and wiring.

Compiles package/Gta4lGpuCore.c with scripts/test-gta4l-gpu-core.c under
ASan/UBSan (clang) for the decoder, access-gate, speed-bin/OPP, SMMU, SCM
and fuzz tests; runs the actual G1 probe (package/Gta4lGpuProbe.c) against
simulated GCC/QFPROM/GPUCC/SMMU/KGSL windows to prove it makes no store
and never maps an unpowered block; runs the G2/G3 programs
(package/Gta4lGpuHw.c) against a GCC/GPUCC model that enforces the Linux
power ordering; runs the actual G2/G3 rungs (package/Gta4lGpuBringup.c)
against clock, SMMU, TrustZone and CP models; builds the GPU presentation
job (package/Gta4lGpuPresent.h) for the production geometry and checks it
word for word; and verifies the source rules, the default-on GPU
arguments with their opt-outs and the 17/18 kernel wiring. With
GTA4L_GPU_FIRMWARE_DIR set to a directory of stock files kept outside the
tree, the SQE/ZAP pins are also checked against them. No kernel, image or
device is touched.
"""
import argparse
import os
import re
import runpy
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'package' / 'Gta4lGpuCore.h'
CORE = ROOT / 'package' / 'Gta4lGpuCore.c'
PROBE = ROOT / 'package' / 'Gta4lGpuProbe.c'
WIFI_CORE = ROOT / 'package' / 'Gta4lWifiCore.c'
WIFI_HEADER = ROOT / 'package' / 'Gta4lWifiCore.h'
TEST_C = ROOT / 'scripts' / 'test-gta4l-gpu-core.c'
ADAPTER_TEST = ROOT / 'scripts' / 'test-gta4l-gpu-adapter.c'
HW_HEADER = ROOT / 'package' / 'Gta4lGpuHw.h'
HW = ROOT / 'package' / 'Gta4lGpuHw.c'
BRINGUP = ROOT / 'package' / 'Gta4lGpuBringup.c'
VENDOR = ROOT / 'package' / 'Gta4lTouchVendor.c'
HW_TEST = ROOT / 'scripts' / 'test-gta4l-gpu-hw.c'
BRINGUP_TEST = ROOT / 'scripts' / 'test-gta4l-gpu-bringup.c'
PRESENT_HEADER = ROOT / 'package' / 'Gta4lGpuPresent.h'
CS_HEADER = ROOT / 'package' / 'Gta4lGpuCs.h'
PRESENT_TEST = ROOT / 'scripts' / 'test-gta4l-gpu-present.c'
ZOOM_HEADER = ROOT / 'package' / 'Gta4lGpuZoom.h'
ZOOM_TEST = ROOT / 'scripts' / 'test-gta4l-display-zoom.c'
WORK_HEADER = ROOT / 'package' / 'Gta4lGpuWork.h'
WORK_TEST = ROOT / 'scripts' / 'test-gta4l-gpu-work.c'
PACING_TEST = ROOT / 'scripts' / 'test-gta4l-gpu-pacing.py'
NATIVE = ROOT / 'package' / 'Gta4lGpuNative.cpp'
DISPLAY = ROOT / 'scripts' / 'build-gta4l-legacy-display-22H390.py'
BUILD = ROOT / 'scripts' / 'build-gta4l-gpu.py'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-gpu-probe.patch'
AUDIT = ROOT / 'docs' / 'gpu-audit.md'
BOOT_ARGS = ROOT / 'docs' / 'boot-arguments.md'
BOARD = ROOT / 'board.toml'
PAYLOAD_CHECK = ROOT / 'scripts' / 'check-gta4l-payload.py'
DEFCONFIGS = [ROOT / 'configs' / 'gta4l_defconfig',
              ROOT / 'configs' / 'gta4l_18_defconfig']
SERIES = [ROOT / 'patches' / 'xnu' / 'series',
          ROOT / 'patches' / 'xnu' / 'series-18',
          ROOT / 'patches' / 'xnu' / 'series-18-core']
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'


def run(argv, **kwargs):
    return subprocess.run(argv, text=True, capture_output=True, **kwargs)


def check_static():
    header = HEADER.read_text()
    for needle in (
            '#define GTA4L_GPU_CHIP_ID 0x06010000u',
            '#define GTA4L_GPU_PAS_ID 13u',
            '#define GTA4L_GPU_ZAP_BASE 0x55615000u',
            '#define GTA4L_GPU_ZAP_SIZE 0x00002000u',
            '#define GTA4L_GPU_ZAP_MAINLINE_BASE 0x56115000u',
            '#define GTA4L_GPU_GMEM_BYTES 0x00021000u',
            '#define GTA4L_GPU_KGSL_BASE 0x05900000u',
            '#define GTA4L_GPU_GPUCC_BASE 0x05990000u',
            '#define GTA4L_GPU_GPUCC_SIZE 0x00009000u',
            '#define GTA4L_GPU_SMMU_BASE 0x059a0000u',
            '#define GTA4L_GPU_SMMU_SIZE 0x00010000u',
            '#define GTA4L_GPU_GCC_BASE 0x01400000u',
            '#define GTA4L_GPU_QFPROM_BASE 0x01b40000u',
            '#define GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR 0x36004u',
            '#define GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR 0x71154u',
            '#define GTA4L_GPU_CC_CX_GDSCR 0x106cu',
            '#define GTA4L_GPU_CC_CX_GDS_HW_CTRL 0x1540u',
            '#define GTA4L_GPU_CC_GX_GDSCR 0x100cu',
            '#define GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR 0x5000u',
            '#define GTA4L_GPU_QFPROM_SPEED_BYTE 0x6006u',
            '#define GTA4L_GPU_REG_RBBM_STATUS (0x0210u * 4u)',
            '#define GTA4L_GPU_REG_CP_SQE_INSTR_BASE (0x0830u * 4u)'):
        assert needle in header, needle

    probe = PROBE.read_text()
    code = re.sub(r'/\*.*?\*/', '', probe, flags=re.S)
    # Exactly one MMIO accessor, and it only loads.
    assert code.count('volatile uint32_t *') == 1, 'one MMIO accessor'
    assert re.search(r'return \*\(volatile uint32_t \*\)\(base \+ offset\);',
                     code), 'read-only accessor'
    assert not re.search(r'\*\s*\(\s*volatile[^;]*\)\s*[^;=]*=[^=]', code), \
        'MMIO store'
    assert 'write32' not in code and 'gp_write' not in code
    # Every mapping uses the unmappable allocator with the IO attribute and
    # is released on every path that obtained it.
    maps = re.findall(r'ml_io_map_unmappable\(', code)
    assert len(maps) == 5, len(maps)
    assert 'ml_io_map(' not in code
    assert len(re.findall(r'ml_io_unmap\(', code)) == 5
    assert 'GP_MAP_IO 7u' in code
    # Gates run before the corresponding window is mapped.
    for gate, base in (('gta4l_gpu_gpucc_gate(power->gcc_cfg_ahb)',
                        'GTA4L_GPU_GPUCC_BASE,'),
                       ('gta4l_gpu_smmu_gate(power)', 'GTA4L_GPU_SMMU_BASE,'),
                       ('gta4l_gpu_core_gate(power)', 'GTA4L_GPU_KGSL_BASE,')):
        assert gate in code and base in code, gate
        assert code.index(gate) < code.index(base), gate
    # No firmware, RPM, PAS state change or reset.
    for banned in ('pas_init_image', 'auth_and_reset', 'mem_setup',
                   'gta4l_emmc', 'gta4l_wifi_rpm', 'rpm_build', 'IOMalloc',
                   'psci', 'PSCI', 'reboot'):
        assert banned not in code, banned
    assert '#define GTA4L_GPU_ARG "gta4l-gpu"' in code
    assert 'gta4l_gpu_mode_supported(mode)' in code
    # The 22H390 and 21H461 kernels both export these symbols today (Wi-Fi).
    for symbol in ('ml_io_map_unmappable', 'ml_io_unmap', 'IOSleep',
                   'thread_terminate', 'gta4l_log_flush_now'):
        assert symbol in code, symbol


def check_bringup_static():
    code = re.sub(r'/\*.*?\*/', '', BRINGUP.read_text(), flags=re.S)
    # One load and one store accessor; every register access goes through
    # them or the bounded step-program callbacks.
    assert code.count('volatile uint32_t *)(base + offset)') == 2
    # Declaration, the block-window loop, the SMMU, the ZAP carveout and the
    # G3b uncached GOP readback.
    assert code.count('ml_io_map_unmappable(') == 5
    assert 'ml_io_map(' not in code
    # Windows mapped: GCC, GPUCC, KGSL, GMU wrapper (table), SMMU, ZAP.
    for window in ('GTA4L_GPU_GCC_BASE', 'GTA4L_GPU_GPUCC_BASE',
                   'GTA4L_GPU_KGSL_BASE', 'GTA4L_GPU_GMU_WRAPPER_BASE',
                   'GTA4L_GPU_SMMU_BASE', 'GTA4L_GPU_ZAP_BASE',
                   'GTA4L_GPU_GOP_BASE'):
        assert window in code, window
    # No reset, reboot, PMIC/PON/IMEM/TCSR or RPM path.
    for banned in ('psci', 'PSCI', 'reboot', 'PON', 'IMEM', 'TCSR',
                   'gta4l_wifi_rpm', 'rpm_build', 'SW_RESET_CMD'):
        assert banned not in code, banned
    # sCR0.CLIENTPD stops the rung; the rung never writes sCR0.
    assert '(scr0 & 1u) != 0u' in code
    assert 'GTA4L_GPU_SMMU_REG_SCR0,' not in code.replace(
        'gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_SCR0)', '')
    # Firmware is pinned before use.
    assert 'gta4l_wifi_firmware_verify(file, got, pin)' in code
    assert code.count('gta4l_wifi_fat_read_pinned(') == 2
    probe = PROBE.read_text()
    assert 'gta4l_gpu_bringup_run(mode);' in probe
    assert probe.index('if (mode == GTA4L_GPU_MODE_G1) {') < \
        probe.index('gta4l_gpu_bringup_run(mode);')
    hw = HW.read_text()
    for needle in ('0x0800020cu', '"a630_sqe.fw", 32264u',
                   '"a610_zap.mdt", 6860u', '"a610_zap.b02", 2096u',
                   'GTA4L_GPU_G2_GFX3D_CFG', 'gx-bcr-assert',
                   'gx-clamp-release', 'cx-gdsc-on', 'gx-gdsc-on',
                   'pll1-lock'):
        assert needle in hw or needle in HW_HEADER.read_text(), needle


def check_wiring():
    patch = PATCH.read_text()
    assert 'bsd/kern/bsd_init.c' in patch
    assert '+\textern void gta4l_gpu_probe_start(void);' in patch
    assert '+\tgta4l_gpu_probe_start();' in patch
    assert ' \tgta4l_wifi_probe_start();' in patch
    default_patch = ROOT / 'patches' / 'xnu-11417' / 'gta4l-default-gpu-addon-no-lc.patch'
    default_text = default_patch.read_text()
    assert 'uint32_t enabled = 1;' in default_text
    assert '(void)PE_parse_boot_argn("gpu-addon", &enabled, sizeof(enabled));' in default_text
    assert 'uint32_t skip = 1;' in default_text
    assert '(void)PE_parse_boot_argn("no-lc", &skip, sizeof(skip));' in default_text
    for series in SERIES:
        lines = [line.strip() for line in series.read_text().splitlines()
                 if line.strip() and not line.lstrip().startswith('#')]
        entry = 'device:patches/xnu/gta4l-gpu-probe.patch'
        assert lines.count(entry) == 1, series.name
        assert lines[-1] == entry, series.name
        assert lines.index('device:patches/xnu/gta4l-wifi-probe.patch') < \
            lines.index(entry), series.name
        if series.name.startswith('series-18'):
            assert 'device:patches/xnu-11417/gta4l-default-gpu-addon-no-lc.patch' in lines
            assert lines.index('device:patches/xnu-11417/gta4l-default-gpu-addon-no-lc.patch') < \
                lines.index('device:patches/xnu/gta4l-usb.patch')
    for defconfig in DEFCONFIGS:
        text = defconfig.read_text()
        assert text.count('{tree}/build/gta4l-gpu/libGta4lGpu.a') == 1, \
            defconfig.name
    board = BOARD.read_text()
    assert board.count('"build-gta4l-gpu.py"') == 2
    for block in re.findall(r'(?ms)^archives = \[(.*?)^\]', board):
        if '"build-gta4l-wifi.py"' in block:
            assert '"build-gta4l-gpu.py"' in block
            assert block.index('"build-gta4l-wifi.py"') < \
                block.index('"build-gta4l-gpu.py"')
    # Default on for 22H390 only (gta4l-gpu=0 opts out); the shipped
    # command line and compiled defaults stay free of the GPU token.
    probe = PROBE.read_text()
    assert '#ifndef GTA4L_GPU_DEFAULT_MODE' in probe
    assert '#define GTA4L_GPU_DEFAULT_MODE 0u' in probe
    assert 'unsigned int mode = GTA4L_GPU_DEFAULT_MODE;' in probe
    defaults = DEFAULTS.read_text()
    assert 'gta4l-gpu' not in defaults
    for path in ROOT.glob('configs/*'):
        assert 'gta4l-gpu=' not in path.read_text(), path.name
    payload = PAYLOAD_CHECK.read_text()
    for mode in (1, 2, 3, 4, 5):
        assert f"'gpu-g{mode}': 'gta4l-gpu={mode}'" in payload, mode
    build = BUILD.read_text()
    assert "'runtime_qualified': False" in build
    assert 'libGta4lGpu.a' in build
    assert "DEFINES = ['-DGTA4L_GPU_DEFAULT_MODE=6u'] if BUILD_ID == '22H390' else []" in build
    assert '*DEFINES' in build


def check_clock_policy():
    # 745 MHz is the normal default; 465 opts out and 600 stays opt-in.
    # Even an explicit thermal=0 must not disable the ceiling above 465.
    native = NATIVE.read_text()
    assert re.search(r'^uint32_t gGpuMhz = 745;$', native, flags=re.M)
    idle = native[native.index('void idleClock(void *, wait_result_t)'):]
    setup = idle[:idle.index('for (;;)')]
    assert 'if (PE_parse_boot_argn("gta4l-gpu-mhz", &mhz, sizeof mhz))' in setup
    assert 'gGpuMhz = (mhz == 465 || mhz == 600 || mhz == 745 || mhz == 820 || mhz == 900 || mhz == 950) ? mhz : 465;' in setup
    assert 'gGpuMhzAb = ab == 1 && script == 5 && gGpuMhz == 600 ? 1u : 0u;' in setup
    assert setup.index('PE_parse_boot_argn("gta4l-gpu-thermal", &gGpuThermal,') < \
        setup.index('if (gGpuMhz > 465) gGpuThermal = 1;') < setup.index('if (gGpuThermal) gTsensTm')
    assert 'if (gGpuMhz >= 745) {' in setup
    assert 'if (gGpuThermalDc > 700) gGpuThermalDc = 700;' in setup
    assert 'const bool wantHigh = gGpuMhz >= 745 && !gGpuThermalCapped;' in idle
    assert 'gGpuFastState == 1 && !gGpuMhzState && knownXo' in idle
    assert idle.index('gta4l_gpu_clock_allowed(') < idle.index('if (pll0Allowed) {')
    assert 'pll0Enable(gGpuMhz)' in idle
    assert 'const bool badSample = !valid || t < 0;' in idle
    assert 'gGpuMhz >= 745 && badSample' in idle
    assert 'else if (!badSample && gGpuThermalCapped && t <= int32_t(gGpuThermalDc) - 100)' in idle
    assert '(gGpuMhz == 600 || gGpuMhz >= 745) && gGpuMhzState == 1' in idle
    assert 'stopTest' not in idle and 'pll0Restore' not in idle
    touch = native[native.index('void touchScript'):]
    assert 'gpuMhzSelect(745u)' not in touch and 'gpuMhzSelect(465u)' not in touch


def check_present_static():
    native = NATIVE.read_text()
    assert '#include "Gta4lGpuPresent.h"' in native and '#include "Gta4lGpuCs.h"' in native
    assert 'extern "C" int gta4l_gpu_present(' in native
    assert 'PE_parse_boot_argn("gta4l-fb-gpu", &gFbGpu' in native
    assert re.search(r'^uint32_t gFbGpu = 1, gFbGpuTimeoutUs = 50000, gFbGpuAsync = 1;$', native,
                     flags=re.M), 'gta4l-fb-gpu and gta4l-fb-gpu-async default to 1'
    assert re.search(r'^uint32_t gFbVsync = 1,', native, flags=re.M)
    assert re.search(r'^uint32_t gFbWide = 2;', native, flags=re.M)
    assert re.search(r'^uint32_t gFbFlip = 1;', native, flags=re.M)
    assert 'uint32_t gIrqAffinity = 1;' in native
    assert 'uint32_t timeline = 0;' in native
    assert 'uint32_t want = 1;' in native
    assert 'uint32_t gClkMeasure = 0;' in native
    assert 'unsigned metal = 1;' in native
    assert 'PE_parse_boot_argn("gta4l-fb-gpu-async", &gFbGpuAsync' in native
    # The job reads the scanout and surfaces only through the kernel
    # connection's imports. A synchronous job never outlives the swap it
    # serves; an asynchronous one is waited for, with the same deadline and
    # recovery check, before the next frame touches the slots.
    assert 'native_adreno_kernel_import(' in native
    assert native.count('p.dead = true;   // it may still write') == 2
    locked = native[native.index('int presentLocked('):]
    locked = locked[:locked.index('\n}\n')]
    assert locked.index('presentRetire()') < locked.index('presentSurface(source'), 'retire before the slots'
    display = DISPLAY.read_text()
    assert 'PE_parse_boot_argn("gta4l-fb-gpu", &optFbGpu' in display
    assert 'unsigned optFbGpu = 1;' in display
    kick = display[display.index('::kickOnce()'):]
    kick = kick[:kick.index('\n}\n')]
    assert kick.index('gta4l_gpu_swap_wait();') < \
        kick.index('gta4l_gpu_present(memory'), 'swap wait before the job'
    for path in ROOT.glob('configs/*'):
        assert 'gta4l-fb-gpu' not in path.read_text(), path.name
    # gta4l-dpu-vsync and gta4l-fb-flip-async default to 1 on both sides
    # (=0 opts out); the asynchronous swap is tried before the synchronous
    # wait, and the vsync handler clears the MDP status before it acts on it.
    assert re.search(r'^uint32_t gFbFlipAsync = 1;', native, flags=re.M)
    assert re.search(r'^uint32_t gDpuVsync = 1;', native, flags=re.M)
    assert 'unsigned optFlipAsync = 1;' in display
    assert 'unsigned optDpuVsync = 1;' in display
    assert kick.index('gta4l_gpu_flip_async(memory') < kick.index('gta4l_gpu_swap_wait();')
    irq = native[native.index('void dpuIrq(void *)'):]
    irq = irq[:irq.index('\n}\n')]
    assert irq.index('dpuWr(kMdpIntrClear, status)') < irq.index('flipAsyncVsync(us)')
    for path in ROOT.glob('configs/*'):
        text = path.read_text()
        assert 'gta4l-dpu-vsync' not in text and 'gta4l-fb-flip-async' not in text, path.name
    # gta4l-fb-damage and gta4l-fb-flip default to 1 (=0 opts out); the
    # rectangles are set before either GPU call, and the check reads the
    # copy-back target before the copy-back writes it.
    assert 'unsigned optFbDamage = 1, optFbDamageLog = 0, optFbDamageCheck = 0, optFbDamageFull = 0, optFbFlip = 1;' in display
    assert 'if (optFbDamage && optFbGpu) gta4l_gpu_present_rects(' in display
    assert kick.index('gta4l_gpu_present_rects(') < kick.index('gta4l_gpu_flip_async(memory')
    assert kick.index('damageCheckRun(') < kick.index('gta4l_gpu_present(memory')
    assert 'volatile uint32_t gPresentRect[2][4], gPresentCuts;' in native
    for path in ROOT.glob('configs/*'):
        assert 'gta4l-fb-damage' not in path.read_text(), path.name
    # Async display verification, copy-back race fixes, exact producer fence,
    # fail-closed fences and per-surface damage history default on (explicit
    # =0 opts out) and stay ordered safely.
    assert re.search(r'^uint32_t gFbFlipBackWait = 2;', native, flags=re.M)
    assert re.search(r'^uint32_t gFbFlipExactFence = 1;', native, flags=re.M)
    assert 'PE_parse_boot_argn("gta4l-fb-flip-back-wait", &gFbFlipBackWait' in native
    assert 'PE_parse_boot_argn("gta4l-fb-flip-exact-fence", &gFbFlipExactFence' in native
    assert 'kPresentBackStampOffset = 0xf60' in native
    fences_done = native[native.index('bool flipAsyncFencesDone()'):]
    fences_done = fences_done[:fences_done.index('\n}\n')]
    assert 'return false;' in fences_done and 'return true;' not in fences_done, \
        'flipAsyncFencesDone must fail closed'
    async_locked = native[native.index('int flipAsyncLocked('):]
    async_locked = async_locked[:async_locked.index('\n}\n')]
    assert async_locked.index('presentRetire()') < async_locked.index('presentSurface(source'), \
        'flipAsyncLocked must retire before touching slots'
    async_finish = native[native.index('void flipAsyncFinish()'):]
    async_finish = async_finish[:async_finish.index('\n}\n')]
    assert async_finish.index('presentRetire()') < async_finish.index('a.verify(') < \
        async_finish.index('flipBackSubmit('), 'verify hook must run after retire and before copy-back'
    # The damage checker forces the back wait only when gta4l-fb-flip-back-wait is absent; 2 orders instead of waiting and
    # only behind flipBackEarly; the post-latch path drops gPresent.lock for the verify hook and the copy-back wait.
    assert 'const bool backWaitGiven = PE_parse_boot_argn("gta4l-fb-flip-back-wait"' in native
    assert 'if (!backWaitGiven && PE_parse_boot_argn("gta4l-fb-damage-check"' in native
    assert async_finish.index('flipBackSubmit(') < async_finish.index('flipBackEarly(') < \
        async_finish.index('presentRetireUnlocked();\n                    lockUs'), 'early release decided after the submit'
    verify_at = async_finish.index('a.verify(')
    assert async_finish.rindex('IOLockUnlock(p.lock);', 0, verify_at) > async_finish.rindex('presentWcMap(', 0, verify_at), \
        'the verify hook runs without gPresent.lock, after the mappings'
    assert 'IOLockLock(p.lock);' in async_finish[verify_at:verify_at + 120]
    early = native[native.index('uint32_t flipBackEarly('):]
    early = early[:early.index('\n}\n')]
    for need in ('gFbGpu != 1', 'native_adreno_both_rings_fences', 'f[2]', 'native_adreno_surface_fence(', 'ring != 0'):
        assert need in early, need
    assert early.rstrip().endswith('return 0;')
    assert 'presentResident(source, need)' in async_locked and 'overlapFence' in async_locked
    # gpu116: a hang in a later job must not count against an early-released copy-back that had already retired. The
    # interrupts settle it (ring 0's retired fence read before the recovery count), the retire skips the recovery refusal
    # only for that fence and keeps the path on, and the flip that finds it reports ok 2 (whole copies again).
    settle = native[native.index('void presentBackSettle()\n{'):]
    settle = settle[:settle.index('\n}\n')]
    assert settle.index('native_adreno_both_rings_fences(') < settle.index('native_adreno_recovery[0] != recoveries')
    assert 'f[2]' in settle and '__atomic_store_n(&gBackSettledFence, fence' in settle
    irq = native[native.index('void gpuIrq(void *)'):]
    irq = irq[:irq.index('\n}\n')]
    assert 'presentBackSettle();' in irq
    vsync = native[native.index('void flipAsyncVsync(uint64_t us)\n{'):]
    assert 'presentBackSettle();' in vsync[:vsync.index('\n}\n')]
    back_submit = native[native.index('bool flipBackSubmit('):]
    back_submit = back_submit[:back_submit.index('\n}\n')]
    assert back_submit.index('gBackWatchRec = recoveries;') < back_submit.index('&gBackWatchFence, reply.fence')
    retire_one = native[native.index('uint32_t presentRetireOne(uint64_t fence, uint32_t recoveries, bool scanJob, '
                                     'bool backStamped, bool settled, bool csBack)\n{'):]
    retire_one = retire_one[:retire_one.index('\n}\n')]
    foreign = retire_one[retire_one.index('!= recoveries && settled'):retire_one.index('} else if (native_adreno_recovery')]
    assert 'p.dead' not in foreign and 'return' not in foreign and 'gBackForeign = true;' in foreign
    assert 'presentBackSettled(fence)' in native[native.index('uint32_t presentRetireUnlocked()'):]
    assert async_finish.index('flipBackSubmit(') < async_finish.index('if (gBackForeign) {')
    assert 'ordered=%u fr=%u' in native
    # A flip still in flight after a swap timeout keeps the next swap queued, so damageRects cannot overwrite the
    # rectangle its finishAsyncFlip commits; dmg-dbg classifies failing checks by the surfaces' redraw shapes.
    assert kick.index('if (asyncMemory) return;') < kick.index('damageRects(request')
    assert 'redrawn_src=%u redrawn_dst=%u' in display and 'unreached=%u' in display
    assert 'in=%04x%016llx/%04x%016llx out=%04x%016llx' in display
    assert 'GN_LOG("metal flip post t=%u %s"' in native and 'GN_LOG("touch post loop %u %s"' in native
    assert 'extern "C" void gta4l_gpu_flip_verify_cost(uint32_t which, uint32_t us)' in native
    assert 'extern "C" void gta4l_gpu_flip_verify_cost(uint32_t which, uint32_t us);' in display
    # gta4l-fb-damage-hist=2 keeps a presented surface's missed damage; gta4l-fb-dmg-dbg is off by default.
    assert 'unsigned optDmgDbg = 0;' in display
    assert 'PE_parse_boot_argn("gta4l-fb-dmg-dbg", &optDmgDbg' in display
    assert 'if (cur && optFbDamageHist == 2) {' in display
    assert 'if (optFbDamageHist > 2) optFbDamageHist = 0;' in display
    assert 'unsigned optFbDamageHist = 2, optFbEventLog = 0, optFrameAudit = 0, optNoBack = 0;' in display
    assert 'PE_parse_boot_argn("gta4l-fb-damage-hist", &optFbDamageHist' in display
    assert 'PE_parse_boot_argn("gta4l-fb-event-log", &optFbEventLog' in display
    assert 'PE_parse_boot_argn("gta4l-frame-audit", &optFrameAudit' in display
    assert 'const bool damageGiven = PE_parse_boot_argn("gta4l-fb-damage"' in display
    assert 'if (!optFbDamage) optFbDamageHist = 0;' in display
    assert 'unsigned value = 0;' in display
    for path in ROOT.glob('configs/*'):
        text = path.read_text()
        for arg in ('gta4l-fb-flip-back-wait', 'gta4l-fb-flip-exact-fence',
                    'gta4l-fb-damage-hist', 'gta4l-fb-event-log', 'gta4l-fb-dmg-dbg',
                    'gta4l-fb-cs'):
            assert arg not in text, f'{arg} in {path.name}'
    # gpu204: gta4l-fb-cs=1 is default-off; the shader BO is optional (allocation or upload failure keeps A2D), the compute
    # job shares the flip copy-back submission/fence/retirement path, and every unsupported copy falls back to A2D.
    assert re.search(r'^uint32_t gFbCs;', native, flags=re.M)
    assert 'PE_parse_boot_argn("gta4l-fb-cs", &gFbCs' in native
    assert 'if (gFbCs > 1) gFbCs = 0;' in native
    cs_header = CS_HEADER.read_text()
    for needle in ('gta4l_cs_eligible(', 'gta4l_cs_job(', 'GTA4L_CS_MIN_BYTES', 'GTA4L_CS_IB_MAX_WORDS',
                   'static const uint32_t gta4l_cs_bin[64]'):
        assert needle in cs_header, needle
    assert 'kPresentCsIova = GpuClientVaStart + 0x101000' in native
    assert 'gta4l_cs_job(gPresentWords, GTA4L_CS_IB_MAX_WORDS, copy, kPresentCsIova, &csOpts)' in native
    assert 'gta4l_cs_eligible(copy)' in native
    assert 'gPresentCsFallback = gPresentCsFallback + 1;' in native
    assert 'p.csHandle' in native and 'present cs unavailable status=0x%x fallback=a2d' in native
    assert 'GTA4L_CS_SIZEDWORDS' in native and 'gta4l_cs_bin[i]' in native
    assert 'pendingFlipCs' in native and 'const bool csBack = p.pendingFlipCs;' in native
    assert 'gPresentCsCpJobs = gPresentCsCpJobs + 1;' in native
    assert 'gPresentCsBytes = gPresentCsBytes + uint64_t(copy->width) * copy->height * 4u;' in native
    assert 'GN_LOG("metal cs t=%u %s", tick, cs)' in native
    assert 'pendingFlipCs = false;' in native
    assert back_submit.index('gta4l_cs_job(') < back_submit.index('gPresentWords[i]')
    assert 'submit.reserved = NativeAdrenoSubmitScopedImports | 2u;' in back_submit
    assert 'gta4l_present_job(gPresentWords, GTA4L_PRESENT_IB_MAX_WORDS, copy, 1u, &backOpts)' in back_submit


def check_docs():
    boot = BOOT_ARGS.read_text()
    assert re.search(r'^\| `gta4l-gpu=1\\\|2\\\|3\\\|4\\\|5\\\|6` \|', boot, flags=re.M), \
        'boot-arguments.md documents gta4l-gpu=1'
    audit = AUDIT.read_text()
    assert 'Gta4lGpuProbe.c' in audit and 'test-gta4l-gpu.py' in audit
    assert '0x55615000' in audit
    assert 'gta4l-fb-cs=1' in boot
    assert re.search(r'^\| `gta4l-zoom=70` / `gta4l-zoom=67` / `gta4l-zoom=60` \|', boot, flags=re.M), \
        'boot-arguments.md documents gta4l-zoom=70/67/60'


ADAPTER_STUBS = {
    'sys/types.h': """#ifndef TEST_SYS_TYPES_H
#define TEST_SYS_TYPES_H
#include_next <sys/types.h>
#include <stdint.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef void *thread_t;
typedef int wait_result_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
#endif
""",
    'pexpert/pexpert.h': """#ifndef TEST_PEXPERT_H
#define TEST_PEXPERT_H
int PE_parse_boot_argn(const char *arg, void *value, int max_len);
#endif
""",
    'machine/machine_routines.h': """#ifndef TEST_MACHINE_ROUTINES_H
#define TEST_MACHINE_ROUTINES_H
#endif
""",
    'kern/thread.h': """#ifndef TEST_KERN_THREAD_H
#define TEST_KERN_THREAD_H
#include <sys/types.h>
thread_t current_thread(void);
kern_return_t kernel_thread_start(void (*start)(void *, wait_result_t),
    void *arg, thread_t *thread);
void thread_deallocate(thread_t thread);
#endif
""",
    'kern/locks.h': """#ifndef TEST_KERN_LOCKS_H
#define TEST_KERN_LOCKS_H
typedef struct test_lck_grp lck_grp_t;
typedef struct test_lck_mtx lck_mtx_t;
#define LCK_GRP_ATTR_NULL ((void *)0)
#define LCK_ATTR_NULL ((void *)0)
lck_grp_t *lck_grp_alloc_init(const char *name, void *attr);
lck_mtx_t *lck_mtx_alloc_init(lck_grp_t *grp, void *attr);
void lck_mtx_lock(lck_mtx_t *lock);
void lck_mtx_unlock(lck_mtx_t *lock);
#endif
""",
    'kern/debug.h': """#ifndef TEST_KERN_DEBUG_H
#define TEST_KERN_DEBUG_H
int kprintf(const char *format, ...);
#endif
""",
}

SANITIZE = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-fno-omit-frame-pointer']


def check_core(scratch):
    binary = scratch / 'test-gpu-core'
    command = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
               '-pedantic', *SANITIZE, '-I', str(ROOT / 'package'),
               str(CORE), str(WIFI_CORE), str(TEST_C), '-o', str(binary)]
    result = run(command)
    if result.returncode != 0:
        raise SystemExit('compile failed:\n' + result.stdout + result.stderr)
    result = run([str(binary)])
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    match = re.search(r'^PASS gta4l gpu core \((\d+) checks\)$',
                      result.stdout, flags=re.M)
    if not match or int(match.group(1)) < 200:
        raise SystemExit('unexpected core test output: ' + result.stdout)


def check_adapter(scratch):
    include = scratch / 'adapter-include'
    for name, text in ADAPTER_STUBS.items():
        path = include / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
    binary = scratch / 'test-gpu-adapter'
    command = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
               *SANITIZE, '-I', str(include), '-I', str(ROOT / 'package'),
               str(CORE), str(ADAPTER_TEST), '-o', str(binary)]
    result = run(command)
    if result.returncode != 0:
        raise SystemExit('adapter compile failed:\n' + result.stdout +
                         result.stderr)
    result = run([str(binary)])
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    if not re.search(r'^PASS gta4l gpu adapter \(\d+ checks\)$',
                     result.stdout, flags=re.M):
        raise SystemExit('unexpected adapter test output: ' + result.stdout)


def compile_run(scratch, name, sources, expect, include=None,
                env_extra=None, args=()):
    binary = scratch / name
    command = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
               '-Wshadow', *SANITIZE]
    if include is not None:
        command += ['-I', str(include)]
    command += ['-I', str(ROOT / 'package'), *[str(s) for s in sources],
                '-o', str(binary)]
    result = run(command)
    if result.returncode != 0:
        raise SystemExit(f'{name} compile failed:\n' + result.stdout +
                         result.stderr)
    env = dict(os.environ)
    env.update(env_extra or {})
    result = run([str(binary), *args], env=env)
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    if expect is not None:
        match = re.search(expect, result.stdout, flags=re.M)
        if not match:
            raise SystemExit(f'unexpected {name} output: ' + result.stdout)
    return result.stdout


def check_hw(scratch):
    out = compile_run(scratch, 'test-gpu-hw',
                      [CORE, HW, WIFI_CORE, HW_TEST],
                      r'^PASS gta4l gpu hw \((\d+) checks\)$')
    assert int(re.search(r'\((\d+) checks\)', out).group(1)) >= 1000
    firmware = os.environ.get('GTA4L_GPU_FIRMWARE_DIR')
    if firmware:
        out = compile_run(scratch, 'test-gpu-hw-pins',
                          [CORE, HW, WIFI_CORE, HW_TEST], None,
                          args=('--verify-dir', firmware))
        assert out.count('PINNED ') == 3, out
        print('gta4l gpu: stock firmware matches the three pins')


def check_present(scratch):
    # Compile the generated display's actual diagnostic helpers.
    display = DISPLAY.read_text()
    start = display.index('static inline bool gta4lNearBlack(')
    end = display.index('static uint8_t gta4lBlackState[', start)
    (scratch / 'frame-pulse.h').write_text(display[start:end])
    out = compile_run(scratch, 'test-gpu-present',
                      [CORE, HW, WIFI_CORE, PRESENT_TEST],
                      r'^PASS gta4l gpu present \((\d+) checks\)$', include=scratch)
    assert int(re.search(r'\((\d+) checks\)', out).group(1)) >= 1000


def check_zoom(scratch):
    native = NATIVE.read_text()
    display = DISPLAY.read_text()
    assert '#include "Gta4lGpuZoom.h"' in native
    assert 'PE_parse_boot_argn("gta4l-zoom", &zoom' in display
    assert 'zoom == 70 && physicalWidth == 1200 && physicalHeight == 2000' in display
    assert 'zoom == 67 && physicalWidth == 1200 && physicalHeight == 2000' in display
    assert 'zoom == 60 && physicalWidth == 1200 && physicalHeight == 2000' in display
    assert 'canvasWidth = 840;' in display and 'canvasHeight = 1400;' in display
    assert 'canvasWidth = 804;' in display and 'canvasHeight = 1340;' in display
    assert 'canvasWidth = 720;' in display and 'canvasHeight = 1200;' in display
    assert 'IOLog("gta4l legacy display: gta4l-zoom=%u unsupported; native canvas %ux%u\\n"' in display
    assert "344: ('void', 'applyPendingCanvas', '()')" in display
    assert "187: ('int', 'setCanvasSize', '(uint32_t width, uint32_t height)')" in display
    assert 'setCanvasSize(uint32_t width, uint32_t height)' in display
    assert 'canvas request selector53 %ux%u (panel %ux%u)' in display
    assert 'applyPendingCanvas()' in display
    assert 'gta4lScaledCanvasSwap(sourceWidth, sourceHeight, width, height)' in display
    assert 'const bool scaledCanvas = !sameCanvas &&' in display
    assert 'const bool canvasSwap = sameCanvas || scaledCanvas;' in display
    assert 'const uint32_t canvasW = sourceWidth, canvasH = sourceHeight;' in display
    assert 'canvas geometry %ux%u -> %ux%u' in display
    assert 'streamCanvasWidth = canvasW;' in display and 'streamCanvasHeight = canvasH;' in display
    assert 'if (sameCanvas) {\n\t\tdamageCut = damageRects(request, canvasW, canvasH' in display
    assert 'if (canvasSwap && optFbGpu && optFlipAsync == 1 && !asyncMemory)' in display
    assert 'gta4l_gpu_flip_async(memory, sourceStride, wantBack ? backDesc : nullptr, canvasW, canvasH,' in display
    assert 'if (optFbFlip && optFlipAsync == 1) gta4l_gpu_flip_suspend();' in display
    assert display.count('if (optFbFlip) gta4l_gpu_flip_to_gop();') >= 2
    assert 'const bool nativePanel = sourceWidth == physicalWidth && sourceHeight == physicalHeight;' in display
    assert 'const bool tryGpu = sameCanvas && nativePanel && optFbGpu != 0;' in display
    assert 'physicalWidth, physicalHeight, bootMapping->getPhysicalAddress()' in display
    assert 'gta4l_gpu_present(memory, sourceStride, gpuBackDesc, canvasW, canvasH,\n\t\t    gpuBackDesc ? (uint32_t)backStride : 0u, physicalWidth, physicalHeight,' in display
    assert 'gta4lFrameAudit(sourcePixels, sourceStride, canvasW, canvasH, surface' in display
    assert 'extern "C" void gta4l_gpu_flip_suspend(void)' in native
    assert 'present flip suspend frames=%u' in native
    assert 'f.srcWidth = f.srcHeight = f.targetWidth = f.targetHeight = 0;' in native
    assert 'void flipSuspendLocked()' in native and 'flipSuspendLocked();' in native
    assert 'const bool full = !rect || !rect[2];' in display
    assert 'if (last < first + 0x1000000ull) last = first + 0x1000000ull;' in native
    assert 'regs[4].val = (1u << 14) | (alpha ? (1u << 10) : 0u);' in native
    assert 'presentLocked(source, stride, back, width, height, backStride, targetWidth, targetHeight, scanoutPhys,' in native
    assert 'int presentLocked(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width, uint32_t height,\n                  uint32_t backStride, uint32_t targetWidth' in native
    for path in ROOT.glob('configs/*'):
        assert 'gta4l-zoom' not in path.read_text(), path.name
    assert 'backStride == stride' not in display
    assert 'asyncBackStride' in display
    assert 'backWidth == width && backHeight == height' in display
    assert 'uint64_t dstStride = backStride;' in display
    assert 'gta4lCopyRect(nullptr, 0, sourcePixels, sourceStride, canvasW, canvasH, backRect, false, back, backStride)' in display
    assert 'gta4lCopyPixelsNcBack(const_cast<void *>(scanout),\n\t\t    bootMapping->getLength(), video.v_rowBytes, sourcePixels,\n\t\t    source->getLength(), sourceStride, canvasW, canvasH, back, backStride)' in display
    assert 'uint32_t backStride, uint32_t targetWidth' in native
    assert 'const bool hasBack = back && back != source && !gNoBack;' in native
    assert 'dst ? backStride : uint32_t(stride)' in native
    assert 'a.backNeedBytes = dst ? needBack : 0;' in native
    assert 'presentWcMap(a.dst, a.backNeedBytes)' in native
    assert 'bool flipZoomWrite(bool original)' in native and 'void flipZoomRestore()' in native
    assert 'bool flipZoomPrepare(uint32_t srcWidth' in native
    assert 'void flipCanvasResetLocked()' in native
    assert 'extern "C" void gta4l_gpu_flip_canvas_reset(void)' in native
    assert 'if (!f.zoom) return true;' in native
    assert 'f.zoomOrig[i] = flipRd(f.sspp, regs[i].off);' in native
    assert 'const uint32_t *lut = gta4l_zoom_lut_words();' in native
    assert native.count('flipWr(f.sspp, GTA4L_ZOOM_LUT_Y_OFF + 4u * i, lut[i]);') == 1
    assert native.count('flipWr(f.sspp, GTA4L_ZOOM_LUT_UV_OFF + 4u * i, lut[i]);') == 1
    assert 'flipWr(f.sspp, GTA4L_ZOOM_LUT_CTRL_OFF, 1u);' in native
    assert 'flipWr(f.sspp, regs[4].off, regs[4].val);' in native
    assert 'present zoom check ver=%08x a04=%08x a08=%08x' in native
    assert 'present zoom pre a4c=%08x' in native
    assert 'f.zoomVerified = false;' in native
    off = native[native.index('void flipOff(uint32_t stage)\n{'):]
    off = off[:off.index('\n}\n')]
    assert off.index('flipZoomRestore();') < off.index('flipLatch(f.origAddr'), 'restore before GOP latch'
    init = native[native.index('bool flipInit('):]
    init = init[:init.index('\n}\n')]
    assert 'flipZoomPrepare(' in init and 'gPipe.which != 1' in init
    assert 'unsupported scale change' in init
    apply = native[native.index('bool flipZoomApply()'):]
    apply = apply[:apply.index('\n}\n')]
    assert 'if (!f.zoom) return true;' in apply and 'flipZoomWrite(false)' in apply
    async_locked = native[native.index('int flipAsyncLocked('):]
    async_locked = async_locked[:async_locked.index('\n}\n')]
    assert 'flipInit(scanoutPhys, scanoutBytes, width, height, targetWidth, targetHeight)' in async_locked
    assert async_locked.index('flipInit(') < async_locked.index('if (!flipZoomApply()) return 0;')
    present = native[native.index('int presentLocked('):]
    present = present[:present.index('\n}\n')]
    assert 'if (width != targetWidth || height != targetHeight) return presentRefuse(kStageGeometry, kIOReturnUnsupported);' in present
    assert 'if (gFlip.ready && flipAsyncDrain() && gFlip.ready) flipOff(6);' in native
    assert 'm->getLength() >= uint64_t(p) * (h - 1) + uint64_t(w) * 4' in native
    assert 'pitch * 2000u' not in native
    out = compile_run(scratch, 'test-gpu-zoom', [ZOOM_TEST],
                      r'^PASS gta4l display zoom \((\d+) checks\)$')
    assert int(re.search(r'\((\d+) checks\)', out).group(1)) >= 80
    # The display generator's pure geometry/dirty/copy helpers, exercised against the 840x1400 canvas and guard regions.
    module = runpy.run_path(str(DISPLAY))
    cpp = module['CPP']
    start = cpp.index('static inline bool gta4lRequestGeometry')
    end = cpp.index('static bool gta4lPublishOrMatchWord', start)
    body = cpp[start:end]
    test = r'''
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <vector>
enum { kRequestRect0 = 0x11, kRequestRect1 = 0x51, kRequestDirtyRect = 0x1a1, kRequestDirtyValid = 0x228 };
''' + body + r'''
int main(void) {
    unsigned checks = 0, failures = 0;
    #define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL line %d\n", __LINE__); } } while (0)
    unsigned char req[0x400] = {};
    int32_t src_rect[4] = {0, 0, 840, 1400}, dst_rect[4] = {0, 0, 840, 1400};
    memcpy(req + kRequestRect0, src_rect, sizeof src_rect);
    memcpy(req + kRequestRect1, dst_rect, sizeof dst_rect);
    uint32_t sw = 0, sh = 0;
    CHECK(gta4lRequestGeometry(req, 840, 1400, &sw, &sh) && sw == 840 && sh == 1400);
    CHECK(!gta4lRequestGeometry(req, 1200, 2000, &sw, &sh));
    CHECK(!gta4lRequestGeometry(req, 1200, 2000, nullptr, &sh));
    unsigned char valid = 1;
    int32_t raw[4] = {800, 1380, 100, 100};
    memcpy(req + kRequestDirtyValid, &valid, 1);
    memcpy(req + kRequestDirtyRect, raw, sizeof raw);
    uint32_t rect[4] = {};
    bool empty = true;
    CHECK(gta4lRequestDirty(req, 840, 1400, rect, &empty) && !empty);
    CHECK(rect[0] == 800 && rect[1] == 1380 && rect[2] == 40 && rect[3] == 20);
    int32_t zero[4] = {0, 0, 0, 0};
    memcpy(req + kRequestDirtyRect, zero, sizeof zero);
    CHECK(!gta4lRequestDirty(req, 840, 1400, rect, &empty) && empty);
    int32_t neg[4] = {-1, 0, 10, 10};
    memcpy(req + kRequestDirtyRect, neg, sizeof neg);
    CHECK(!gta4lRequestDirty(req, 840, 1400, rect, &empty) && !empty);
    int32_t outside[4] = {840, 0, 10, 10};
    memcpy(req + kRequestDirtyRect, outside, sizeof outside);
    CHECK(!gta4lRequestDirty(req, 840, 1400, rect, &empty));

    const uint32_t W = 840, H = 1400, STRIDE = 3456, PW = 1200, PH = 2000, PSTRIDE = 4864, GUARD = 128;
    const uint64_t alloc = ((uint64_t)STRIDE * H + 4095) & ~uint64_t(4095);
    CHECK(gta4lSurfaceBounds(W, H, STRIDE, alloc, alloc));
    CHECK(!gta4lSurfaceBounds(W, H, W * 4 - 4, alloc, alloc));
    CHECK(!gta4lSurfaceBounds(W, H, STRIDE, uint64_t(STRIDE) * H - 4, alloc));
    CHECK(!gta4lSurfaceBounds(W, H, STRIDE, alloc, alloc - 4));

    std::vector<uint8_t> srcs(GUARD + STRIDE * H + GUARD, 0xA5);
    uint8_t *src = srcs.data() + GUARD;
    for (uint32_t y = 0; y < H; ++y) {
        uint32_t *row = reinterpret_cast<uint32_t *>(src + (uint64_t)y * STRIDE);
        for (uint32_t x = 0; x < W; ++x) row[x] = ((y & 0xffu) << 24) | ((x & 0xffffu) << 8) | ((x + y) & 0xffu);
    }
    std::vector<uint8_t> scans(GUARD + PSTRIDE * PH + GUARD, 0xCC);
    uint8_t *scan = scans.data() + GUARD;
    CHECK(gta4lCopyScaled(scan, PSTRIDE * PH, PSTRIDE, src, STRIDE * H, STRIDE, W, H, PW, PH));
    for (uint32_t y : {0u, 1u, 999u, 1999u}) {
        const uint32_t sy = (uint32_t)(((uint64_t)y * H) / PH);
        const uint32_t *srow = reinterpret_cast<const uint32_t *>(src + (uint64_t)sy * STRIDE);
        const uint32_t *drow = reinterpret_cast<const uint32_t *>(scan + (uint64_t)y * PSTRIDE);
        for (uint32_t x : {0u, 1u, 420u, 1199u}) {
            const uint32_t sx = (uint32_t)(((uint64_t)x * W) / PW);
            CHECK(drow[x] == srow[sx]);
        }
        for (uint32_t off = PW * 4; off < PSTRIDE; ++off) CHECK(scan[(uint64_t)y * PSTRIDE + off] == 0xCC);
    }
    for (uint32_t i = 0; i < GUARD; ++i) CHECK(scans[i] == 0xCC && scans[GUARD + PSTRIDE * PH + i] == 0xCC);
    for (uint32_t off = W * 4; off < STRIDE; ++off) CHECK(src[off] == 0xA5 && src[(uint64_t)(H - 1) * STRIDE + off] == 0xA5);

    std::vector<uint8_t> backs(GUARD + STRIDE * H + GUARD, 0x5A);
    uint8_t *back = backs.data() + GUARD;
    const uint32_t dmg[4] = {800, 1380, 40, 20};
    gta4lCopyRect(nullptr, 0, src, STRIDE, W, H, dmg, false, back, STRIDE);
    for (uint32_t y = 0; y < H; ++y) {
        const uint32_t *srow = reinterpret_cast<const uint32_t *>(src + (uint64_t)y * STRIDE);
        const bool inY = y >= dmg[1] && y < dmg[1] + dmg[3];
        for (uint32_t x : {0u, 400u, 799u, 800u, 839u}) {
            const bool in = inY && x >= dmg[0] && x < dmg[0] + dmg[2];
            const uint32_t word = *reinterpret_cast<const uint32_t *>(back + (uint64_t)y * STRIDE + (uint64_t)x * 4);
            if (in) { CHECK(word == srow[x]); }
            else { CHECK(word == 0x5A5A5A5Au); }
        }
        for (uint32_t off = W * 4; off < STRIDE; ++off) CHECK(back[(uint64_t)y * STRIDE + off] == 0x5A);
    }
    for (uint32_t i = 0; i < GUARD; ++i) CHECK(backs[i] == 0x5A && backs[GUARD + STRIDE * H + i] == 0x5A);

    /* A null rectangle copies the whole frame (the scaled-canvas CPU fallback path). */
    std::vector<uint8_t> fulls(GUARD + STRIDE * H + GUARD, 0x11);
    uint8_t *full = fulls.data() + GUARD;
    gta4lCopyRect(nullptr, 0, src, STRIDE, W, H, nullptr, false, full, STRIDE);
    for (uint32_t y = 0; y < H; ++y) {
        CHECK(memcmp(full + (uint64_t)y * STRIDE, src + (uint64_t)y * STRIDE, W * 4) == 0);
        for (uint32_t off = W * 4; off < STRIDE; ++off) CHECK(full[(uint64_t)y * STRIDE + off] == 0x11);
    }
    for (uint32_t i = 0; i < GUARD; ++i) CHECK(fulls[i] == 0x11 && fulls[GUARD + STRIDE * H + i] == 0x11);

    /* Alternating second buffer and the wide copy path; destination and guard bytes stay untouched outside the rectangle. */
    std::vector<uint8_t> src2s(GUARD + STRIDE * H + GUARD, 0xA5), scan2s(GUARD + PSTRIDE * PH + GUARD, 0xEE),
        back2s(GUARD + STRIDE * H + GUARD, 0xD5);
    uint8_t *src2 = src2s.data() + GUARD, *scan2 = scan2s.data() + GUARD, *back2 = back2s.data() + GUARD;
    for (uint32_t y = 0; y < H; ++y) {
        uint32_t *row = reinterpret_cast<uint32_t *>(src2 + (uint64_t)y * STRIDE);
        for (uint32_t x = 0; x < W; ++x) row[x] = ~(((y & 0xffu) << 24) | ((x & 0xffffu) << 8) | ((x + y) & 0xffu));
    }
    gta4lCopyRect(scan2, PSTRIDE, src2, STRIDE, W, H, dmg, true, back2, STRIDE);
    for (uint32_t y = 0; y < H; ++y) {
        const uint32_t *srow = reinterpret_cast<const uint32_t *>(src2 + (uint64_t)y * STRIDE);
        const uint32_t *brow = reinterpret_cast<const uint32_t *>(back2 + (uint64_t)y * STRIDE);
        const uint32_t *prow = reinterpret_cast<const uint32_t *>(scan2 + (uint64_t)y * PSTRIDE);
        const bool inY = y >= dmg[1] && y < dmg[1] + dmg[3];
        for (uint32_t x : {0u, 799u, 800u, 839u, 840u, 1199u}) {
            const bool in = inY && x >= dmg[0] && x < dmg[0] + dmg[2];
            if (x < W) CHECK(brow[x] == (in ? srow[x] : 0xD5D5D5D5u));
            CHECK(prow[x] == (in ? srow[x] : 0xEEEEEEEEu));
        }
        for (uint32_t off = W * 4; off < STRIDE; ++off) CHECK(back2[(uint64_t)y * STRIDE + off] == 0xD5);
        for (uint32_t off = PW * 4; off < PSTRIDE; ++off) CHECK(scan2[(uint64_t)y * PSTRIDE + off] == 0xEE);
        (void)brow;
    }
    for (uint32_t i = 0; i < GUARD; ++i) {
        CHECK(src2s[i] == 0xA5 && scan2s[i] == 0xEE && back2s[i] == 0xD5);
        CHECK(src2s[GUARD + STRIDE * H + i] == 0xA5 && scan2s[GUARD + PSTRIDE * PH + i] == 0xEE &&
              back2s[GUARD + STRIDE * H + i] == 0xD5);
    }

    /* Mixed copy-back stride (UIKit alternates 3456 and 3584 at 840x1400): source rows keep STRIDE, back rows use
       BACK_STRIDE, only the damage rectangle changes and padding/guard bytes stay untouched. */
    const uint32_t BACK_STRIDE = 3584;
    std::vector<uint8_t> mixs(GUARD + BACK_STRIDE * H + GUARD, 0x3C);
    uint8_t *mix = mixs.data() + GUARD;
    gta4lCopyRect(nullptr, 0, src, STRIDE, W, H, dmg, false, mix, BACK_STRIDE);
    for (uint32_t y = 0; y < H; ++y) {
        const uint32_t *srow = reinterpret_cast<const uint32_t *>(src + (uint64_t)y * STRIDE);
        const bool inY = y >= dmg[1] && y < dmg[1] + dmg[3];
        for (uint32_t x : {0u, 400u, 799u, 800u, 839u}) {
            const bool in = inY && x >= dmg[0] && x < dmg[0] + dmg[2];
            const uint32_t word = *reinterpret_cast<const uint32_t *>(mix + (uint64_t)y * BACK_STRIDE + (uint64_t)x * 4);
            if (in) { CHECK(word == srow[x]); } else { CHECK(word == 0x3C3C3C3Cu); }
        }
        for (uint32_t off = W * 4; off < BACK_STRIDE; ++off)
            CHECK(mix[(uint64_t)y * BACK_STRIDE + off] == 0x3C);
    }
    for (uint32_t i = 0; i < GUARD; ++i)
        CHECK(mixs[i] == 0x3C && mixs[GUARD + BACK_STRIDE * H + i] == 0x3C);

    /* Full-frame mixed-stride copy through the fast NcBack path also uses the back stride for every row. */
    std::vector<uint8_t> mix2s(GUARD + BACK_STRIDE * H + GUARD, 0x3C);
    std::vector<uint8_t> scans2s(GUARD + PSTRIDE * PH + GUARD, 0xEE);
    uint8_t *mix2 = mix2s.data() + GUARD, *scans2 = scans2s.data() + GUARD;
    CHECK(gta4lCopyPixelsNcBack(scans2, PSTRIDE * PH, PSTRIDE, src, STRIDE * H, STRIDE, W, H, mix2, BACK_STRIDE));
    for (uint32_t y : {0u, 1u, 1399u}) {
        const uint32_t *srow = reinterpret_cast<const uint32_t *>(src + (uint64_t)y * STRIDE);
        const uint32_t *prow = reinterpret_cast<const uint32_t *>(scans2 + (uint64_t)y * PSTRIDE);
        const uint32_t *mrow = reinterpret_cast<const uint32_t *>(mix2 + (uint64_t)y * BACK_STRIDE);
        for (uint32_t x : {0u, 1u, 420u, 839u}) { CHECK(prow[x] == srow[x]); CHECK(mrow[x] == srow[x]); }
        for (uint32_t off = W * 4; off < BACK_STRIDE; ++off)
            CHECK(mix2[(uint64_t)y * BACK_STRIDE + off] == 0x3C);
        for (uint32_t off = W * 4; off < PSTRIDE; ++off)
            CHECK(scans2[(uint64_t)y * PSTRIDE + off] == 0xEE);
    }
    for (uint32_t i = 0; i < GUARD; ++i)
        CHECK(mix2s[i] == 0x3C && mix2s[GUARD + BACK_STRIDE * H + i] == 0x3C &&
              scans2s[i] == 0xEE && scans2s[GUARD + PSTRIDE * PH + i] == 0xEE);
    printf("PASS gta4l display zoom copy (%u checks)\n", checks);
    return failures ? 1 : 0;
}
'''
    path = scratch / 'zoom-copy-test.cpp'
    path.write_text(test)
    binary = scratch / 'test-gpu-zoom-copy'
    command = ['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', *SANITIZE,
               '-I', str(ROOT / 'package'), str(path), '-o', str(binary)]
    result = run(command)
    if result.returncode != 0:
        raise SystemExit('zoom copy compile failed:\n' + result.stdout + result.stderr)
    result = run([str(binary)], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    match = re.search(r'^PASS gta4l display zoom copy \((\d+) checks\)$', result.stdout, flags=re.M)
    if not match or int(match.group(1)) < 500:
        raise SystemExit('unexpected zoom copy output: ' + result.stdout)


def check_work(scratch):
    # gta4l-nm-work=1 (gpu188): 30-word Note record validation and fence/timeline helpers.
    header = WORK_HEADER.read_text()
    assert '#define GTA4L_WORK_MAGIC 0x47574B03u' in header
    assert '#define GTA4L_WORK_WORDS 30u' in header
    native = NATIVE.read_text()
    assert '#include "Gta4lGpuWork.h"' in native
    assert 'PE_parse_boot_argn("gta4l-nm-work", &gWork' in native
    assert 'gWork = 0;' in native
    assert 'workLookupNote' in native and 'workTimelineUs' in native
    assert 'gta4l_work_scan_rows' in header and 'gWorkConflict' in native
    assert 'touch work cand' in native and 'touch work int' in native and 'touch work gcand' in native
    assert 'touch work mid loop' in native and 'touch work reuse loop' in native and 'touch work gcp loop' in native
    assert 'native_adreno_pass_log' in native and 'native_adreno_pass_count' in native
    # gta4l-nm-work=2 (gpu194): schema 4 GWP4 profile sample record and fence-correlated join.
    assert '#define GTA4L_WORK2_MAGIC 0x47575036u' in header
    assert '#define GTA4L_WORK2_WORDS 30u' in header
    assert 'gta4l_work2_decode' in header and 'GTA4L_WORK2_OCC_VALID' in header
    assert 'gta4l-nm-work=2' in native and 'work2ScanNotesLocked' in native
    assert 'touch work2 loop' in native and 'touch work2 pat loop' in native
    assert 'touch work2 occf loop' in native and 'touch work2 occgp loop' in native and 'touch work2 occ loop' in native and 'touch work2 gest loop' in native
    assert 'touch work2 cp loop' in native and 'touch work2 late' in native
    out = compile_run(scratch, 'test-gpu-work', [WORK_TEST],
                      r'^PASS gta4l gpu work \((\d+) checks\)$')
    assert int(re.search(r'\((\d+) checks\)', out).group(1)) >= 150
    # Same magic and schema across NativeMetal and the kernel header.
    ff = ROOT / '.cache/gpu-native/NativeMetal/rust/native-metal-v2-ffi/src/lib.rs'
    if ff.is_file():
        text = ff.read_text()
        assert 'const WORK_MAGIC: u32 = 0x4757_4B03;' in text
        assert 'const WORK_WORDS: usize = 30;' in text
        assert 'const WORK2_MAGIC: u32 = 0x4757_5036;' in text
        assert 'const WORK2_WORDS: usize = 30;' in text
        assert 'work_reuse' in text and 'WorkReuseDelta' in text
        assert 'work2_pack_note' in text and 'fn work2_occl_eval' in text
        assert 'gta4l-nm-work=2' in text
    pr = ROOT / '.cache/gpu-native/NativeMetal/rust/metal-plan/src/pass_reuse.rs'
    if pr.is_file():
        assert 'try_skip_unchanged_passes_shadow' in pr.read_text()


def check_bringup(scratch):
    include = scratch / 'adapter-include'
    for name, text in ADAPTER_STUBS.items():
        path = include / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
    # The rung keeps its GPU-owned buffers for the rest of the boot.
    compile_run(scratch, 'test-gpu-bringup',
                [CORE, HW, WIFI_CORE, VENDOR, BRINGUP_TEST],
                r'^PASS gta4l gpu bringup \(\d+ checks\)$',
                include=include, env_extra={'ASAN_OPTIONS': 'detect_leaks=0'})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    inputs = [HEADER, CORE, PROBE, WIFI_CORE, WIFI_HEADER, TEST_C,
              ADAPTER_TEST, HW_HEADER, HW, BRINGUP, VENDOR, HW_TEST,
              BRINGUP_TEST, PRESENT_HEADER, CS_HEADER, PRESENT_TEST, ZOOM_HEADER, ZOOM_TEST,
              WORK_HEADER, WORK_TEST, PACING_TEST, NATIVE, DISPLAY,
              BUILD, PATCH, AUDIT, BOOT_ARGS, BOARD,
              PAYLOAD_CHECK, DEFAULTS, *DEFCONFIGS, *SERIES]
    for path in inputs:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    check_static()
    check_bringup_static()
    check_wiring()
    check_clock_policy()
    check_present_static()
    check_docs()
    subprocess.run([sys.executable, '-B', str(PACING_TEST)], check=True)
    with tempfile.TemporaryDirectory(prefix='gta4l-gpu-') as temp:
        scratch = Path(temp)
        check_core(scratch)
        check_adapter(scratch)
        check_hw(scratch)
        check_bringup(scratch)
        check_present(scratch)
        check_zoom(scratch)
        check_work(scratch)
    print('PASS gta4l gpu host G1/G2/G3 (static rules, ASan/UBSan core, '
          'fuzz, G1 simulated-MMIO adapter, power-order model, hw_init '
          'table, PM4, G2/G3 rung with SMMU/TZ/CP models, GPU presentation '
          'job, pacing replay, default-on GPU arguments, 17/18 series)')


if __name__ == '__main__':
    main()
