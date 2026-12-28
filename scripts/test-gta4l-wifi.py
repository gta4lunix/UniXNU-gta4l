#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static and host tests for the gta4l WCN3990 Wi-Fi core and W1/W2/W3/W4 wiring.

Compiles package/Gta4lWifiCore.c with scripts/test-gta4l-wifi-core.c under
ASan/UBSan (clang), runs byte-level SMEM/SMP2P/RPM/GLINK/QRTR/QMI/WLFW/SMMU/
SHA-256/SCM/PAS/assign/GLINK-native/rmtfs and fuzz tests, checks the firmware
pin manifest and W0 audit document, and verifies the W1 read-only probe, W2
MPSS boot, W3 link and W4 SMMU/CE/HTC/WMI/HTT scan wiring. No kernel, image or device is touched.
"""
import argparse
import json
import plistlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'package' / 'Gta4lWifiCore.h'
CORE = ROOT / 'package' / 'Gta4lWifiCore.c'
CTL_H = ROOT / 'package' / 'Gta4lWifiControl.h'
CTL_C = ROOT / 'package' / 'Gta4lWifiControl.c'
MPSS = ROOT / 'package' / 'Gta4lWifiMpss.c'
NET_CPP = ROOT / 'package' / 'Gta4lWifiNet.cpp'
NET_H = ROOT / 'package' / 'Gta4lWifiNet.h'
DTS = ROOT / 'dts' / 'gta4l.dts'
EMMC = ROOT / 'package' / 'Gta4lEmmcBlock.cpp'
TEST_C = ROOT / 'scripts' / 'test-gta4l-wifi-core.c'
ADAPTER_TEST = ROOT / 'scripts' / 'test-gta4l-wifi-adapter.c'
BUILD = ROOT / 'scripts' / 'build-gta4l-wifi.py'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-wifi-probe.patch'
INVENTORY = ROOT / 'scripts' / 'inventory-gta4l-wifi-firmware.py'
AUDIT = ROOT / 'docs' / 'wifi-w0-audit.md'
PLAN = ROOT / 'docs' / 'wifi-bringup-plan.md'
BOARD = ROOT / 'board.toml'
DEFCONFIG = ROOT / 'configs' / 'gta4l_18_defconfig'
SERIES18 = [ROOT / 'patches' / 'xnu' / 'series-18',
            ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = [ROOT / 'patches' / 'xnu' / 'series']
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'

PINS = {
    'wlanmdsp.mbn': (
        3834560,
        'aa262bdc483997a0865041e191220e28de770ae07b9af15e491458c8acc8649d'),
    'bdwlan.bin': (
        26328,
        'a18a7fce954ca5b4e7758a4853844d1bdc48e9dbec793c54356e4667c44834e8'),
    'modemuw.jsn': (
        713,
        'e75d94b61df3e86c5b3f7a976d93f726cb85f2b897a8ea80a0924b9bb9c1a3bf'),
    'modemr.jsn': (
        562,
        'd9fb1cfc1804923699b971d0e04d858103ec71ff528d9fd151e4725e0f354eb7'),
    'modem_pr/mcfg/configs/mcfg_hw/mbn_hw.txt': (
        0,
        'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'),
    'modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig': (
        32,
        '9446ce0fc2237e7f3b846b6bf1aec7c9b37db6ff468d399a5d916a5f120daf44'),
    'modem_pr/mcfg/configs/mcfg_sw/mbn_sw.txt': (
        94,
        '6eccd37a128e46e9b080eb05e853cd348982cae4ffad4b2dbab4a564a104760d'),
    'modem_pr/mcfg/configs/mcfg_sw/oem_ato.txt': (
        0,
        'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'),
    'modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.mbn': (
        15532,
        'bf9a23262784a44e8a5c33b5800cf9ee3d69e18aa0179143158341e45236e2d2'),
    'modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.uns': (
        15532,
        '0d74f63f12a0873b2b558d4d37af6888e4628c718fda3ad6e02122074354bd1e'),
    'modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.mbn': (
        15524,
        'd849d965a8d390f78c6dff0f209a90c17a8856e24d66f5c928cbeb470c13addd'),
    'modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.uns': (
        15524,
        '334c160afffb190b4bdad29011a67ca75795d36a4260590685d082279cf73f74'),
}


def run(argv, **kwargs):
    return subprocess.run(argv, text=True, capture_output=True, **kwargs)


def check_static():
    header = HEADER.read_text()
    core = CORE.read_text()
    test_c = TEST_C.read_text()
    for needle in (
            '#define GTA4L_WIFI_WLAN_BASE 0x0c800000u',
            '#define GTA4L_WIFI_SMMU_BASE 0x0c600000u',
            '#define GTA4L_WIFI_SMMU_SID 0x01a0u',
            '#define GTA4L_WIFI_SMEM_BASE 0x46000000u',
            '#define GTA4L_WIFI_SMP2P_ITEM_IN 435u',
            '#define GTA4L_WIFI_GLINK_ITEM_TX 479u',
            '#define GTA4L_WIFI_RPM_SERVICE_REQUEST 0x00716572u',
            '#define GTA4L_WIFI_RPM_RES_MISC_CLK 0x306b6c63u',
            '#define GTA4L_WIFI_RPM_RES_MEM_CLK 0x326b6c63u',
            '#define GTA4L_WIFI_RPM_RES_ID_BIMC 0u',
            '#define GTA4L_WIFI_RPM_RES_ID_SCALING 2u',
            '#define GTA4L_WIFI_RPM_RES_BUS_CLK 0x316b6c63u',
            '#define GTA4L_WIFI_RPM_RES_MMAXI_CLK 0x69786d6du',
            '#define GTA4L_WIFI_RPM_RES_QUP_CLK 0x00707571u',
            '#define GTA4L_WIFI_RPM_RES_IPA_CLK 0x00617069u',
            '#define GTA4L_WIFI_RPM_RES_CE_CLK 0x00006563u',
            '#define GTA4L_WIFI_RPM_RATE_MAX 2147483u',
            '#define GTA4L_WIFI_RPM_DDR_MAX_KHZ 1804800u',
            '#define GTA4L_WIFI_WLFW_SERVICE 0x45u',
            '#define GTA4L_WIFI_SERVLOC_SERVICE 0x40u',
            '#define GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST 0x21u',
            '#define GTA4L_WIFI_SERVLOC_PFR 0x24u',
            '#define GTA4L_WIFI_TFTP_SERVICE 4096u',
            '#define GTA4L_WIFI_TFTP_VERSION 1u',
            '#define GTA4L_WIFI_WLFW_CLIENT_ID 0x4b4e454cu',
            '#define GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ 0x0025u',
            '#define GTA4L_WIFI_WLFW_WLAN_CFG_REQ 0x0023u',
            '#define GTA4L_WIFI_SCM_MP_ASSIGN 0x16u',
            '#define GTA4L_WIFI_VMID_MSS_MSA 15u',
            '#define GTA4L_WIFI_VMID_NAV 43u',
            '#define GTA4L_WIFI_GLINK_FIFO_BYTES 16384u',
            '#define GTA4L_WIFI_RMTFS_SERVICE 14u',
            '#define GTA4L_WIFI_SMMU_PTE_AF (1ull << 10)',
            '#define GTA4L_WIFI_SMMU_PTE_ADDR_MASK 0x0000fffffffff000ull',
            '#define GTA4L_WIFI_SMMU_CBAR_S1 0x0001f300u',
            '#define GTA4L_WIFI_SMMU_TCR_S1 0x0080351cu',
            '#define GTA4L_WIFI_SMMU_TCR2_S1 0x00038011u',
            '#define GTA4L_WIFI_SMMU_MAIR0_S1 0xf404ff44u',
            '#define GTA4L_WIFI_SMMU_MAIR1_S1 0x00000000u',
            '#define GTA4L_WIFI_SMMU_SCTLR_S1 0x00000067u',
            '#define GTA4L_WIFI_SMMU_SMR_WLAN',
            '#define GTA4L_WIFI_SMMU_GFSR_USF (1u << 1)',
            '#define GTA4L_WIFI_WMI_CMD_START_SCAN 0x3001u',
            '#define GTA4L_WIFI_HTT_RX_RING_ENTRIES 2048u'):
        assert needle in header, needle
    for needle in (
            'gta4l_wifi_smem_parse_layout',
            'gta4l_wifi_smem_find_item',
            'gta4l_wifi_smp2p_parse_inbound',
            'gta4l_wifi_rpm_build',
            'gta4l_wifi_glink_build',
            'gta4l_wifi_qrtr_build',
            'gta4l_wifi_qmi_parse',
            'gta4l_wifi_wlfw_wlan_cfg',
            'gta4l_wifi_wlfw_state_init',
            'gta4l_wifi_smmu_map',
            'gta4l_wifi_scm_function',
            'gta4l_wifi_scm_is_call_available',
            'gta4l_wifi_scm_pas_supported',
            'gta4l_wifi_scm_result_supported',
            'gta4l_wifi_glink_descriptor_parse',
            'gta4l_wifi_smmu_smr_matches',
            'gta4l_wifi_smmu_scan_init',
            'gta4l_wifi_smmu_scan_smr',
            'gta4l_wifi_smmu_scan_cb',
            'gta4l_wifi_smmu_scan_finish',
            'gta4l_wifi_firmware_verify',
            'gta4l_wifi_gpt_find',
            'gta4l_wifi_fat_mount',
            'gta4l_wifi_fat_find',
            'gta4l_wifi_fat_read_pinned',
            'gta4l_wifi_mdt_parse',
            'gta4l_wifi_mdt_segment_place',
            'gta4l_wifi_rpm_toc_parse',
            'gta4l_wifi_rpm_glink_init',
            'gta4l_wifi_rpm_glink_start',
            'gta4l_wifi_rpm_glink_open',
            'gta4l_wifi_rpm_glink_poll',
            'gta4l_wifi_rpm_glink_send',
            'gta4l_wifi_rpm_parse_response',
            'gta4l_wifi_scm_pas_init_image',
            'gta4l_wifi_scm_pas_mem_setup',
            'gta4l_wifi_scm_pas_auth_and_reset',
            'gta4l_wifi_scm_call_ok',
            'gta4l_wifi_smem_alloc_uncached',
            'gta4l_wifi_smp2p_build_outbound',
            'gta4l_wifi_modem_pin_find',
            'gta4l_wifi_glink_init',
            'gta4l_wifi_glink_config_intents',
            'gta4l_wifi_glink_start',
            'gta4l_wifi_glink_send',
            'gta4l_wifi_glink_request_intent',
            'gta4l_wifi_glink_poll',
            'gta4l_wifi_rmtfs_init',
            'gta4l_wifi_rmtfs_add_file',
            'gta4l_wifi_rmtfs_handle',
            'gta4l_wifi_scm_assign_mem',
            'gta4l_wifi_wlfw_cal_report',
            'gta4l_wifi_wlfw_parse_msa_info',
            'gta4l_wifi_smmu_config_build',
            'gta4l_wifi_ce_desc_build',
            'gta4l_wifi_htc_service_map',
            'gta4l_wifi_htc_parse_ready',
            'gta4l_wifi_htc_parse_connect',
            'gta4l_wifi_htc_build_send',
            'gta4l_wifi_htc_parse_rx',
            'gta4l_wifi_wmi_parse_service_ready',
            'gta4l_wifi_wmi_build_init',
            'gta4l_wifi_wmi_build_start_scan',
            'gta4l_wifi_wmi_parse_mgmt_rx',
            'gta4l_wifi_htt_build_frag_bank',
            'gta4l_wifi_htt_build_rx_ring',
            'gta4l_wifi_htt_rx_ring_fill',
            'gta4l_wifi_htt_parse_version'):
        assert needle in header and needle in core + header, needle
    for needle in (
            '#define GTA4L_WIFI_SMMU_REG_SMR(index)',
            '#define GTA4L_WIFI_SMMU_REG_S2CR(index)',
            '#define GTA4L_WIFI_SMMU_SMR_VALID (1u << 31)',
            '#define GTA4L_WIFI_SCM_OWNER_SIP 2u',
            '#define GTA4L_WIFI_SCM_SVC_INFO 0x06u',
            '#define GTA4L_WIFI_SCM_SVC_PIL 0x02u',
            '#define GTA4L_WIFI_SCM_PAS_IS_SUPPORTED 0x07u',
            '#define GTA4L_WIFI_SCM_INTERRUPTED 1',
            '#define GTA4L_WIFI_RPM_TOC_MAGIC 0x67727430u',
            '#define GTA4L_WIFI_SMP2P_ITEM_BYTES',
            '#define GTA4L_WIFI_SCM_PAS_INIT_IMAGE 0x01u',
            '#define GTA4L_WIFI_SCM_PAS_MEM_SETUP 0x02u'):
        assert needle in header, needle

    # The core stays portable: no IOKit/XNU/Linux headers or allocation.
    assert core.count('#include') == 2, 'core must include only its header and string.h'
    assert '#include "Gta4lWifiCore.h"' in core
    assert '#include <string.h>' in core
    for banned in ('IOKit', 'mach/', 'sys/', 'linux/', 'panic(', 'malloc(',
                   'calloc(', 'realloc(', 'free(', '/dev/pmem'):
        assert banned not in core, banned
    assert '0x003d3000' not in header + core
    assert '0x003d3000' not in test_c
    # SMEM parser rejects other host pairs before reading a partition.
    assert 'GTA4L_WIFI_SMEM_HOST_GLOBAL' in core
    assert 'GTA4L_WIFI_SMEM_HOST_MODEM' in core
    assert 'GTA4L_WIFI_UNSUPPORTED' in core

    # W1/W2 adapter: opt-in via gta4l-wifi=1 (read-only) or =2 (MPSS boot),
    # default-off diagnostic on 17/18. The W1 section stays read-only; W2 writes are confined to the
    # RPM/SMP2P/module loader path below.
    mpss = MPSS.read_text()
    net_cpp = NET_CPP.read_text()
    net_h = NET_H.read_text()
    dts = DTS.read_text()
    emmc = EMMC.read_text()
    build = BUILD.read_text()
    patch = PATCH.read_text()
    board = BOARD.read_text()
    defconfig = DEFCONFIG.read_text()
    for needle in (
            'GTA4L_WIFI_ARG "gta4l-wifi"',
            '#ifndef GTA4L_WIFI_DEFAULT_MODE',
            '#define GTA4L_WIFI_DEFAULT_MODE 0u',
            'unsigned int mode = GTA4L_WIFI_DEFAULT_MODE;',
            'GTA4L-WIFI',
            'PE_parse_boot_argn',
            'kernel_thread_start',
            'IOSleep(8000)',
            'gta4l_log_flush_now',
            'ml_io_map',
            'GTA4L_WIFI_SMEM_BASE',
            'GTA4L_WIFI_SMMU_BASE',
            'gta4l_wifi_smem_parse_layout',
            'gta4l_wifi_smem_find_item',
            'GTA4L_WIFI_SMP2P_ITEM_IN',
            'GTA4L_WIFI_GLINK_ITEM_DESC',
            'gta4l_wifi_smmu_scan_init',
            'gta4l_wifi_smmu_scan_smr',
            'gta4l_wifi_smmu_scan_cb',
            'gta4l_wifi_smmu_scan_finish',
            'gta4l_wifi_scm_is_call_available',
            'gta4l_wifi_scm_pas_supported',
            'gta4l_wifi_scm_result_supported',
            'GTA4L_WIFI_MPSS_PAS_ID',
            'GTA4L_WIFI_SCM_INTERRUPTED',
            'smem status=', 'smmu-hdr', 'smmu-scan',
            'tz info-pil-supported', 'tz pas-supported',
            'mode != 1u && mode != 2u && mode != 3u && mode != 4u',
            'mode == 3u || mode == 4u', 'wp_w4_enable = (mode == 4u || mode == 5u)',
            'GTA4L_DDR_MAX_ARG', 'wp_ddr_max',
            'gta4l_wifi_probe_start'):
        assert needle in mpss, needle
    w2_marker = '/* ---- W2 MPSS boot: RPM votes, modem firmware and TZ PAS'
    w3_marker = '/* ---- W3 MPSS GLINK / QRTR / rmtfs / WLFW service'
    assert w2_marker in mpss
    assert w3_marker in mpss
    w1_code = mpss.split(w2_marker, 1)[0]
    w23_code = mpss.split(w2_marker, 1)[1]
    w2_before_w3 = w23_code.split(w3_marker, 1)[0]
    w3_and_run = w23_code.split(w3_marker, 1)[1]
    run_marker = 'static void\nwp_run_w2(int with_w3)'
    assert run_marker in w3_and_run
    w3_code, run_tail = w3_and_run.split(run_marker, 1)
    w2_code = w2_before_w3 + run_marker + run_tail
    w4_marker = '/* ---- W4 stage-1 SMMU'
    assert w4_marker in w3_code
    w3_pre_w4, w4_and_run = w3_code.split(w4_marker, 1)
    wp_w3_run_marker = 'static int\nwp_w3_run(struct wp_w2_state *w2, struct wp_w3_state *w3)'
    assert wp_w3_run_marker in w4_and_run
    w4_code, w3_run_rest = w4_and_run.split(wp_w3_run_marker, 1)
    w3_code = w3_pre_w4 + wp_w3_run_marker + w3_run_rest
    for label, code in (('W1', w1_code), ('W2', w2_code),
                        ('W3', w3_code), ('W4', w4_code)):
        code = re.sub(r'/\*.*?\*/', '', code, flags=re.S)
        code = re.sub(r'//[^\n]*', '', code)
        for banned in ('0x003d3000', '3d3000', 'TCSR', 'tcsr',
                       'reboot', 'PE_halt',
                       'ADSP', 'SLPI', 'CDSP', '/dev/pmem'):
            assert banned not in code, (label, banned)
    w1_clean = re.sub(r'/\*.*?\*/', '', w1_code, flags=re.S)
    w1_clean = re.sub(r'//[^\n]*', '', w1_clean)
    for banned in ('0x045f0000', '0x06080000', '0x4ab00000',
                   '0x51900000', 'PAS_INIT_IMAGE', 'PAS_MEM_SETUP',
                   'gta4l_wifi_rpm_build', 'gta4l_wifi_wlfw',
                   'gta4l_wifi_qrtr', 'ml_io_map('):
        assert banned not in w1_clean, banned
    # No MMIO store in the W1 adapter; only SMC reads and register reads.
    assert not re.search(r'\*\s*\(\s*volatile[^)]*\)\s*=', w1_clean)
    assert not re.search(r'\b(wp|gta4l)_write', w1_clean)
    assert 'smc #0' in mpss
    for needle in (
            'GTA4L_WIFI_RPM_MSG_RAM_BASE',
            'GTA4L_WIFI_APCS_GLB_BASE',
            'GTA4L_WIFI_MODEM_REGION_BASE',
            'gta4l_wifi_rpm_toc_parse',
            'gta4l_wifi_rpm_glink_init',
            'gta4l_wifi_rpm_glink_start',
            'gta4l_wifi_rpm_glink_open',
            'gta4l_wifi_rpm_glink_send',
            'gta4l_wifi_rpm_glink_poll',
            'gta4l_wifi_gpt_find',
            'gta4l_wifi_fat_mount(&w2->io',
            'gta4l_wifi_fat_read_pinned',
            'w2->io.read = wp_fw_read_cb',
            'gta4l_wifi_mdt_parse',
            'gta4l_wifi_mdt_segment_place',
            'gta4l_wifi_scm_pas_init_image',
            'gta4l_wifi_scm_pas_mem_setup',
            'gta4l_wifi_scm_pas_auth_and_reset',
            'gta4l_wifi_scm_call_ok',
            'gta4l_wifi_smem_alloc_uncached',
            'gta4l_wifi_smp2p_build_outbound',
            'gta4l_wifi_modem_pin_find',
            'ml_io_map_unmappable',
            'ml_io_unmap',
            'w2->modem',
            'w2->smem',
            'w2->rpm',
            'w2->apcs',
            'IOMallocContiguous',
            'IOFreeContiguous',
            'FlushPoC_DcacheRegion',
            'gta4l_emmc_wifi_ready',
            'gta4l_emmc_wifi_read',
            'fw-gpt', 'fw-fat', 'fw-mdt', 'fw-seg',
            'rpm-toc', 'rpm-vote', 'rpm-resp',
            'wp_w2_rpm_vote_both', 'handoff-qdss', 'handoff-snoc-periph',
            'handoff-cnoc', 'handoff-snoc', 'handoff-snoc-lpass',
            'handoff-mmnrt', 'handoff-mmrt', 'handoff-qup', 'handoff-ipa',
            'handoff-ce1', 'handoff-bimc', 'scaling',
            'GTA4L_WIFI_RPM_RES_ID_SCALING', 'GTA4L_WIFI_RPM_RATE_MAX',
            'GTA4L_WIFI_RPM_KEY_RATE', 'GTA4L_WIFI_RPM_DDR_MAX_KHZ',
            'wp_ddr_max',
            'pas-init',
            'pas-mem-setup', 'pas-auth', 'mpss-state', 'mpss-ready',
            'smp2p out'):
        assert needle in w2_code, needle
    for banned in ('"apnhlos"', '"fsg"', '"fsc"', '"modemst1"',
                   '"modemst2"', '"persist"', '"RECOVERY"', '"EFS"'):
        assert banned not in w2_code, banned
    # W3 layer: GLINK/QRTR/rmtfs/WLFW over the booted MPSS, with the fixed
    # guarded rmtfs window assigned to HLOS+MSS+NAV and EFS/BDF preloaded.
    for needle in (
            '#define WP_W3_RMTFS_BASE 0x4a800000u',
            '#define WP_W3_RMTFS_GUARD 0x1000u',
            'WP_W3_RMTFS_MAP_SIZE',
            '#define WP_W3_RMTFS_WCOMB 0x6u',
            '#define WP_W3_RMTFS_LOG_MAX 16u',
            'GTA4L_WIFI_VMID_NAV',
            'wp_w3_ranges_overlap',
            'wp_w3_rmtfs_clear',
            'ml_io_map_unmappable',
            'ml_io_unmap',
            'w3-rmtfs region busy',
            'w3-mpss',
            'WP_W3_QRTR_TRACE_MAX',
            'GTA4L_WIFI_GLINK_ITEM_DESC',
            'GTA4L_WIFI_GLINK_ITEM_TX',
            'GTA4L_WIFI_GLINK_ITEM_RX',
            'gta4l_wifi_glink_init',
            'gta4l_wifi_glink_config_intents',
            'gta4l_wifi_glink_start',
            'gta4l_wifi_glink_send',
            'gta4l_wifi_glink_request_intent',
            'gta4l_wifi_glink_poll',
            'gta4l_wifi_rmtfs_init',
            'gta4l_wifi_rmtfs_add_file',
            'gta4l_wifi_rmtfs_handle',
            'gta4l_wifi_scm_assign_mem',
            'gta4l_wifi_wlfw_ind_register',
            'gta4l_wifi_wlfw_host_cap',
            'gta4l_wifi_wlfw_msa_info',
            'gta4l_wifi_wlfw_msa_ready',
            'gta4l_wifi_wlfw_parse_cap',
            'gta4l_wifi_wlfw_bdf_download',
            'gta4l_wifi_wlfw_cal_report',
            'gta4l_wifi_wlfw_wlan_cfg',
            'gta4l_wifi_wlfw_wlan_mode',
            'gta4l_wifi_qrtr_build',
            'gta4l_wifi_qrtr_parse',
            'gta4l_wifi_qrtr_parse_server',
            'gta4l_wifi_fat_read_pinned',
            'wp_fw_read_cb',
            'FlushPoC_DcacheRegion',
            'GTA4L_WIFI_SERVLOC_SERVICE',
            'GTA4L_WIFI_TFTP_SERVICE',
            'WP_W3_QRTR_PORT_PD',
            'WP_W3_QRTR_PORT_TFTP',
            'wp_w3_servloc_rx',
            'wp_w3_tftp_rx',
            'wp_w3_tftp_poll',
            'w3-tftp', 'servloc',
            'w3-efs', 'w3-bdf', 'w3-assign', 'w3 glink-up',
            'wlfw-mission', 'rmtfs op=', 'qrtr server',
            'modem_pr/mcfg/configs', 'wp_w3_mcfg_specs',
            'w3-tftp miss', 'w3-tftp unlink'):
        assert needle in w3_code, needle
    for needle in ('"apnhlos"', '"fsg"', '"fsc"', '"modemst1"',
                   '"modemst2"'):
        assert needle in w3_code, needle
    for banned in ('"RECOVERY"', '"EFS"', '"sec_efs"', '"persist"',
                   '"misc"', 'gta4l_emmc_wifi_write',
                   'IOMallocContiguous(WP_W3_RMTFS_SIZE',
                   'IOFreeContiguous(w3->shared',
                   'FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)w3->shared'):
        assert banned not in w3_code, banned
    assert 'qrtr_trace <= 48u' not in w3_code
    assert 'WP_W3_QRTR_TRACE_MAX' in w3_code
    # W4 layer: real qsmmu-v500 stage-1 CB over a bounded IOVA pool,
    # polled CE/HTC/WMI-TLV/HTT and one passive scan. No bypass or GIC.
    for needle in (
            '#define WP_W4_CE_MAP_BASE',
            '#define WP_W4_CE_MAP_BYTES 0x0000d000u',
            '#define WP_W4_SHADOW_MAP_BASE',
            '#define WP_W4_POOL_FLAGS 6u',
            '#define WP_W4_TABLES_ALLOC 0x00007000u',
            '#define WP_W4_SCAN_TIMEOUT_MS 15000u',
            'gta4l_wifi_smmu_config_build',
            'gta4l_wifi_smmu_init',
            'gta4l_wifi_smmu_map',
            'GTA4L_WIFI_SMMU_IOVA_BASE',
            'GTA4L_WIFI_SMMU_DMA_MAX_BYTES',
            'GTA4L_WIFI_SMMU_DEFAULT_ATTR',
            'GTA4L_WIFI_SMMU_CB_SCTLR',
            'config.sctlr',
            'GTA4L_WIFI_SMMU_CB_S1_TLBIASID',
            'gta4l_wifi_ce_host_cfg',
            'gta4l_wifi_ce_desc_build',
            'wp_w4_ce_poll',
            'poll=1',
            'gta4l_wifi_htc_parse_ready',
            'gta4l_wifi_htc_parse_connect',
            'gta4l_wifi_htc_build_send',
            'gta4l_wifi_htc_parse_rx',
            'gta4l_wifi_wmi_parse_service_ready',
            'gta4l_wifi_wmi_build_init',
            'gta4l_wifi_wmi_build_start_scan',
            'gta4l_wifi_wmi_parse_mgmt_rx',
            'gta4l_wifi_htt_build_version',
            'gta4l_wifi_htt_build_frag_bank',
            'gta4l_wifi_htt_build_rx_ring',
            'gta4l_wifi_htt_build_aggr',
            'gta4l_wifi_htt_rx_ring_fill',
            'GTA4L_WIFI_WMI_CHANNELS',
            'wp_w4_start', 'wp_w4_step', 'wp_w4_cleanup',
            'ml_io_map_unmappable', 'ml_io_unmap',
            'ml_io_unmap((vm_offset_t)(uintptr_t)w4->smmu',
            'ml_io_unmap((vm_offset_t)(uintptr_t)w4->regs',
            'ml_io_unmap((vm_offset_t)(uintptr_t)w4->shadow',
            'ml_io_unmap((vm_offset_t)(uintptr_t)w4->pool',
            'w4 smmu prog', 'w4 ce up', 'w4 htc ready',
            'w4 wmi service-ready', 'w4 wmi ready',
            'w4 wmi commands sent=', 'w4 scan start',
            'w4 %s t=%u', 'final', 'w4 scan mgmt=', 'w4 link ce',
            'wp_w4_smmu_disable', 'w4 cleanup'):
        assert needle in w4_code, needle
    assert 'GTA4L_WIFI_LOG("w4 start' in w4_code or 'GTA4L_WIFI_LOG("w4 start' in w4_code
    assert 'mode=scan' in w4_code
    assert 'armcpu_spi_attach' not in w4_code
    assert 'GICD' not in w4_code and 'gicd' not in w4_code
    assert 'wp_w4_enable' in mpss
    assert 'wp_w4_cleanup(&wp_w4);' in w3_code
    w4_clean = re.sub(r'/\*.*?\*/', '', w4_code, flags=re.S)
    w4_clean = re.sub(r'//[^\n]*', '', w4_clean)
    for log_call in re.findall(r'GTA4L_WIFI_LOG\((.*?)\);', w4_clean,
                               flags=re.S):
        lower = log_call.lower()
        for banned in ('ssid', 'bssid', 'mac', 'w4->mac'):
            assert banned not in lower, (banned, log_call)
    # W4 is gated behind mode 4 and restores the SMMU SMR/S2CR it borrows.
    assert 'orig_smr' in w4_code and 'orig_s2cr' in w4_code
    assert 'orig_cbar' in w4_code and 'orig_cba2r' in w4_code
    # Every Wi-Fi MMIO mapping must stay out of the fixed 8 MiB io_submap
    # (ml_io_map) and be released by ml_io_unmap.
    for code in (mpss, net_cpp):
        assert 'ml_io_map(' not in code
    assert 'ml_io_map_unmappable' in mpss and 'ml_io_unmap' in mpss
    assert 'GTA4L_WIFI_GLINK_MAX_PENDING' in header
    assert 'GTA4L_WIFI_GLINK_POLL_MAX' in core
    assert 'GTA4L_WIFI_TRACE' in mpss
    assert 'gta4l_emmc_wifi_write' not in mpss
    # W5 layer: en0, Apple80211, station join and WPA2-Personal behind
    # gta4l-wifi=5. The registry classes derive from the original prelinked
    # IONetworkingFamily; its IONetworkStack personality is removed before
    # IOBSD and the original IONetworkStackUserClient instance is used.
    for needle in (
            '#ifdef __cplusplus', 'extern "C" {', 'struct nw_bss_info',
            'struct nw_wifi_status', 'struct nw_wifi_events',
            'NW_STA_OFF', 'NW_STA_IDLE', 'NW_STA_SCANNING',
            'NW_STA_AUTH', 'NW_STA_ASSOC', 'NW_STA_KEYS', 'NW_STA_UP',
            'NW_RES_OK', 'NW_RES_NOT_FOUND', 'NW_RES_TIMEOUT',
            'NW_RES_REJECTED', 'NW_RES_BAD_KEY', 'NW_RES_UNSUPPORTED',
            'NW_RES_FAILED', 'nw_wifi_set_events', 'nw_wifi_scan',
            'nw_wifi_bss_count', 'nw_wifi_bss_get', 'nw_wifi_connect',
            'nw_wifi_disconnect', 'nw_wifi_tx', 'nw_wifi_status_get',
            'gta4l_wifi_board_mac', 'gta4l_wifi_net_start',
            'gta4l_wifi_net_log'):
        assert needle in net_h, needle
    for needle in (
            'Gta4lWifiNet.h', 'IOKit/IOService.h', 'sys/kpi_mbuf.h',
            'OSMetaClass::preModLoad', 'OSMetaClass::postModLoad',
            'gta4l_wifi_net_static_init', '__GLOBAL__sub_I_Gta4lWifiNet.cpp',
            'IO80211Controller', 'IO80211Interface', 'IONetworkInterface',
            'IONetworkStack', 'IONetworkStackUserClient',
            'OSDefineMetaClassAndStructors', 'ifnet_allocate_extended',
            'ifnet_attach', 'bpf_attach', 'DLT_EN10MB', 'bpf_tap_in',
            'bpf_tap_out', 'ifnet_input', 'SIOCSA80211', 'SIOCGA80211',
            'mac-address-wifi0', 'local-mac-address', '/arm-io/wlan',
            '/chosen', 'unique-chip-id', '0xcbf29ce484222325ull',
            '0x100000001b3ull', 'sizeof(scan_result) == 1164',
            'sizeof(assoc_request) == 592',
            'sizeof(assoc_request27) == 656',
            'sizeof(channels_list) == 4824', 'sizeof(link_event) == 32',
            'gta4l_wifi_board_mac', 'gta4l_wifi_net_start',
            'OriginalIONetworkingABI.h', 'OSKextLoadKextWithIdentifier',
            'com.apple.iokit.IONetworkingFamily',
            'kIONetworkStackUserClientReplaced', 'Gta4lNetworkStack',
            'Gta4lNetworkStackUserClient', 'gta4l_stack_client',
            'IOService::serializeProperties', 'original178',
            'rq.req_len != 900', 'answer_bytes(rq, out.raw, 19)',
            'case kChannelsInfo', 'NativeSandboxGrantProcess'):
        assert needle in net_cpp, needle
    assert 'Gta4lWifiNet.cpp' in build
    assert 'Gta4lWifiNet.h' in build
    assert 'CXX_RECORD' in build and 'IOPlatformExpert.cpo.json' in build
    assert 'llvm-objcopy' in build
    assert '--remove-section=__DATA,__mod_init_func' in build
    assert '--globalize-symbol=__GLOBAL__sub_I_Gta4lWifiNet.cpp' in build
    assert 'com.apple.iokit.IONetworkingFamily' in net_cpp
    assert board.count('"com.apple.iokit.IONetworkingFamily"') == 2
    assert 'network-original-bindings.S' in build
    assert 'network-original-21H461-bindings.S' in build
    assert 'OriginalIONetworkingABI.h' in build
    assert 'network-original.json' in build
    assert 'network-original-21H461.json' in build
    assert "BUILD_ID = '21H461'" in build
    abi = (ROOT / 'package' / 'OriginalIONetworkingABI.h').read_text()
    assert 'class IONetworkInterface' in abi and 'class IONetworkStack' in abi
    assert 'kIONetworkStackUserClientSlots = 186' in abi
    assert '{44, 86, 170, 172, 173}' in abi
    abi_classes = None
    for build_name, bindings_name, json_name, sha, text_sha in (
            ('22H390', 'network-original-bindings.S',
             'network-original.json',
             '6cbf58bc00841c3e76af9c6731a6435a788088b9497c0cd8d675b37fceb0e028',
             '7e90383f3e106a974cc46cd81cb3f236b915a5f208d787471fb44f5ddca26025'),
            ('21H461', 'network-original-21H461-bindings.S',
             'network-original-21H461.json',
             'f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7',
             '84482be879cb943c843b7525520a85ce9e58527033fb3b869cbe96a7186fa76d')):
        bindings = (ROOT / 'package' / bindings_name).read_text()
        abi_json = json.loads((ROOT / 'package' / json_name).read_text())
        assert abi_json['kernelcache_sha256'] == sha, build_name
        assert abi_json['family_text_sha256'] == text_sha, build_name
        if abi_classes is None:
            abi_classes = abi_json['classes']
        assert abi_json['classes'] == abi_classes, build_name
        assert '.set __ZN14IONetworkStackC2EPK11OSMetaClass,' in bindings, build_name
        assert '.set __ZTV18IONetworkInterface,' in bindings, build_name
    for label, patch_path, series_text, entry in (
            ('22H390', ROOT / 'patches/xnu-11417/gta4l-wifi-network-family.patch',
             SERIES18[1].read_text(),
             'device:patches/xnu-11417/gta4l-wifi-network-family.patch'),
            ('21H461', ROOT / 'patches/xnu-10063/gta4l-wifi-network-family.patch',
             SERIES17[0].read_text(),
             'device:patches/xnu-10063/gta4l-wifi-network-family.patch')):
        family_patch = patch_path.read_text()
        for needle in ('iocatalogue_original_network_stack', 'gIOClassKey.get()',
                       'strcmp(cls->getCStringNoCopy(), "IONetworkStack")',
                       'uniquePersonalityProperties(personality);',
                       'uniquePersonalityProperties(thisNewPersonality);'):
            assert needle in family_patch, (label, needle)
        assert entry in series_text, label
    for label, patch_path, series_text, entry, version, sdk, xcode, xcode_build, os_build in (
            ('22H390', ROOT / 'patches/xnu-11417/gta4l-interface-namer.patch',
             SERIES18[1].read_text(),
             'device:patches/xnu-11417/gta4l-interface-namer.patch',
             '18.7', '22H368', '1630', '16E6052g', '23A344014'),
            ('21H461', ROOT / 'patches/xnu-10063/gta4l-interface-namer.patch',
             SERIES17[0].read_text(),
             'device:patches/xnu-10063/gta4l-interface-namer.patch',
             '17.7', '21H442', '1500', '15E6079e', '22A380019')):
        ifnamer_patch = patch_path.read_text()
        for needle in ('WaitStackTimeout', 'WaitQuietTimeout',
                       'native_interface_namer_prepare', '_CodeSignature',
                       'GTA4L-IFNAMER: stage=%d status=%d plist=%lld'):
            assert needle in ifnamer_patch, (label, needle)
        match = re.search(r'native_interface_namer_plist\[\] = \{(.*?)\};',
                          ifnamer_patch, re.S)
        assert match, label
        blob = bytes(int(x, 16) for x in
                     re.findall(r'0x([0-9a-fA-F]{2})', match.group(1)))
        plist = plistlib.loads(blob)
        assert plist['WaitQuietTimeout'] == 10.0 and plist['WaitStackTimeout'] == 5.0
        assert plist['DTPlatformVersion'] == version, (label, plist)
        assert plist['DTSDKBuild'] == sdk and plist['DTPlatformBuild'] == sdk
        assert plist['DTXcode'] == xcode and plist['DTXcodeBuild'] == xcode_build
        assert plist['BuildMachineOSBuild'] == os_build
        assert plist['MinimumOSVersion'] == version
        assert entry in series_text, label
    assert 'gta4l-interface-namer.patch' in SERIES18[1].read_text()
    assert 'device:patches/xnu-10063/gta4l-interface-namer.patch' in (
        SERIES17[0].read_text())
    assert 'device:patches/xnu-10063/gta4l-wifi-supplicant-mount.patch' in (
        SERIES17[0].read_text())
    for series in SERIES17:
        assert 'device:patches/xnu/gta4l-wifi-probe.patch' in series.read_text()
    supplicant17 = (ROOT / 'patches/xnu-10063' /
                    'gta4l-wifi-supplicant-mount.patch').read_text()
    supplicant18 = (ROOT / 'patches/xnu-11417' /
                    'gta4l-wifi-supplicant-mount.patch').read_text()
    for needle in ('gta4l_wifi_supplicant_prepare', 'native_ram_block_gpu_addon',
                   '/System/Library/xpc', '/usr/libexec/unixnu-wpa_supplicant',
                   'GTA4L-WIFI-SUPP:', 'native_gpu_addon_prepare(p, scratch);'):
        assert needle in supplicant17 and needle in supplicant18, needle
    assert 'uint32_t wifi_mode = 5;' in supplicant18
    assert '(void)PE_parse_boot_argn("gta4l-wifi", &wifi_mode, sizeof(wifi_mode));' in supplicant18
    assert 'uint32_t wifi_mode = 0;' in supplicant17
    union_patch = (ROOT / 'patches' / 'xnu-11417' /
                   'gta4l-union-one-volume.patch').read_text()
    assert '(mp->mnt_flag & MNT_VISFLAGMASK) & ~MNT_UNION' in union_patch
    union17 = (ROOT / 'patches' / 'xnu' /
               'gta4l-union-statfs-fsid.patch').read_text()
    assert '(mp->mnt_flag & MNT_VISFLAGMASK) & ~MNT_UNION' in union17
    assert 'sfs->f_fsid = mp->mnt_vnodecovered->v_mount->mnt_vfsstat.f_fsid;' in union17
    assert 'compatible = "qcom,wcn3990-wifi"' in dts
    assert 'unixnu,adt-name = "wlan"' in dts
    assert 'status = "okay"' in dts
    w5_marker = '/* ---- W5 network side, station join and WPA2-Personal'
    assert w5_marker in w4_code
    w5_and_tail = w4_code.split(w5_marker, 1)[1]
    w4_report_marker = 'static void\nwp_w4_smmu_report_faults'
    assert w4_report_marker in w5_and_tail
    w5_code = w5_marker + w5_and_tail.split(w4_report_marker, 1)[0]
    for label, code in (('W4', w4_code), ('W5', w5_code)):
        clean = re.sub(r'/\*.*?\*/', '', code, flags=re.S)
        clean = re.sub(r'//[^\n]*', '', clean)
        for banned in ('0x003d3000', '3d3000', 'TCSR', 'tcsr',
                       'reboot', 'PE_halt', 'ADSP', 'SLPI', 'CDSP',
                       '/dev/pmem', 'SCTLR.M=0'):
            assert banned not in clean, (label, banned)
    for needle in (
            '#define WP_W5_BSS 96u', '#define WP_W5_TX_SLOTS 256u',
            '#define WP_W5_TX_SLOT 2048u', '#define WP_W5_MGMT_SLOTS 8u',
            '#define WP_W5_MGMT_SLOT 1024u', '#define WP_W5_CMDS 24u',
            '#define WP_W5_FRAG_DESC',
            '#define WP_W5_BSS_MAX_AGE_MS 60000u',
            'wp_w5_init', 'wp_w5_prepare', 'wp_w5_htt_message',
            'wp_w5_wmi_event', 'wp_w5_mgmt_rx', 'wp_w5_step',
            'wp_w5_after_scan', 'wp_w5_bss_note', 'wp_w5_join_step',
            'wp_w5_eapol', 'wk_sha1', 'wk_hmac', 'wk_prf', 'wk_pmk',
            'wk_unwrap', 'wp_w5_tx_put', 'wp_w5_ce_send_gather',
            'wp_w5_rsn_prepare', 'wp_w5_send_peer_delete',
            'wp_w5_on_radio_failed', 'nw_wifi_set_events',
            'nw_wifi_scan', 'nw_wifi_bss_count', 'nw_wifi_bss_get',
            'nw_wifi_connect', 'nw_wifi_disconnect', 'nw_wifi_tx',
            'nw_wifi_status_get'):
        assert needle in w5_code, needle
    for needle in (
            'wp_w4_enable = (mode == 4u || mode == 5u) ? 1 : 0;',
            'wp_w5_enable = (mode == 5u) ? 1 : 0;',
            'w4->w5 = wp_w5_enable != 0 ? 1u : 0u;',
            'mode != 1u && mode != 2u && mode != 3u && mode != 4u &&',
            'mode != 5u', 'WP_W4_PH_W5_ACTIVE',
            'gta4l_wifi_board_mac(wp_w5_boot_mac)',
            'gta4l_wifi_net_start(wp_w5_boot_mac)',
            'wp_w5_on_radio_failed();'):
        assert needle in mpss, needle
    assert 'mode == 4u' in mpss and 'mode == 5u' in mpss
    assert 'gta4l_wifi_net_start' in mpss
    # W5 logging must never print network names, addresses or credentials.
    w5_clean = re.sub(r'/\*.*?\*/', '', w5_code, flags=re.S)
    w5_clean = re.sub(r'//[^\n]*', '', w5_clean)
    w5_clean = re.sub(r'^#define WP_W5_TRACE.*$', '', w5_clean, flags=re.M)
    for call in re.findall(
            r'(?:WP_W5_TRACE|GTA4L_WIFI_(?:LOG|TRACE))\((.*?)\);',
            w5_clean, flags=re.S):
        lower = call.lower()
        for banned in ('ssid', 'bssid', 'mac', 'pass', 'pmk', 'ptk',
                       'nonce', 'key[', 'wj_req'):
            assert banned not in lower, (banned, call)
    for call in re.findall(r'\blog\((.*?)\);', net_cpp, flags=re.S):
        lower = call.lower()
        for allowed in ('a.ssid_length', 'a.key_length', 'a.key_cipher',
                        'hasbssid'):
            lower = lower.replace(allowed, '')
        for banned in ('%s', 'req_data', 'ssid', 'bssid', 'mac', 'pass',
                       'pmk', 'ptk', 'nonce', 'key'):
            assert banned not in lower, (banned, call)
    # Raw eMMC firmware export is read-only and aligned.
    for needle in ('gta4l_emmc_wifi_ready', 'gta4l_emmc_wifi_read',
                   'firmwareRead'):
        assert needle in emmc, needle
    assert 'gta4l_emmc_wifi_write' not in emmc
    # Build script compiles both objects into the one archive and stays
    # behind the normal bsd_init compile record.
    for needle in ('Gta4lWifiCore.c', 'Gta4lWifiMpss.c',
                   'libGta4lWifi.a', 'bsd_init.o.json',
                   'gta4l_wifi_probe_start', 'network-original-bindings.S',
                   'Gta4lWifiNet.o'):
        assert needle in build, needle
    assert "DEFINES = ['-DGTA4L_WIFI_DEFAULT_MODE=5u'] if BUILD_ID == '22H390' else []" in build
    assert '*DEFINES' in build
    # 17/18 wiring; the default boot line keeps gta4l-wifi off.
    assert board.count('"build-gta4l-wifi.py"') == 2
    assert '"gta4l-wifi' not in board
    assert 'gta4l-wifi/libGta4lWifi.a' in defconfig
    assert 'gta4l-wifi/libGta4lWifi.a' in (
        ROOT / 'configs' / 'gta4l_defconfig').read_text()
    assert 'gta4l-wifi' not in DEFAULTS.read_text()
    for series in SERIES18:
        assert 'gta4l-wifi-probe.patch' in series.read_text(), series.name
    for series in SERIES17:
        assert 'gta4l-wifi-probe.patch' in series.read_text(), series.name
    assert 'gta4l_wifi_probe_start();' in patch
    assert 'gta4l_wifi_probe_start' in mpss
    # Build-arg buffer invariant must remain untouched.
    assert '1024u' in (ROOT / 'package' / 'Gta4lBootArgs.c').read_text()


def check_audit():
    audit = AUDIT.read_text()
    for name, (size, digest) in PINS.items():
        assert f'`{name}`' in audit, name
        assert digest in audit, name
        assert f'{size:,}' in audit or str(size) in audit, name
    rows = re.findall(
        r'^\| `(bdwlan[^`]*)` \| (\d+) \| `([0-9a-f]{64})` \|$',
        audit, flags=re.M)
    assert len(rows) == 37, len(rows)
    assert all(int(size) == 26328 for _, size, _ in rows)
    assert len({digest for _, _, digest in rows}) == 32
    # The plan must carry the corrected XO resource row.
    plan = PLAN.read_text()
    assert 'QCOM_SMD_RPM_CLK_BUF_A` (`RPM_SMD_XO_CLK_SRC`)' not in plan
    assert 'QCOM_SMD_RPM_MISC_CLK' in plan


def check_binary(binary):
    result = run([binary])
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    match = re.search(r'^PASS gta4l wifi core \((\d+) checks\)$',
                      result.stdout, flags=re.M)
    if not match or int(match.group(1)) < 300:
        raise SystemExit('unexpected core test output: ' + result.stdout)
    pins = run([binary, '--pin-hex'])
    if pins.returncode != 0:
        raise SystemExit(pins.stdout + pins.stderr)
    seen = {}
    for line in pins.stdout.splitlines():
        name, size, digest = line.split()
        seen[name.lower()] = (int(size), digest)
    if seen != PINS:
        raise SystemExit(f'pin manifest mismatch: {seen!r}')


ADAPTER_STUBS = {
    'sys/types.h': """#ifndef TEST_SYS_TYPES_H
#define TEST_SYS_TYPES_H
#include_next <sys/types.h>
#include <stdint.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef void *vm_map_t;
typedef void *thread_t;
typedef int wait_result_t;
typedef int kern_return_t;
typedef unsigned int boolean_t;
#define KERN_SUCCESS 0
#endif
""",
    'pexpert/pexpert.h': """#ifndef TEST_PEXPERT_H
#define TEST_PEXPERT_H
#include <stdint.h>
typedef struct {
    unsigned long v_baseAddr, v_rowBytes, v_width, v_height, v_depth;
} PE_Video;
typedef struct {
    int initialized;
    PE_Video video;
    void *bootArgs;
} PE_state_t;
typedef struct {
    uint64_t physBase;
    uint64_t memSize;
} boot_args;
extern PE_state_t PE_state;
int PE_current_console(PE_Video *info);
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
    'kern/debug.h': """#ifndef TEST_KERN_DEBUG_H
#define TEST_KERN_DEBUG_H
int kprintf(const char *format, ...);
#endif
""",
    'kern/clock.h': """#ifndef TEST_KERN_CLOCK_H
#define TEST_KERN_CLOCK_H
#include <stdint.h>
void clock_get_uptime(uint64_t *abstime);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *nanoseconds);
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
    'sys/random.h': """#ifndef TEST_SYS_RANDOM_H
#define TEST_SYS_RANDOM_H
void read_frandom(void *buffer, unsigned int numBytes);
#endif
""",
}


def check_adapter(scratch):
    include = scratch / 'adapter-include'
    for name, text in ADAPTER_STUBS.items():
        path = include / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
    binary = scratch / 'test-wifi-adapter'
    command = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
               '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
               '-I', str(include), '-I', str(ROOT / 'package'),
               str(CORE), str(CTL_C), str(ADAPTER_TEST), '-o', str(binary)]
    result = run(command)
    if result.returncode != 0:
        raise SystemExit('adapter compile failed:\n' + result.stdout +
                         result.stderr)
    result = run([str(binary)])
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    if not re.search(r'^PASS gta4l wifi adapter \(\d+ checks\)$',
                     result.stdout, flags=re.M):
        raise SystemExit('unexpected adapter test output: ' + result.stdout)


def check_inventory(scratch):
    plain = scratch / 'plain'
    plain.mkdir()
    (plain / 'bdwlan.test').write_bytes(b'abc')
    result = run([sys.executable, '-B', str(INVENTORY), str(plain)])
    if result.returncode != 0:
        raise SystemExit(result.stdout + result.stderr)
    expected = ('bdwlan.test\t3\t'
                'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad'
                '\tUNPINNED')
    assert result.stdout.strip() == expected, result.stdout
    bad = scratch / 'bad'
    bad.mkdir()
    (bad / 'bdwlan.bin').write_bytes(b'not pinned')
    result = run([sys.executable, '-B', str(INVENTORY), str(bad)])
    assert result.returncode != 0 and 'MISMATCH' in result.stdout
    result = run([sys.executable, '-B', str(INVENTORY),
                  '--require-known', str(plain)])
    assert result.returncode != 0 and 'missing pinned' in result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    inputs = [HEADER, CORE, CTL_H, CTL_C, MPSS, NET_CPP, NET_H, DTS, TEST_C,
              ADAPTER_TEST, BUILD, PATCH, INVENTORY, AUDIT, PLAN, BOARD,
              DEFCONFIG, DEFAULTS, *SERIES18, *SERIES17,
              ROOT / 'configs' / 'gta4l_defconfig',
              ROOT / 'package' / 'OriginalIONetworkingABI.h',
              ROOT / 'package' / 'network-original-bindings.S',
              ROOT / 'package' / 'network-original.json',
              ROOT / 'package' / 'network-original-21H461-bindings.S',
              ROOT / 'package' / 'network-original-21H461.json',
              ROOT / 'patches' / 'xnu-10063' / 'gta4l-interface-namer.patch',
              ROOT / 'patches' / 'xnu-10063' / 'gta4l-wifi-network-family.patch',
              ROOT / 'patches' / 'xnu-10063' / 'gta4l-wifi-supplicant-mount.patch']
    for path in inputs:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    check_static()
    check_audit()
    with tempfile.TemporaryDirectory(prefix='gta4l-wifi-') as temp:
        scratch = Path(temp)
        binary = scratch / 'test-wifi-core'
        command = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                   '-pedantic', '-fsanitize=address,undefined',
                   '-fno-omit-frame-pointer', '-I', str(ROOT / 'package'),
                   str(CORE), str(TEST_C), '-o', str(binary)]
        result = run(command)
        if result.returncode != 0:
            raise SystemExit('compile failed:\n' + result.stdout + result.stderr)
        check_binary(binary)
        check_adapter(scratch)
        check_inventory(scratch)
    print('PASS gta4l wifi host core + W1/W2/W3/W4/W5 wiring (static, ASan/UBSan '
          'wire and adapter tests, fuzz, pins, audit, inventory)')


if __name__ == '__main__':
    main()
