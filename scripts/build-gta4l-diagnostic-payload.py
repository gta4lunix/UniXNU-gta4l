#!/usr/bin/env python3
"""Build a gta4l diagnostic payload with an explicit raw-ramdisk contract.

The tracked board.toml is never modified. A temporary copy is made, its
[payload] size is set to the requested diagnostic size, and
[payload.adt] packed_data_ramdisk is forced to false because the RAM-root
fixture is a raw N4KROOT image. The payload is built by the normal UniXNU
payload step and checked by scripts/check-gta4l-payload.py before it is copied
to --output or a manifest is written. The partobs, partcmp, partread, deblock,
breakup, sweep, consume and width personalities additionally require
--data-ramdisk-manifest naming the fs-timer-hold fixture, so the old
early-success-panic RAM-root fixture cannot be repackaged for the observation.
The widthhold personality maps to gta4l-emmc-block=3 gta4l-emmc-widthhold=1
and the widthpub personality maps to gta4l-emmc-block=3
gta4l-emmc-widthpub=1. The speed personality maps to gta4l-emmc-block=3
gta4l-emmc-speed=1 and also requires the fs-timer-hold fixture. The bulk
personality maps to gta4l-emmc-block=3 gta4l-emmc-bulk=1 and also requires
the fs-timer-hold fixture. The live personality maps to
gta4l-emmc-block=3 gta4l-emmc-bulk=1 gta4l-emmc-dma=1 gta4l-emmc-live=1
and also requires the fs-timer-hold fixture; force-slow is a host-only
token and is not a payload personality. The windows personality maps to
gta4l-emmc-block=3 gta4l-emmc-windows=1 and also requires the
fs-timer-hold fixture. The root personality maps to
gta4l-emmc-block=3 gta4l-emmc-windows=1 gta4l-emmc-verify=1
gta4l-emmc-dma=1 gta4l-emmc-root=1 and refuses a Data ramdisk: the
boot must select the verified OS window by UUID, not md0. The root-data
personality uses the same five tokens but carries the packed owner Data
seed and the original trust bundle for the full root boot; it requires
--data-seed-manifest and refuses the fs-timer fixture.
"""
import argparse
import datetime
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHECKER = ROOT / 'scripts/check-gta4l-payload.py'

# launchd only honours disabled.plist when the file is owned by uid 0.  The
# S5n seed added the watchdogd entry; S5v changes that same file on a host copy
# of the 64 MiB S5t seed.  No other tree entry may change.
WATCHDOG_POLICY_PATH = '/private/var/db/com.apple.xpc.launchd/disabled.plist'
WATCHDOG_POLICY_TREE_PATH = '/db/com.apple.xpc.launchd/disabled.plist'
WATCHDOG_POLICY = {'com.apple.watchdogd': True}
WATCHDOG_POLICY_BYTES = plistlib.dumps(WATCHDOG_POLICY,
                                       fmt=plistlib.FMT_BINARY)
WATCHDOG_POLICY_SHA256 = hashlib.sha256(WATCHDOG_POLICY_BYTES).hexdigest()
S5V_POLICY = {'com.apple.watchdogd': True,
              'com.apple.locationd': True,
              'com.apple.identityservicesd': True}
S5V_POLICY_BYTES = plistlib.dumps(S5V_POLICY, fmt=plistlib.FMT_BINARY)
S5V_POLICY_SHA256 = hashlib.sha256(S5V_POLICY_BYTES).hexdigest()
BASE_SEED_RAW_SHA256 = (
    'd2c4bc743d05a33246f1523d2cc3b5cd2c2217628f91ac0315bc09261f50b02f')
BASE_SEED_REGULAR_FILES = 39
BASE_SEED_REGULAR_BYTES = 611715
# The approved S5n seed adds exactly the watchdogd policy to that original.
# S5t grows that seed to 64 MiB on a host copy; the growth must add, remove
# and change no tree entry and must preserve this raw identity.
S5N_SEED_RAW_SHA256 = (
    '362edc1c27d0716300bc33765c1fdbdb71aadc8537ecc72586e2c3c9af838a23')
S5N_SEED_REGULAR_FILES = 40
S5N_SEED_REGULAR_BYTES = 611784
S5T_SEED_RAW_SHA256 = (
    '274e19f1c59c08998c20dd0dc9eb6179732fdd8f10f0a30ef72968e3ee3e6743')
S5T_SEED_DBR_SHA256 = (
    '774456060df2b793723029909591b182c6893f03caf4e24979a027daf98f88fa')
S5T_SEED_REGULAR_FILES = 40
S5T_SEED_REGULAR_BYTES = 611784
S5V_SEED_REGULAR_BYTES = S5T_SEED_REGULAR_BYTES - len(
    WATCHDOG_POLICY_BYTES) + len(S5V_POLICY_BYTES)
S5V_VARIANT = 's5v-location-ids'
S5Z4_VARIANT = 's5z4-owner-repair'
S5Z4_MANIFEST_SHA256 = (
    'c603e6e220e2ac6ed8593fda3a546a615d25b15c813f2392a4ea8d6a94528006')
S5Z4_TARGET_INVENTORY = (
    '3ce1ab01398d37da8a0bca0ec57b27f2d19217bfa7ec32863d9d925e005bded9')
S5Z4_SOURCE_RAW_SHA256 = (
    '73e9f0cd49a912bffb7e954d1c37b8ee4270e19cd8b36f1e059a5a531ae34335')
S5Z4_SOURCE_DBR_SHA256 = (
    'a19fe3f49f765b47a697edebdf5f1f296b250d1ba68e55c4adb3db5f895b657b')
S5Z4_OUTPUT_RAW_SHA256 = (
    '7c7cf28bf08b074e0881f3c81c4f0a773b178222401607297f6062e426eb21f5')
S5Z4_OUTPUT_DBR_SHA256 = (
    '609a4221fac08f732e9b8cd4b47886ffc7b7f383be27ad97db7ded172f785602')
S5Z4_REPAIR_REPORT_SHA256 = (
    'd04e797c6742a6c7714dc3f9c526dbd263d49738bd5588d69ff68e28e533e45b')
S5Z4_CHANGES = 205
S5Z4_FIXTURE_ONLY = [
    'db/com.apple.xpc.launchd/disabled.plist',
    'keybags',
    'mobile/tmp',
]
S5Z5_VARIANT = 's5z5-skip-setup'
S5Z5_SOURCE_RAW_SHA256 = S5Z4_OUTPUT_RAW_SHA256
S5Z5_SOURCE_DBR_SHA256 = S5Z4_OUTPUT_DBR_SHA256
S5Z5_ADDITIONS = [
    'containers',
    'containers/Bundle',
    'containers/Data',
    'containers/Data/System',
    'containers/Shared',
    'containers/Shared/SystemGroup',
    'containers/Temp',
    'mobile/Library/Preferences/com.apple.managedconfiguration.notbackedup.plist',
    'mobile/Library/Preferences/com.apple.migration.plist',
    'mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist',
    'mobile/Library/Preferences/com.apple.purplebuddy.plist',
    'mobile/Library/Preferences/com.apple.springboard.plist',
]
S5Z5_OUTPUT_REGULAR_FILES = S5T_SEED_REGULAR_FILES + 5
S5Z5_OUTPUT_REGULAR_BYTES = S5V_SEED_REGULAR_BYTES + 878
S5Z5_OUTPUT_RAW_SHA256 = (
    '8f7de1eeca80c9c895bf20381c097ab498bb1d9ae82049484d957fc670dc8f18')
S5Z5_OUTPUT_DBR_SHA256 = (
    '575026c2d16deb6ebbf87bd9ebf30e29074a249ce83c9c33d17547ae3934ddf8')
# S5z12: the S5z5 seed with its Data container grown 64 -> 256 MiB on macOS
# (scripts/grow-gta4l-seed-scratch.py), read back with no writable mount and
# verified tree-for-tree (scripts/measure-gta4l-seed-growth.py).
S5Z12_VARIANT = 's5z12-grow-256'
S5Z12_RAW_SHA256 = (
    '335cee21825ded60179ec2df6f254e488fdb1e7eb1e471cd5779fc4963033373')
S5Z12_DBR_SHA256 = (
    'ce13aaf5088751e63922288351036fb34647b8d99e9d82eb18364abfd458135e')
S5Z12_DBR_BYTES = 2109600
S5Z12_LOGICAL_BYTES = 256 * 1024 ** 2
S5Z12_TREE_SHA256 = (
    '336f16c06c4d3efb7d6e812629804d0c4ffc6f415632db0330b5ab34355e714b')
S5Z12_TREE_ENTRIES = 215
# S5z23: the S5z12 seed grown 256 MiB -> 1 GiB and edited on macOS to add the
# three CoreAnimation plain-framebuffer preferences for root and mobile
# (scripts/edit-gta4l-s5z23-seed-macos.py). The original S5z5/S5z12 tree and
# launchd policy are unchanged; only the four preference files differ.
S5Z23_VARIANT = 's5z23-grow-1024-plainfb'
S5Z23_RAW_SHA256 = (
    '6533d83e9dd006be5bc1bef73eebe98ac01f016d66ac2e7240aa23c951b35c70')
S5Z23_DBR_SHA256 = (
    '9f652bad500a6414356b1c2cbb0e64bffe640165b38c0eab4d082bb98b56ec49')
S5Z23_DBR_BYTES = 2556144
S5Z23_LOGICAL_BYTES = 1024 * 1024 ** 2
S5Z23_TREE_BEFORE_SHA256 = (
    '9a9d36412924ec1aef279f239befad04771579aa1026f2bf94905c62f1e8734c')
S5Z23_TREE_SHA256 = (
    'fdb1e51234f572a7e80edeedfb1e500dcf67b56730621f6f1109a95bd2126029')
S5Z23_TREE_ENTRIES = 224
S5Z23_SOURCE_REGULAR_FILES = 45
S5Z23_SOURCE_REGULAR_BYTES = 612720
S5Z23_OUTPUT_REGULAR_FILES = 48
S5Z23_OUTPUT_REGULAR_BYTES = 613250
S5Z23_EDIT_TOOL_SHA256 = (
    '6fc8323330c7282a087b15aa1281c769bf6a3977b8103b1e491d5ebf23a918fe')
S5Z23_ADDED = [
    'mobile/Library/Preferences/backboardd.plist',
    'root/Library/Preferences/.GlobalPreferences.plist',
    'root/Library/Preferences/backboardd.plist',
]
S5Z23_CHANGED = [
    '.', 'mobile/Library/Preferences',
    'mobile/Library/Preferences/.GlobalPreferences.plist',
    'root/Library/Preferences',
]
S5Z23_PREFS = {
    'root/Library/Preferences/backboardd.plist': (
        'fd296e4e9288a53160f03a4ceaa7df47ee08a8d829b1b0aca0373569f8b18baf',
        0, 0, '0644', 143, 'added'),
    'root/Library/Preferences/.GlobalPreferences.plist': (
        'fd296e4e9288a53160f03a4ceaa7df47ee08a8d829b1b0aca0373569f8b18baf',
        0, 0, '0644', 143, 'added'),
    'mobile/Library/Preferences/backboardd.plist': (
        'fd296e4e9288a53160f03a4ceaa7df47ee08a8d829b1b0aca0373569f8b18baf',
        501, 501, '0600', 143, 'added'),
    'mobile/Library/Preferences/.GlobalPreferences.plist': (
        'c3d813d4a20bc93f61c00fa15e65e274db9e3d002a489885eb0f430d5c3edec2',
        501, 501, '0600', 190, 'changed'),
}
PLAIN_FRAMEBUFFER_VALUES = {
    'CAEnableDeepFramebuffer': False,
    'CAEnableFramebufferCompression': False,
    'CAEnableIOSurfaceCompression': False,
}
# S6g: the approved S5z23 1 GiB seed grown, without a tree change, to a
# 6 GiB APFS container for the opt-in persistent Data expansion. The grow
# keeps the Data volume UUID, the S5z5 tree, the plain-framebuffer files and
# the S5v launchd policy; only the container geometry changes.
S6G_VARIANT = 's6g-grow-6144'
S6G_RAW_SHA256 = (
    'b4a50481563f4e40a8d25e2318dfb12de573f2786672ca16c95fd7ca03f86603')
S6G_DBR_SHA256 = (
    '3b959b57ff4c23eadaff71526b198e5879f53cf755b0997d6bfe037fb0588367')
S6G_DBR_BYTES = 2601248
S6G_LOGICAL_BYTES = 6144 * 1024 ** 2
S6G_GROW_TOOL_SHA256 = (
    'f9caab5325a6146a18e1d2913e1f16c248ec601a07a2621ac2d51e1473526916')
DATA_VOLUME_UUID = 'A3168F05-0F99-42FE-AA9F-F0276C1AFBB1'


def load_skip_setup():
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        'gta4l_skip_setup', ROOT / 'scripts/seed-data-skip-setup.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def expected_skip_setup():
    tool = load_skip_setup()
    items = tool.additions('21H461', True)
    return tool.describe(items, '21H461', True)


def variant_is_skip_setup(seed):
    policy = seed.get('launchd_disabled') or {}
    return policy.get('variant') in (S5Z5_VARIANT, S5Z12_VARIANT,
                                     S5Z23_VARIANT, S6G_VARIANT)


def check_growth_chain(seed, report, label):
    """S5z12: the approved S5z5 seed, container grown 64 -> 256 MiB.

    The grow must change no tree entry, keep the volume UUID and the root, and
    keep the S5v launchd policy. Every identity is pinned, so a different
    grow, a different tree or a different parent is refused.
    """
    def need(condition, message):
        if not condition:
            raise SystemExit(f'{label}: {message}')

    need(report.get('variant') == S5Z12_VARIANT,
         'seed report lacks the approved S5z12 variant')
    need(report.get('source_raw_sha256') == S5Z5_OUTPUT_RAW_SHA256 and
         report.get('source_dbr_sha256') == S5Z5_OUTPUT_DBR_SHA256,
         'S5z12 source is not the approved S5z5 seed')
    need(report.get('source_raw_logical_bytes') == 64 * 1024 ** 2,
         'S5z12 source is not the 64 MiB seed')
    need(report.get('output_raw_sha256') == S5Z12_RAW_SHA256 and
         report.get('output_dbr_sha256') == S5Z12_DBR_SHA256 and
         report.get('output_dbr_bytes') == S5Z12_DBR_BYTES,
         'S5z12 output identity differs from the approved grow')
    need(report.get('output_raw_logical_bytes') == S5Z12_LOGICAL_BYTES and
         report.get('output_bytes') == S5Z12_LOGICAL_BYTES and
         report.get('apfs_container_bytes') == S5Z12_LOGICAL_BYTES,
         'S5z12 container is not 256 MiB')
    need(report.get('volume_uuid') == DATA_VOLUME_UUID,
         'S5z12 volume UUID is not the approved Data UUID')
    need(report.get('tree_added') == [] and
         report.get('tree_removed') == [] and
         report.get('tree_changed') == [],
         'S5z12 must change no tree entry')
    need(report.get('tree_inventory_before_sha256') == S5Z12_TREE_SHA256 and
         report.get('tree_inventory_after_sha256') == S5Z12_TREE_SHA256 and
         report.get('tree_entries') == S5Z12_TREE_ENTRIES,
         'S5z12 tree inventory differs from the measured S5z5 tree')
    need(report.get('source_regular_files') == S5Z5_OUTPUT_REGULAR_FILES and
         report.get('source_regular_bytes') == S5Z5_OUTPUT_REGULAR_BYTES and
         report.get('output_regular_files') == S5Z5_OUTPUT_REGULAR_FILES and
         report.get('output_regular_bytes') == S5Z5_OUTPUT_REGULAR_BYTES,
         'S5z12 regular-file totals differ from the approved S5z5 seed')
    need(report.get('mounted_with_owners') is True and
         report.get('verified') is True and
         report.get('readonly_verification') is True,
         'S5z12 must be verified on a read-only owners-on mount')
    root = report.get('root')
    need(root == report.get('root_before') == report.get('root_after') and
         isinstance(root, dict) and root.get('User ID') == '0' and
         root.get('Group ID') == '0' and root.get('Mode') == 'drwxr-xr-x',
         'S5z12 volume root is not 0:0 0755')
    need(report.get('source_policy') == {
             'path': WATCHDOG_POLICY_PATH,
             'plist': S5V_POLICY,
             'uid': 0, 'gid': 0, 'mode': '0644',
             'bytes': len(S5V_POLICY_BYTES),
             'sha256': S5V_POLICY_SHA256},
         'S5z12 source policy is not the approved S5v file')
    need(report.get('metadata_repair') is not None and
         seed.get('metadata_repair') == report.get('metadata_repair'),
         'S5z12 metadata_repair differs from the approved S5z4 repair')
    need(report.get('skip_setup') == seed.get('skip_setup') and
         isinstance(seed.get('skip_setup'), dict),
         'S5z12 skip_setup differs from the approved additions')
    parent = seed.get('parent')
    need(parent == {'raw_sha256': S5Z5_OUTPUT_RAW_SHA256,
                    'dbr_sha256': S5Z5_OUTPUT_DBR_SHA256,
                    'policy_sha256': S5V_POLICY_SHA256},
         'S5z12 parent provenance is not the approved S5z5 seed')
    need(seed.get('variant') == S5Z12_VARIANT and
         seed.get('sha256') == S5Z12_RAW_SHA256 and
         seed.get('bytes') == S5Z12_LOGICAL_BYTES and
         seed.get('volume_uuid') == DATA_VOLUME_UUID,
         'S5z12 seed manifest identity differs from the approved grow')
    packed = seed.get('packed_metadata') or {}
    need(packed.get('packed') is True and
         packed.get('sha256') == S5Z12_RAW_SHA256 and
         packed.get('encoded_sha256') == S5Z12_DBR_SHA256 and
         packed.get('encoded_bytes') == S5Z12_DBR_BYTES,
         'S5z12 packed metadata differs from the approved DBR')
    growth = seed.get('growth') or {}
    need(growth.get('source_raw_sha256') == S5Z5_OUTPUT_RAW_SHA256 and
         growth.get('target_logical_bytes') == S5Z12_LOGICAL_BYTES and
         growth.get('apfs_container_bytes') == S5Z12_LOGICAL_BYTES and
         growth.get('volume_uuid_preserved') is True and
         growth.get('tree_inventory_sha256') == S5Z12_TREE_SHA256,
         'S5z12 growth provenance differs from the approved grow')


def check_s5z23_chain(seed, report, label):
    """S5z23: S5z12 grown to 1 GiB plus the four plain-framebuffer prefs."""
    def need(condition, message):
        if not condition:
            raise SystemExit(f'{label}: {message}')

    need(report.get('variant') == S5Z23_VARIANT,
         'seed report lacks the approved S5z23 variant')
    need(report.get('source_raw_sha256') == S5Z12_RAW_SHA256 and
         report.get('source_dbr_sha256') == S5Z12_DBR_SHA256 and
         report.get('source_raw_logical_bytes') == S5Z12_LOGICAL_BYTES,
         'S5z23 source is not the approved S5z12 seed')
    need(report.get('output_raw_sha256') == S5Z23_RAW_SHA256 and
         report.get('output_dbr_sha256') == S5Z23_DBR_SHA256 and
         report.get('output_dbr_bytes') == S5Z23_DBR_BYTES,
         'S5z23 output identity differs from the approved seed')
    need(report.get('output_raw_logical_bytes') == S5Z23_LOGICAL_BYTES and
         report.get('output_bytes') == S5Z23_LOGICAL_BYTES and
         report.get('apfs_container_bytes') == S5Z23_LOGICAL_BYTES,
         'S5z23 container is not 1 GiB')
    need(report.get('volume_uuid') == DATA_VOLUME_UUID,
         'S5z23 volume UUID is not the approved Data UUID')
    need(report.get('tree_added') == S5Z23_ADDED and
         report.get('tree_removed') == [] and
         report.get('tree_changed') == S5Z23_CHANGED,
         'S5z23 tree delta is not the approved four preference files')
    need(report.get('tree_inventory_before_sha256') ==
         S5Z23_TREE_BEFORE_SHA256 and
         report.get('tree_inventory_after_sha256') == S5Z23_TREE_SHA256 and
         report.get('tree_entries') == S5Z23_TREE_ENTRIES,
         'S5z23 tree inventory differs from the measured seed')
    need(report.get('source_regular_files') == S5Z23_SOURCE_REGULAR_FILES and
         report.get('source_regular_bytes') == S5Z23_SOURCE_REGULAR_BYTES and
         report.get('output_regular_files') == S5Z23_OUTPUT_REGULAR_FILES and
         report.get('output_regular_bytes') == S5Z23_OUTPUT_REGULAR_BYTES,
         'S5z23 regular-file totals differ from the approved seed')
    need(report.get('mounted_with_owners') is True and
         report.get('pass') is True and
         report.get('remount_verified') is True,
         'S5z23 must be verified on a read-only owners-on remount')
    need(report.get('fseventsd_removed') is True and
         report.get('fseventsd_absent') is True,
         'S5z23 seed must not carry fseventsd')
    root = report.get('root')
    need(root == report.get('root_before') == report.get('root_after') and
         isinstance(root, dict) and root.get('User ID') == '0' and
         root.get('Group ID') == '0' and root.get('Mode') == 'drwxr-xr-x',
         'S5z23 volume root is not 0:0 0755')
    need(report.get('metadata_repair') == seed.get('metadata_repair') and
         report.get('skip_setup') == seed.get('skip_setup') and
         isinstance(seed.get('skip_setup'), dict),
         'S5z23 repair or skip_setup differs from the S5z12 seed')
    parent = seed.get('parent')
    need(parent == {'raw_sha256': S5Z12_RAW_SHA256,
                    'dbr_sha256': S5Z12_DBR_SHA256,
                    'policy_sha256': S5V_POLICY_SHA256},
         'S5z23 parent provenance is not the approved S5z12 seed')
    need(seed.get('variant') == S5Z23_VARIANT and
         seed.get('sha256') == S5Z23_RAW_SHA256 and
         seed.get('bytes') == S5Z23_LOGICAL_BYTES and
         seed.get('volume_uuid') == DATA_VOLUME_UUID,
         'S5z23 seed manifest identity differs from the approved grow')
    packed = seed.get('packed_metadata') or {}
    need(packed.get('packed') is True and
         packed.get('sha256') == S5Z23_RAW_SHA256 and
         packed.get('encoded_sha256') == S5Z23_DBR_SHA256 and
         packed.get('encoded_bytes') == S5Z23_DBR_BYTES,
         'S5z23 packed metadata differs from the approved DBR')
    growth = seed.get('growth') or {}
    need(growth.get('source_raw_sha256') == S5Z12_RAW_SHA256 and
         growth.get('target_logical_bytes') == S5Z23_LOGICAL_BYTES and
         growth.get('apfs_container_bytes') == S5Z23_LOGICAL_BYTES and
         growth.get('volume_uuid_preserved') is True and
         growth.get('tree_inventory_sha256') == S5Z23_TREE_SHA256 and
         growth.get('edit_tool_sha256') == S5Z23_EDIT_TOOL_SHA256,
         'S5z23 growth provenance differs from the approved grow')
    plain = seed.get('plain_framebuffer')
    need(isinstance(plain, dict) and plain == report.get('plain_framebuffer'),
         'S5z23 plain_framebuffer differs between manifest and report')
    need(plain.get('values') == PLAIN_FRAMEBUFFER_VALUES,
         'S5z23 plain_framebuffer values differ')
    files = {item.get('path'): item for item in plain.get('files', [])}
    need(set(files) == set(S5Z23_PREFS),
         'S5z23 plain_framebuffer does not list the four files')
    for path, (digest, uid, gid, mode, size, state) in S5Z23_PREFS.items():
        item = files[path]
        need(item.get('sha256') == digest and item.get('uid') == uid and
             item.get('gid') == gid and item.get('mode') == mode and
             item.get('bytes') == size and item.get('state') == state,
             '%s identity differs from the approved file' % path)
    mobile = plain.get('mobile_global') or {}
    need(mobile.get('AppleLocale') == 'en_US' and
         mobile.get('AppleLanguages') == ['en'] and
         all(mobile.get(key) is False for key in PLAIN_FRAMEBUFFER_VALUES),
         'S5z23 mobile global preferences differ')


def check_s6g_chain(seed, report, label):
    """S6g: the approved S5z23 1 GiB seed grown, unchanged, to 6 GiB."""
    def need(condition, message):
        if not condition:
            raise SystemExit(f'{label}: {message}')

    need(report.get('variant') == S6G_VARIANT,
         'seed report lacks the approved S6g variant')
    need(report.get('source_raw_sha256') == S5Z23_RAW_SHA256 and
         report.get('source_dbr_sha256') == S5Z23_DBR_SHA256 and
         report.get('source_raw_logical_bytes') == S5Z23_LOGICAL_BYTES,
         'S6g source is not the approved S5z23 seed')
    need(report.get('output_raw_sha256') == S6G_RAW_SHA256 and
         report.get('output_dbr_sha256') == S6G_DBR_SHA256 and
         report.get('output_dbr_bytes') == S6G_DBR_BYTES,
         'S6g output identity differs from the approved grow')
    need(report.get('output_raw_logical_bytes') == S6G_LOGICAL_BYTES and
         report.get('output_bytes') == S6G_LOGICAL_BYTES and
         report.get('apfs_container_bytes') == S6G_LOGICAL_BYTES,
         'S6g container is not 6 GiB')
    need(report.get('volume_uuid') == DATA_VOLUME_UUID,
         'S6g volume UUID is not the approved Data UUID')
    need(report.get('tree_added') == [] and
         report.get('tree_removed') == [] and
         report.get('tree_changed') == [],
         'S6g grow must not change any tree entry')
    need(report.get('tree_inventory_before_sha256') == S5Z23_TREE_SHA256 and
         report.get('tree_inventory_after_sha256') == S5Z23_TREE_SHA256 and
         report.get('tree_entries') == S5Z23_TREE_ENTRIES,
         'S6g tree inventory differs from the approved S5z23 tree')
    need(report.get('source_regular_files') == S5Z23_OUTPUT_REGULAR_FILES and
         report.get('source_regular_bytes') == S5Z23_OUTPUT_REGULAR_BYTES and
         report.get('output_regular_files') == S5Z23_OUTPUT_REGULAR_FILES and
         report.get('output_regular_bytes') == S5Z23_OUTPUT_REGULAR_BYTES,
         'S6g regular-file totals differ from the approved tree')
    need(report.get('mounted_with_owners') is True and
         report.get('pass') is True and
         report.get('remount_verified') is True,
         'S6g must be verified on a read-only owners-on remount')
    need(report.get('fseventsd_removed') is True and
         report.get('fseventsd_absent') is True,
         'S6g seed must not carry fseventsd')
    root = report.get('root')
    need(root == report.get('root_before') == report.get('root_after') and
         isinstance(root, dict) and root.get('User ID') == '0' and
         root.get('Group ID') == '0' and root.get('Mode') == 'drwxr-xr-x',
         'S6g volume root is not 0:0 0755')
    need(report.get('metadata_repair') == seed.get('metadata_repair') and
         report.get('skip_setup') == seed.get('skip_setup') and
         isinstance(seed.get('skip_setup'), dict),
         'S6g repair or skip_setup differs from the S5z23 seed')
    parent = seed.get('parent')
    need(parent == {'raw_sha256': S5Z23_RAW_SHA256,
                    'dbr_sha256': S5Z23_DBR_SHA256,
                    'policy_sha256': S5V_POLICY_SHA256},
         'S6g parent provenance is not the approved S5z23 seed')
    need(seed.get('variant') == S6G_VARIANT and
         seed.get('sha256') == S6G_RAW_SHA256 and
         seed.get('bytes') == S6G_LOGICAL_BYTES and
         seed.get('volume_uuid') == DATA_VOLUME_UUID,
         'S6g seed manifest identity differs from the approved grow')
    packed = seed.get('packed_metadata') or {}
    need(packed.get('packed') is True and
         packed.get('sha256') == S6G_RAW_SHA256 and
         packed.get('encoded_sha256') == S6G_DBR_SHA256 and
         packed.get('encoded_bytes') == S6G_DBR_BYTES,
         'S6g packed metadata differs from the approved DBR')
    growth = seed.get('growth') or {}
    need(growth.get('source_raw_sha256') == S5Z23_RAW_SHA256 and
         growth.get('target_logical_bytes') == S6G_LOGICAL_BYTES and
         growth.get('apfs_container_bytes') == S6G_LOGICAL_BYTES and
         growth.get('volume_uuid_preserved') is True and
         growth.get('tree_inventory_sha256') == S5Z23_TREE_SHA256 and
         growth.get('tool_sha256') == S6G_GROW_TOOL_SHA256,
         'S6g growth provenance differs from the approved grow')
    plain = seed.get('plain_framebuffer')
    need(isinstance(plain, dict) and plain == report.get('plain_framebuffer'),
         'S6g plain_framebuffer differs between manifest and report')
    need(plain.get('values') == PLAIN_FRAMEBUFFER_VALUES,
         'S6g plain_framebuffer values differ')
    files = {item.get('path'): item for item in plain.get('files', [])}
    need(set(files) == set(S5Z23_PREFS),
         'S6g plain_framebuffer does not list the approved files')
    for path, (digest, uid, gid, mode, size, state) in S5Z23_PREFS.items():
        item = files[path]
        need(item.get('sha256') == digest and item.get('uid') == uid and
             item.get('gid') == gid and item.get('mode') == mode and
             item.get('bytes') == size and item.get('state') == state,
             '%s identity differs from the approved file' % path)
    mobile = plain.get('mobile_global') or {}
    need(mobile.get('AppleLocale') == 'en_US' and
         mobile.get('AppleLanguages') == ['en'] and
         all(mobile.get(key) is False for key in PLAIN_FRAMEBUFFER_VALUES),
         'S6g mobile global preferences differ')


def check_launchd_watchdog_policy(seed, report, report_sha256, dbr, label):
    """Require an exact approved, root-owned launchd policy file."""
    def need(condition, message):
        if not condition:
            raise SystemExit(f'{label}: {message}')

    policy = seed.get('launchd_disabled')
    need(isinstance(policy, dict), 'launchd_disabled must be an object')
    variant = policy.get('variant')
    if variant in (S5V_VARIANT, S5Z4_VARIANT, S5Z5_VARIANT, S5Z12_VARIANT,
                   S5Z23_VARIANT, S6G_VARIANT):
        expected_policy = S5V_POLICY
        expected_policy_bytes = S5V_POLICY_BYTES
        expected_policy_sha = S5V_POLICY_SHA256
        expected_tree_added = (S5Z5_ADDITIONS
                               if variant in (S5Z5_VARIANT, S5Z12_VARIANT,
                                              S5Z23_VARIANT, S6G_VARIANT) else [])
        expected_tree_changed = ([] if variant in (S5Z4_VARIANT, S5Z5_VARIANT,
                                                   S5Z12_VARIANT, S5Z23_VARIANT,
                                                   S6G_VARIANT)
                                 else [WATCHDOG_POLICY_TREE_PATH])
    elif variant is None:
        expected_policy = WATCHDOG_POLICY
        expected_policy_bytes = WATCHDOG_POLICY_BYTES
        expected_policy_sha = WATCHDOG_POLICY_SHA256
        expected_tree_added = [WATCHDOG_POLICY_TREE_PATH]
        expected_tree_changed = []
    else:
        need(False, f'launchd_disabled.variant {variant!r} is not approved')
    expected = {
        'path': WATCHDOG_POLICY_PATH,
        'plist': expected_policy,
        'uid': 0,
        'gid': 0,
        'mode': '0644',
        'bytes': len(expected_policy_bytes),
        'sha256': expected_policy_sha,
    }
    for key, value in expected.items():
        need(policy.get(key) == value,
             f'launchd_disabled.{key} must be {value!r}')
    need(policy.get('tree_added') == expected_tree_added,
         'launchd_disabled.tree_added must name the approved policy')
    need(policy.get('tree_removed') == [],
         'launchd_disabled must not remove other entries')
    need(policy.get('tree_changed') == expected_tree_changed,
         'launchd_disabled changed entries differ')

    if variant == S5V_VARIANT:
        need(seed.get('metadata_repair') is None and
             report.get('metadata_repair') is None,
             'S5v seed must not carry S5z4 metadata_repair')
        need(report.get('variant') == S5V_VARIANT,
             'seed report lacks the approved S5v variant')
        need(report.get('source_raw_sha256') == S5T_SEED_RAW_SHA256,
             'S5v report source is not the approved S5t raw')
        need(report.get('source_raw_logical_bytes') == 64 * 1024 ** 2,
             'S5v report source is not the 64 MiB seed')
        need(report.get('source_dbr_sha256') == S5T_SEED_DBR_SHA256,
             'S5v report source DBR is not the approved S5t image')
        need(report.get('source_policy') == {
                 'path': WATCHDOG_POLICY_PATH,
                 'plist': WATCHDOG_POLICY,
                 'uid': 0, 'gid': 0, 'mode': '0644',
                 'bytes': len(WATCHDOG_POLICY_BYTES),
                 'sha256': WATCHDOG_POLICY_SHA256},
             'S5v report source policy is not the approved watchdogd file')
        need(report.get('tree_added') == [] and
             report.get('tree_removed') == [] and
             report.get('tree_changed') == [WATCHDOG_POLICY_TREE_PATH],
             'S5v must change only the existing policy file')
        parent = seed.get('parent')
        need(isinstance(parent, dict), 'S5v seed lacks parent provenance')
        need(parent.get('raw_sha256') == S5T_SEED_RAW_SHA256 and
             parent.get('dbr_sha256') == S5T_SEED_DBR_SHA256 and
             parent.get('policy_sha256') == WATCHDOG_POLICY_SHA256,
             'S5v parent provenance differs from the approved S5t seed')
        need(report.get('output_regular_files') == S5T_SEED_REGULAR_FILES,
             'S5v changed the regular-file count')
        need(report.get('output_regular_bytes') == S5V_SEED_REGULAR_BYTES,
             'S5v regular-byte total differs from the policy delta')
        need(seed.get('source_regular_files') == S5T_SEED_REGULAR_FILES and
             seed.get('source_regular_bytes') == S5T_SEED_REGULAR_BYTES,
             'S5v parent file totals differ from S5t')
        need(seed.get('output_regular_files') == S5T_SEED_REGULAR_FILES and
             seed.get('output_regular_bytes') == S5V_SEED_REGULAR_BYTES,
             'S5v output file totals differ from the approved delta')
    elif variant == S5Z4_VARIANT:
        need(report.get('variant') == S5Z4_VARIANT,
             'seed report lacks the approved S5z4 variant')
        need(report.get('source_raw_sha256') == S5Z4_SOURCE_RAW_SHA256,
             'S5z4 report source is not the approved S5v raw')
        need(report.get('source_dbr_sha256') == S5Z4_SOURCE_DBR_SHA256,
             'S5z4 report source DBR is not the approved S5v image')
        need(report.get('source_raw_logical_bytes') == 64 * 1024 ** 2,
             'S5z4 report source is not the 64 MiB seed')
        need(report.get('source_policy') == {
                 'path': WATCHDOG_POLICY_PATH,
                 'plist': S5V_POLICY,
                 'uid': 0, 'gid': 0, 'mode': '0644',
                 'bytes': len(S5V_POLICY_BYTES),
                 'sha256': S5V_POLICY_SHA256},
             'S5z4 source policy is not the approved S5v file')
        need(report.get('tree_added') == [] and
             report.get('tree_removed') == [] and
             report.get('tree_changed') == [],
             'S5z4 must not add, remove or change any file')
        parent = seed.get('parent')
        need(isinstance(parent, dict), 'S5z4 seed lacks parent provenance')
        need(parent.get('raw_sha256') == S5Z4_SOURCE_RAW_SHA256 and
             parent.get('dbr_sha256') == S5Z4_SOURCE_DBR_SHA256 and
             parent.get('policy_sha256') == S5V_POLICY_SHA256,
             'S5z4 parent provenance differs from the approved S5v seed')
        need(report.get('output_regular_files') == S5T_SEED_REGULAR_FILES and
             report.get('output_regular_bytes') == S5V_SEED_REGULAR_BYTES,
             'S5z4 changed the regular-file totals')
        need(seed.get('source_regular_files') == S5T_SEED_REGULAR_FILES and
             seed.get('source_regular_bytes') == S5V_SEED_REGULAR_BYTES and
             seed.get('output_regular_files') == S5T_SEED_REGULAR_FILES and
             seed.get('output_regular_bytes') == S5V_SEED_REGULAR_BYTES,
             'S5z4 file totals differ from the approved parent/delta')
        repair = report.get('metadata_repair')
        need(isinstance(repair, dict), 'S5z4 report lacks metadata_repair')
        need(repair.get('manifest_sha256') == S5Z4_MANIFEST_SHA256,
             'S5z4 manifest hash differs')
        need(repair.get('target_inventory_sha256') == S5Z4_TARGET_INVENTORY and
             repair.get('output_inventory_sha256') == S5Z4_TARGET_INVENTORY,
             'S5z4 inventory does not match the approved target')
        need(repair.get('changes') == S5Z4_CHANGES and
             repair.get('fixture_only') == S5Z4_FIXTURE_ONLY,
             'S5z4 change/fixture counts differ')
        need(repair.get('repair_report_sha256') == S5Z4_REPAIR_REPORT_SHA256,
             'S5z4 repair report hash differs')
        need(seed.get('metadata_repair') == repair,
             'S5z4 seed manifest and report metadata_repair differ')
        need(report.get('root_target') == report.get('root_after') and
             report['root_after'].get('User ID') == '0' and
             report['root_after'].get('Group ID') == '0' and
             report['root_after'].get('Mode') == 'drwxr-xr-x' and
             report.get('root_changed') is True,
             'S5z4 volume root is not repaired to 0:0 0755')
        need(report.get('output_raw_sha256') == S5Z4_OUTPUT_RAW_SHA256 and
             report.get('output_dbr_sha256') == S5Z4_OUTPUT_DBR_SHA256,
             'S5z4 output identity differs from the approved repair')
        need(report.get('run_as_uid') == 0,
             'S5z4 report must come from a root build')
    elif variant == S5Z5_VARIANT:
        additions = seed.get('skip_setup')
        need(isinstance(additions, dict), 'S5z5 seed lacks skip_setup')
        need(report.get('skip_setup') == additions,
             'S5z5 seed manifest and report skip_setup differ')
        need(sorted(additions.get('additions') or []) ==
             sorted(S5Z5_ADDITIONS),
             'S5z5 additions differ from the reference set')
        reference = expected_skip_setup()
        for key in ('reference_sha256', 'build', 'no_auto_dim',
                    'additions', 'entry_ids'):
            need(additions.get(key) == reference[key],
                 f'S5z5 skip_setup.{key} differs from the reference set')
        need(len(additions.get('additions_manifest_sha256') or '') == 64,
             'S5z5 additions manifest hash is missing')
        ids = additions.get('entry_ids')
        need(isinstance(ids, dict) and sorted(ids) == sorted(S5Z5_ADDITIONS),
             'S5z5 entry identities differ')
        for path in S5Z5_ADDITIONS:
            entry = ids[path]
            is_dir = path.startswith('containers')
            want = {'kind': 'dir' if is_dir else 'file',
                    'uid': 0 if is_dir else 501,
                    'gid': 0 if is_dir else 501,
                    'mode': 0o755 if is_dir else 0o600}
            for key, value in want.items():
                need(entry.get(key) == value,
                     f'S5z5 {path}.{key} differs')
            if not is_dir:
                need(len(entry.get('sha256', '')) == 64,
                     f'S5z5 {path} lacks a content hash')
        need(report.get('variant') == S5Z5_VARIANT,
             'seed report lacks the approved S5z5 variant')
        need(report.get('source_raw_sha256') == S5Z5_SOURCE_RAW_SHA256,
             'S5z5 report source is not the approved S5z4 raw')
        need(report.get('source_dbr_sha256') == S5Z5_SOURCE_DBR_SHA256,
             'S5z5 report source DBR is not the approved S5z4 image')
        need(report.get('source_raw_logical_bytes') == 64 * 1024 ** 2,
             'S5z5 report source is not the 64 MiB seed')
        need(report.get('source_policy') == {
                 'path': WATCHDOG_POLICY_PATH,
                 'plist': S5V_POLICY,
                 'uid': 0, 'gid': 0, 'mode': '0644',
                 'bytes': len(S5V_POLICY_BYTES),
                 'sha256': S5V_POLICY_SHA256},
             'S5z5 source policy is not the approved S5v file')
        need(report.get('tree_added') == S5Z5_ADDITIONS and
             report.get('tree_removed') == [] and
             report.get('tree_changed') == [],
             'S5z5 must add exactly the reference set and change nothing')
        parent = seed.get('parent')
        need(isinstance(parent, dict), 'S5z5 seed lacks parent provenance')
        need(parent.get('raw_sha256') == S5Z5_SOURCE_RAW_SHA256 and
             parent.get('dbr_sha256') == S5Z5_SOURCE_DBR_SHA256 and
             parent.get('policy_sha256') == S5V_POLICY_SHA256,
             'S5z5 parent provenance differs from the approved S5z4 seed')
        need(report.get('output_regular_files') == S5Z5_OUTPUT_REGULAR_FILES and
             report.get('output_regular_bytes') == S5Z5_OUTPUT_REGULAR_BYTES,
             'S5z5 regular-file totals differ from the approved additions')
        need(seed.get('source_regular_files') == S5T_SEED_REGULAR_FILES and
             seed.get('source_regular_bytes') == S5V_SEED_REGULAR_BYTES and
             seed.get('output_regular_files') == S5Z5_OUTPUT_REGULAR_FILES and
             seed.get('output_regular_bytes') == S5Z5_OUTPUT_REGULAR_BYTES,
             'S5z5 file totals differ from the approved parent/delta')
        repair = report.get('metadata_repair')
        need(isinstance(repair, dict) and
             repair.get('output_dbr_sha256') == S5Z4_OUTPUT_DBR_SHA256 and
             repair.get('output_raw_sha256') == S5Z4_OUTPUT_RAW_SHA256 and
             repair.get('target_inventory_sha256') == S5Z4_TARGET_INVENTORY,
             'S5z5 does not descend from the approved S5z4 repair')
        need(seed.get('metadata_repair') == repair,
             'S5z5 seed manifest and report metadata_repair differ')
        need(report.get('root') == report.get('root_before') and
             report.get('root', {}).get('User ID') == '0' and
             report.get('root', {}).get('Group ID') == '0' and
             report.get('root', {}).get('Mode') == 'drwxr-xr-x',
             'S5z5 volume root is not 0:0 0755')
        need(report.get('output_raw_sha256') == S5Z5_OUTPUT_RAW_SHA256 and
             report.get('output_dbr_sha256') == S5Z5_OUTPUT_DBR_SHA256,
             'S5z5 output identity differs from the approved seed')
        need(report.get('run_as_uid') == 0 and
             report.get('mounted_with_owners') is True,
             'S5z5 report must come from a root owners-on build')
        need(report.get('verified') is True, 'S5z5 report is not verified')
    elif variant == S5Z12_VARIANT:
        check_growth_chain(seed, report, label)
    elif variant == S5Z23_VARIANT:
        check_s5z23_chain(seed, report, label)
    elif variant == S6G_VARIANT:
        check_s6g_chain(seed, report, label)
    else:
        s5n_growth = report.get('source_raw_sha256') == S5N_SEED_RAW_SHA256
        need(s5n_growth or
             report.get('source_raw_sha256') == BASE_SEED_RAW_SHA256,
             'seed report source is not a recorded seed')
        if s5n_growth:
            growth = seed.get('growth')
            need(isinstance(growth, dict),
                 'grown seed manifest lacks growth provenance')
            need(growth.get('source_raw_sha256') == S5N_SEED_RAW_SHA256,
                 'growth source is not the approved S5n raw')
            need(growth.get('pre_policy_raw_sha256') == BASE_SEED_RAW_SHA256,
                 'growth does not retain the original pre-policy identity')
            need(growth.get('target_logical_bytes') == seed.get('bytes'),
                 'growth target does not match the seed logical size')
            need(growth.get('apfs_container_bytes') == seed.get('bytes'),
                 'growth container does not match the seed logical size')
            need(growth.get('volume_uuid_preserved') is True,
                 'growth did not preserve the Data volume UUID')
            need(report.get('pre_policy_raw_sha256') == BASE_SEED_RAW_SHA256,
                 'report lacks the original pre-policy raw identity')
            need(report.get('pre_policy_tree_delta') == {
                     'added': [WATCHDOG_POLICY_TREE_PATH],
                     'removed': [], 'changed': []},
                 'S5n historical delta is not the single policy file')
            need(report.get('tree_added') == [] and
                 report.get('tree_removed') == [] and
                 report.get('tree_changed') == [],
                 'grown seed must preserve the whole file tree')
        else:
            need(report.get('run_as_uid') == 0,
                 'seed report must come from a root build')
            need(report.get('tree_added') == [WATCHDOG_POLICY_TREE_PATH],
                 'seed report added tree entries differ')
            need(report.get('tree_removed') == [] and
                 report.get('tree_changed') == [],
                 'seed report removed or changed tree entries')
        if s5n_growth:
            need(report.get('source_regular_files') == S5N_SEED_REGULAR_FILES,
                 'grown seed regular-file total differs from S5n')
            need(report.get('source_regular_bytes') == S5N_SEED_REGULAR_BYTES,
                 'grown seed regular-byte total differs from S5n')
        else:
            need(report.get('source_regular_files') ==
                 BASE_SEED_REGULAR_FILES + 1,
                 'seed report must add exactly one regular file')
            need(report.get('source_regular_bytes') ==
                 BASE_SEED_REGULAR_BYTES + len(WATCHDOG_POLICY_BYTES),
                 'seed report added bytes differ from the policy file')
        need(seed.get('source_regular_files') ==
             report.get('source_regular_files') and
             seed.get('source_regular_bytes') ==
             report.get('source_regular_bytes'),
             'seed manifest and report file totals differ')

    need(report.get('mounted_with_owners') is True,
         'seed report must mount the image with owners enabled')
    raw = report.get('output_raw_sha256')
    need(raw == seed.get('sha256'),
         'seed report raw hash does not match the manifest')
    need(report.get('output_raw_logical_bytes') == seed.get('bytes'),
         'seed report logical size does not match the manifest')
    need(report.get('output_dbr_sha256') ==
         hashlib.sha256(dbr.read_bytes()).hexdigest(),
         'seed report packed hash does not match the DBRDISK1 file')
    if variant in (S5V_VARIANT, S5Z4_VARIANT, S5Z5_VARIANT, S5Z12_VARIANT,
                   S5Z23_VARIANT, S6G_VARIANT):
        need(report.get('apfs_container_bytes') == seed.get('bytes'),
             'S5v/S5z4/S5z5/S5z12/S5z23 container does not match the seed logical size')
        need(report.get('volume_uuid') == seed.get('volume_uuid'),
             'S5v/S5z4 volume UUID differs from the manifest')
    reported = report.get('policy')
    need(isinstance(reported, dict), 'seed report policy must be an object')
    for key, value in expected.items():
        if key == 'sha256':
            continue
        need(reported.get(key) == value,
             f'seed report policy.{key} must be {value!r}')
    need(report.get('policy_bytes_sha256') == expected_policy_sha,
         'seed report policy bytes differ from the canonical plist')
    need(seed.get('os_inputs_modified') is False,
         'seed manifest must keep os_inputs_modified false')
    need(policy.get('builder_report_sha256') == report_sha256,
         'seed manifest builder_report_sha256 does not match the report')


DIAGNOSTICS = {
    'host-init': 'gta4l-sdhci-host-init=1',
    'audit': 'gta4l-sdhci-audit=1',
    'snapshot': 'gta4l-sdhci-snapshot=1',
    'emmc-probe-1': 'gta4l-emmc-probe=1',
    'emmc-probe-2': 'gta4l-emmc-probe=2',
    'emmc-probe-3': 'gta4l-emmc-probe=3',
    'emmc-probe-4': 'gta4l-emmc-probe=4',
    'emmc-probe-5': 'gta4l-emmc-probe=5',
    'emmc-probe-6': 'gta4l-emmc-probe=6',
    'emmc-probe-7': 'gta4l-emmc-probe=7',
    'emmc-probe-8': 'gta4l-emmc-probe=8',
    'emmc-probe-9': 'gta4l-emmc-probe=9',
    'emmc-probe-10': 'gta4l-emmc-probe=10',
    'emmc-probe-11': 'gta4l-emmc-probe=11',
    'emmc-probe-12': 'gta4l-emmc-probe=12',
    'emmc-probe-13': 'gta4l-emmc-probe=13',
    'emmc-probe-14': 'gta4l-emmc-probe=14',
    'emmc-probe-15': 'gta4l-emmc-probe=15',
    'emmc-probe-16': 'gta4l-emmc-probe=16',
    'emmc-probe-17': 'gta4l-emmc-probe=17',
    'emmc-block-1': 'gta4l-emmc-block=1',
    'emmc-block-3': 'gta4l-emmc-block=3',
    'emmc-block-1-partobs': 'gta4l-emmc-block=1 gta4l-emmc-partobs=1',
    'emmc-block-3-partobs': 'gta4l-emmc-block=3 gta4l-emmc-partobs=1',
    'emmc-block-1-partcmp': 'gta4l-emmc-block=1 gta4l-emmc-partcmp=1',
    'emmc-block-3-partcmp': 'gta4l-emmc-block=3 gta4l-emmc-partcmp=1',
    'emmc-block-1-partread': 'gta4l-emmc-block=1 gta4l-emmc-partread=1',
    'emmc-block-3-partread': 'gta4l-emmc-block=3 gta4l-emmc-partread=1',
    'emmc-block-1-deblock': 'gta4l-emmc-block=1 gta4l-emmc-deblock=1',
    'emmc-block-3-deblock': 'gta4l-emmc-block=3 gta4l-emmc-deblock=1',
    'emmc-block-1-breakup': 'gta4l-emmc-block=1 gta4l-emmc-breakup=1',
    'emmc-block-3-breakup': 'gta4l-emmc-block=3 gta4l-emmc-breakup=1',
    'emmc-block-1-sweep': 'gta4l-emmc-block=1 gta4l-emmc-sweep=1',
    'emmc-block-3-sweep': 'gta4l-emmc-block=3 gta4l-emmc-sweep=1',
    'emmc-block-3-consume': 'gta4l-emmc-block=3 gta4l-emmc-consume=1',
    'emmc-block-3-width4': 'gta4l-emmc-block=3 gta4l-emmc-width=4',
    'emmc-block-3-widthhold': 'gta4l-emmc-block=3 gta4l-emmc-widthhold=1',
    'emmc-block-3-widthpub': 'gta4l-emmc-block=3 gta4l-emmc-widthpub=1',
    'emmc-block-3-speed': 'gta4l-emmc-block=3 gta4l-emmc-speed=1',
    'emmc-block-3-bulk': 'gta4l-emmc-block=3 gta4l-emmc-bulk=1',
    'emmc-block-3-bulk-dma': 'gta4l-emmc-block=3 gta4l-emmc-bulk=1 '
                             'gta4l-emmc-dma=1',
    'emmc-block-3-live': 'gta4l-emmc-block=3 gta4l-emmc-bulk=1 '
                         'gta4l-emmc-dma=1 gta4l-emmc-live=1',
    'emmc-block-3-windows': 'gta4l-emmc-block=3 gta4l-emmc-windows=1',
    'emmc-block-3-verify': 'gta4l-emmc-block=3 gta4l-emmc-windows=1 '
                           'gta4l-emmc-verify=1 gta4l-emmc-dma=1',
    'emmc-block-3-vread': 'gta4l-emmc-block=3 gta4l-emmc-windows=1 '
                          'gta4l-emmc-verify=1 gta4l-emmc-dma=1 '
                          'gta4l-emmc-vread=1',
    'emmc-block-3-root': 'gta4l-emmc-block=3 gta4l-emmc-windows=1 '
                         'gta4l-emmc-verify=1 gta4l-emmc-dma=1 '
                         'gta4l-emmc-root=1',
    'emmc-block-3-root-data': 'gta4l-emmc-block=3 gta4l-emmc-windows=1 '
                              'gta4l-emmc-verify=1 gta4l-emmc-dma=1 '
                              'gta4l-emmc-root=1',
    'emmc-block-3-scratch': 'gta4l-emmc-block=3 gta4l-emmc-scratch=1',
}
PARTOBS_DIAGNOSTICS = ('emmc-block-1-partobs', 'emmc-block-3-partobs')
PARTCMP_DIAGNOSTICS = ('emmc-block-1-partcmp', 'emmc-block-3-partcmp')
PARTREAD_DIAGNOSTICS = ('emmc-block-1-partread', 'emmc-block-3-partread')
DEBLOCK_DIAGNOSTICS = ('emmc-block-1-deblock', 'emmc-block-3-deblock')
BREAKUP_DIAGNOSTICS = ('emmc-block-1-breakup', 'emmc-block-3-breakup')
SWEEP_DIAGNOSTICS = ('emmc-block-1-sweep', 'emmc-block-3-sweep')
CONSUME_DIAGNOSTICS = ('emmc-block-3-consume',)
WIDTH_DIAGNOSTICS = ('emmc-block-3-width4',)
WIDTHHOLD_DIAGNOSTICS = ('emmc-block-3-widthhold',)
WIDTHPUB_DIAGNOSTICS = ('emmc-block-3-widthpub',)
SPEED_DIAGNOSTICS = ('emmc-block-3-speed',)
BULK_DIAGNOSTICS = ('emmc-block-3-bulk', 'emmc-block-3-bulk-dma')
LIVE_DIAGNOSTICS = ('emmc-block-3-live',)
WINDOWS_DIAGNOSTICS = ('emmc-block-3-windows', 'emmc-block-3-verify',
                        'emmc-block-3-vread')
ROOT_DIAGNOSTICS = ('emmc-block-3-root',)
ROOT_DATA_DIAGNOSTICS = ('emmc-block-3-root-data',)
SCRATCH_DIAGNOSTICS = ('emmc-block-3-scratch',)
PARTITION_DIAGNOSTICS = (PARTOBS_DIAGNOSTICS + PARTCMP_DIAGNOSTICS +
                         PARTREAD_DIAGNOSTICS)
OBSERVATION_DIAGNOSTICS = (PARTITION_DIAGNOSTICS + DEBLOCK_DIAGNOSTICS +
                           BREAKUP_DIAGNOSTICS + SWEEP_DIAGNOSTICS +
                           CONSUME_DIAGNOSTICS + WIDTH_DIAGNOSTICS +
                           WIDTHHOLD_DIAGNOSTICS + WIDTHPUB_DIAGNOSTICS +
                           SPEED_DIAGNOSTICS + BULK_DIAGNOSTICS +
                           LIVE_DIAGNOSTICS + WINDOWS_DIAGNOSTICS)
DATA_RAMDISK_DIAGNOSTICS = ('report', 'fs-timer', 'fs-timer-hold')
NO_DATA_RAMDISK_DIAGNOSTICS = ROOT_DIAGNOSTICS
# board.toml carries the daily p8 store arguments. A diagnostic build must not
# inherit a personality or a persistence mode it did not ask for, so strip every
# key that a diagnostic or the store owns before UniXNU reads the board.
DIAGNOSTIC_ARGUMENT_KEYS = frozenset(
    token.split('=', 1)[0]
    for value in DIAGNOSTICS.values() for token in value.split())
STORE_ARGUMENT_KEYS = frozenset({
    'gta4l-data-persist', 'gta4l-data-canary', 'gta4l-store-verify',
    'gta4l-store-cut'})
MANAGED_ARGUMENT_KEYS = DIAGNOSTIC_ARGUMENT_KEYS | STORE_ARGUMENT_KEYS


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def set_diagnostic_board(board_text, size_mib, packed=False,
                         owned_memory_size=None, quiet_boot=False, no_entry_bars=False):
    lines = board_text.splitlines(keepends=True)
    section = None
    in_kernel_args = False
    found_size = False
    found_packed = False
    found_owned = False
    kept = []
    for line in lines:
        stripped = line.strip()
        if in_kernel_args:
            if stripped == ']':
                in_kernel_args = False
                kept.append(line)
                continue
            match = re.match(r'"([^"]+)"\s*,?\s*$', stripped)
            if match and match.group(1).split('=', 1)[0] in \
                    MANAGED_ARGUMENT_KEYS:
                continue
            if quiet_boot and match and match.group(1) == '-v':
                continue
            kept.append(line)
            continue
        if stripped.startswith('[') and stripped.endswith(']'):
            section = stripped
            kept.append(line)
            continue
        if section == '[payload]' and re.match(r'^size_mib\s*=', stripped):
            kept.append(f'size_mib = {size_mib}\n')
            if no_entry_bars:
                kept.append('entry_probe_no_bars = true\n')
            found_size = True
        elif (no_entry_bars and section == '[payload]' and
              re.match(r'^entry_probe_no_bars\s*=', stripped)):
            continue
        elif (section == '[payload]' and
              re.match(r'^kernel_args\s*=', stripped)):
            in_kernel_args = True
            kept.append(line)
        elif (section == '[payload.adt]' and
              re.match(r'^packed_data_ramdisk\s*=', stripped)):
            kept.append('packed_data_ramdisk = true\n' if packed else
                        'packed_data_ramdisk = false\n')
            found_packed = True
        elif (section == '[payload.adt]' and
              re.match(r'^owned_memory_size\s*=', stripped)):
            found_owned = True
            kept.append(f'owned_memory_size = "{owned_memory_size}"\n'
                        if owned_memory_size is not None else line)
        else:
            kept.append(line)
    if not found_size or not found_packed:
        raise SystemExit('board.toml lacks [payload] size_mib or '
                         '[payload.adt] packed_data_ramdisk')
    if owned_memory_size is not None and not found_owned:
        raise SystemExit('board.toml lacks [payload.adt] owned_memory_size')
    return ''.join(kept)


def restore_device_tree(unixnu, device, tree, workdir):
    """Undo temporary-device assembly before its sources can be removed."""
    subprocess.run(
        [sys.executable, str(unixnu / 'unixnu'), 'tree', '-D', str(device)],
        cwd=unixnu, check=True)
    if not tree.is_dir():
        raise RuntimeError('tree restoration did not produce the expected tree')
    for directory, folders, files in os.walk(tree, followlinks=False):
        for name in folders + files:
            link = Path(directory) / name
            if link.is_symlink() and link.resolve().is_relative_to(workdir.resolve()):
                raise RuntimeError(
                    f'tree restoration left a temporary source link: '
                    f'{link.relative_to(tree)}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', type=Path, default=ROOT)
    parser.add_argument('--unixnu', type=Path)
    parser.add_argument('--uefi', type=Path,
                        help='Mu-Silicium checkout for the panic screen '
                             '(default: sibling Mu-Silicium)')
    parser.add_argument('--data-ramdisk', type=Path)
    parser.add_argument('--data-ramdisk-manifest', type=Path,
                        help='fixture.json describing the data-ramdisk '
                             'diagnostic; required for the observation '
                             'personalities, which require fs-timer-hold')
    parser.add_argument('--data-seed-manifest', type=Path,
                        help='seed.json describing the packed owner Data seed; '
                             'required for emmc-block-3-root-data')
    parser.add_argument('--skip-setup-additions', type=Path,
                        help='emitted S5z5 additions directory')
    parser.add_argument('--data-seed-report', type=Path,
                        help='seed-build.json from the root seed builder; '
                             'required when the seed declares launchd_disabled')
    parser.add_argument('--require-launchd-policy', action='store_true',
                        help='fail unless the seed carries an approved exact '
                             'root-owned launchd disabled.plist')
    parser.add_argument('--require-launchd-watchdog-policy',
                        action='store_true',
                        help='deprecated alias for --require-launchd-policy')
    parser.add_argument('--trust-cache', type=Path)
    parser.add_argument('--owner-trust-cache', action='store_true',
                        help='use --owner-trust-cache instead of --trust-cache')
    parser.add_argument('--gpu-addon', type=Path,
                        help='optional NGPUADD2 addon file for diagnostic payloads')
    parser.add_argument('--kernel', type=Path,
                        help='prelinked kernel Mach-O to package (default: the '
                             'UniXNU build-tree kernel)')
    parser.add_argument('--unique-chip-id')
    parser.add_argument('--diagnostic', choices=tuple(DIAGNOSTICS))
    parser.add_argument('--kernel-arg', action='append', default=[],
                        help='extra kernel argument; repeatable')
    parser.add_argument('--payload-size-mib', type=int, default=80)
    parser.add_argument('--owned-memory-size', metavar='HEX',
                        help='override [payload.adt] owned_memory_size for '
                             'this diagnostic payload (e.g. 0x7c000000)')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--manifest', type=Path)
    parser.add_argument('--no-entry-bars', action='store_true',
                        help='keep firmware boot artwork through kernel entry')
    parser.add_argument('--quiet-boot', action='store_true',
                        help='omit the board default verbose boot token')
    parser.add_argument('--force', action='store_true')
    parser.add_argument('--keep-workdir', action='store_true')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()

    if args.self_test:
        board = (args.device / 'board.toml').read_text()
        transformed = set_diagnostic_board(board, 80)
        parsed = tomllib.loads(transformed)
        assert parsed['payload']['size_mib'] == 80
        assert parsed['payload']['adt']['packed_data_ramdisk'] is False
        packed = tomllib.loads(set_diagnostic_board(board, 80, True))
        assert packed['payload']['adt']['packed_data_ramdisk'] is True
        owned = tomllib.loads(set_diagnostic_board(
            board, 80, owned_memory_size='0x7c000000'))
        assert owned['payload']['adt']['owned_memory_size'] == '0x7c000000'
        stripped_args = parsed['payload']['kernel_args']
        assert 'gta4l-emmc-block=3' not in stripped_args
        assert 'gta4l-data-persist=3' not in stripped_args
        assert 'gta4l-store-verify=0' not in stripped_args
        assert 'gta4l-cpufreq=1' in stripped_args
        assert '-v' in stripped_args
        quiet = tomllib.loads(set_diagnostic_board(
            board, 80, quiet_boot=True, no_entry_bars=True))
        assert '-v' not in quiet['payload']['kernel_args']
        assert quiet['payload']['entry_probe_no_bars'] is True
        reparsed = tomllib.loads(set_diagnostic_board(
            set_diagnostic_board(board, 80, no_entry_bars=True),
            80, no_entry_bars=True))
        assert reparsed['payload']['entry_probe_no_bars'] is True
        print('PASS: diagnostic board forces size_mib=80, raw by default, '
              'packed and owned-memory overrides on request, and strips the '
              'board store and diagnostic arguments')
        return 0

    required = ['trust_cache', 'unique_chip_id', 'diagnostic', 'output']
    if args.diagnostic not in NO_DATA_RAMDISK_DIAGNOSTICS:
        required.append('data_ramdisk')
    if args.diagnostic in ROOT_DATA_DIAGNOSTICS:
        required.append('data_seed_manifest')
    missing = [name for name in required if getattr(args, name) is None]
    if missing:
        parser.error('missing required options: ' +
                     ', '.join('--' + name.replace('_', '-')
                               for name in missing))
    device = args.device.resolve()
    unixnu = (args.unixnu or (device.parent / 'UniXNU')).resolve()
    uefi = (args.uefi or (unixnu.parent / 'Mu-Silicium')).resolve()
    output = args.output.resolve()
    manifest_path = (args.manifest.resolve() if args.manifest else
                     Path(str(output) + '.manifest.json'))
    if not (device / 'board.toml').is_file():
        raise SystemExit(f'{device}: board.toml not found')
    if not (unixnu / 'unixnu').is_file():
        raise SystemExit(f'{unixnu}: unixnu not found')
    if not uefi.is_dir():
        raise SystemExit(f'{uefi}: Mu-Silicium checkout not found')
    if args.diagnostic in NO_DATA_RAMDISK_DIAGNOSTICS:
        if args.data_ramdisk is not None:
            raise SystemExit(
                f'--diagnostic {args.diagnostic} boots from the verified eMMC '
                'window; do not pass --data-ramdisk')
        if args.data_ramdisk_manifest is not None:
            raise SystemExit(
                f'--diagnostic {args.diagnostic} has no Data ramdisk; '
                'do not pass --data-ramdisk-manifest')
        if args.data_seed_manifest is not None:
            raise SystemExit(
                f'--diagnostic {args.diagnostic} has no Data ramdisk; '
                'do not pass --data-seed-manifest')
    if args.diagnostic in ROOT_DATA_DIAGNOSTICS:
        if args.data_ramdisk_manifest is not None:
            raise SystemExit(
                f'--diagnostic {args.diagnostic} uses the owner Data seed; '
                'do not pass the fs-timer --data-ramdisk-manifest')
        if args.data_ramdisk.read_bytes()[:8] != b'DBRDISK1':
            raise SystemExit(
                f'{args.data_ramdisk}: root-data requires the packed DBRDISK1 '
                'seed')
    if args.data_ramdisk is not None and not args.data_ramdisk.is_file():
        raise SystemExit(f'{args.data_ramdisk}: data ramdisk not found')
    if not args.trust_cache.is_file():
        raise SystemExit(f'{args.trust_cache}: trust cache not found')
    if args.gpu_addon is not None and not args.gpu_addon.is_file():
        raise SystemExit(f'{args.gpu_addon}: gpu addon not found')
    if args.kernel is not None and not args.kernel.is_file():
        raise SystemExit(f'{args.kernel}: kernel not found')
    if output.exists() and not args.force:
        raise SystemExit(f'{output}: output exists; pass --force to replace')
    if manifest_path.exists() and not args.force:
        raise SystemExit(f'{manifest_path}: manifest exists; pass --force')
    if args.payload_size_mib <= 0:
        raise SystemExit('--payload-size-mib must be positive')

    board = (device / 'board.toml').read_text()
    config = tomllib.loads(board)
    os_profile = config['board']['os_profile']
    board_hash = sha(device / 'board.toml')
    data_hash = sha(args.data_ramdisk) if args.data_ramdisk else None
    trust_hash = sha(args.trust_cache)

    data_ramdisk_manifest = None
    data_ramdisk_diagnostic = None
    data_ramdisk_hold = None
    data_ramdisk_manifest_hash = None
    if args.data_ramdisk_manifest is not None:
        if not args.data_ramdisk_manifest.is_file():
            raise SystemExit(
                f'{args.data_ramdisk_manifest}: data-ramdisk manifest not found')
        try:
            data_ramdisk_manifest = json.loads(
                args.data_ramdisk_manifest.read_text())
        except json.JSONDecodeError as error:
            raise SystemExit(
                f'{args.data_ramdisk_manifest}: invalid JSON: {error}')
        data_ramdisk_diagnostic = data_ramdisk_manifest.get('diagnostic')
        if data_ramdisk_diagnostic not in DATA_RAMDISK_DIAGNOSTICS:
            raise SystemExit(
                f'{args.data_ramdisk_manifest}: unknown or missing '
                'data-ramdisk diagnostic; expected one of ' +
                ', '.join(DATA_RAMDISK_DIAGNOSTICS))
        data_ramdisk_hold = data_ramdisk_diagnostic == 'fs-timer-hold'
        declared_hold = data_ramdisk_manifest.get('hold_after_success')
        if declared_hold is not None and declared_hold != data_ramdisk_hold:
            raise SystemExit(
                f'{args.data_ramdisk_manifest}: hold_after_success disagrees '
                'with the diagnostic')
        data_ramdisk_manifest_hash = sha(args.data_ramdisk_manifest)
    data_seed = None
    data_seed_manifest_hash = None
    if args.data_seed_manifest is not None:
        if args.diagnostic not in ROOT_DATA_DIAGNOSTICS:
            raise SystemExit(
                '--data-seed-manifest is only for emmc-block-3-root-data')
        if not args.data_seed_manifest.is_file():
            raise SystemExit(
                f'{args.data_seed_manifest}: data-seed manifest not found')
        try:
            data_seed = json.loads(args.data_seed_manifest.read_text())
        except json.JSONDecodeError as error:
            raise SystemExit(
                f'{args.data_seed_manifest}: invalid JSON: {error}')
        if data_seed.get('guest_mutable') is not True:
            raise SystemExit(
                f'{args.data_seed_manifest}: seed is not guest mutable')
        if (data_seed.get('owner_keybag_created') is not False or
                data_seed.get('os_inputs_modified') is not False):
            raise SystemExit(
                f'{args.data_seed_manifest}: seed provenance is not clean')
        try:
            uuid.UUID(data_seed['volume_uuid'])
        except (KeyError, ValueError):
            raise SystemExit(
                f'{args.data_seed_manifest}: invalid volume UUID')
        if args.diagnostic in ROOT_DATA_DIAGNOSTICS:
            sys.path.insert(0, str(unixnu / 'drivers/DarwinBoot/Test'))
            import packed_ramdisk
            try:
                packed, _ = packed_ramdisk.inspect(args.data_ramdisk)
            except ValueError as error:
                raise SystemExit(f'{args.data_ramdisk}: {error}')
            if (not packed['packed'] or
                    packed['bytes'] != data_seed.get('bytes') or
                    packed['sha256'] != data_seed.get('sha256')):
                raise SystemExit(
                    f'{args.data_seed_manifest}: logical seed does not match '
                    'the packed image')
            data_seed['packed'] = packed
            if args.data_seed_report is not None and not data_seed.get(
                    'launchd_disabled'):
                raise SystemExit(
                    f'{args.data_seed_report}: a seed report requires a seed '
                    'that declares launchd_disabled')
            if variant_is_skip_setup(data_seed):
                if args.skip_setup_additions is None:
                    raise SystemExit(
                        'the S5z5 seed requires --skip-setup-additions naming '
                        'the emitted reference additions')
                directory = args.skip_setup_additions
                additions_path = directory / 'additions.json'
                if not additions_path.is_file():
                    raise SystemExit(f'{additions_path}: not found')
                tool = load_skip_setup()
                try:
                    tool.load_additions(directory, '21H461', True)
                except SystemExit as error:
                    raise SystemExit(f'{directory}: {error}')
                emitted = json.loads(additions_path.read_text())
                if ({k: v for k, v in emitted.items() if k != 'files'} !=
                        expected_skip_setup()):
                    raise SystemExit(
                        f'{directory}: additions differ from the reference set')
                data_seed['skip_setup'] = {
                    'reference_sha256': emitted['reference_sha256'],
                    'build': emitted['build'],
                    'no_auto_dim': emitted['no_auto_dim'],
                    'additions': emitted['additions'],
                    'entry_ids': emitted['entry_ids'],
                    'additions_manifest_sha256': sha(additions_path),
                    'reference_table_sha256': hashlib.sha256(
                        json.dumps(expected_skip_setup(), sort_keys=True,
                                   separators=(',', ':')).encode()).hexdigest(),
                }
            if data_seed.get('launchd_disabled'):
                if args.data_seed_report is None:
                    raise SystemExit(
                        f'{args.data_seed_manifest}: launchd_disabled requires '
                        '--data-seed-report')
                if not args.data_seed_report.is_file():
                    raise SystemExit(
                        f'{args.data_seed_report}: seed report not found')
                try:
                    seed_report = json.loads(
                        args.data_seed_report.read_text())
                except json.JSONDecodeError as error:
                    raise SystemExit(
                        f'{args.data_seed_report}: invalid JSON: {error}')
                check_launchd_watchdog_policy(
                    data_seed, seed_report, sha(args.data_seed_report),
                    args.data_ramdisk, str(args.data_seed_manifest))
                data_seed['report'] = {
                    'path': str(args.data_seed_report.resolve()),
                    'sha256': sha(args.data_seed_report),
                }
            elif (args.require_launchd_policy or
                  args.require_launchd_watchdog_policy):
                raise SystemExit(
                    f'{args.data_seed_manifest}: --require-launchd-policy '
                    'needs the exact approved root-owned disabled.plist')
        else:
            if data_seed.get('sha256') != data_hash:
                raise SystemExit(
                    f'{args.data_seed_manifest}: sha256 does not match the seed')
            if data_seed.get('bytes') != args.data_ramdisk.stat().st_size:
                raise SystemExit(
                    f'{args.data_seed_manifest}: bytes does not match the seed')
        data_seed_manifest_hash = sha(args.data_seed_manifest)
    if args.diagnostic in OBSERVATION_DIAGNOSTICS:
        if data_ramdisk_diagnostic is None:
            raise SystemExit(
                'the observation personalities require '
                '--data-ramdisk-manifest naming the fs-timer-hold fixture; '
                'the old fs-timer fixture panics after success and can '
                'preempt the eMMC report')
        if not data_ramdisk_hold:
            raise SystemExit(
                f'{args.data_ramdisk_manifest}: the observation '
                'personalities require the fs-timer-hold data ramdisk; got '
                f'{data_ramdisk_diagnostic}')

    out_dir = Path(os.environ.get('UNIXNU_OUT') or unixnu / 'out').expanduser()
    if not out_dir.is_absolute():
        out_dir = unixnu / out_dir

    workdir = Path(tempfile.mkdtemp(prefix='gta4l-diagnostic-payload-'))
    try:
        temp_device = workdir / device.name
        shutil.copytree(
            device, temp_device,
            ignore=shutil.ignore_patterns('.git', 'out', 'build',
                                          '__pycache__', '*.pyc'))
        (temp_device / 'board.toml').write_text(
            set_diagnostic_board(board, args.payload_size_mib,
                                 args.diagnostic in
                                 (ROOT_DATA_DIAGNOSTICS +
                                  SCRATCH_DIAGNOSTICS),
                                 args.owned_memory_size, args.quiet_boot,
                                 args.no_entry_bars))
        temp_hash = sha(temp_device / 'board.toml')

        command = [
            sys.executable, str(unixnu / 'unixnu'), 'build', 'payload',
            '-D', str(temp_device),
            '--uefi', str(uefi),
            *(['--kernel', str(args.kernel.resolve())] if args.kernel else []),
            '--unique-chip-id', args.unique_chip_id,
            *(['--data-ramdisk', str(args.data_ramdisk.resolve())]
              if args.data_ramdisk else []),
            '--owner-trust-cache' if args.owner_trust_cache else '--trust-cache',
            str(args.trust_cache.resolve()),
            *(['--gpu-addon', str(args.gpu_addon.resolve())]
              if args.gpu_addon else []),
        ]
        for value in args.kernel_arg:
            command.append('--kernel-arg=' + value)
        for token in DIAGNOSTICS[args.diagnostic].split():
            command.append('--kernel-arg=' + token)
        print('+ ' + ' '.join(command), flush=True)
        subprocess.run(command, cwd=unixnu, check=True)

        built = out_dir / 'gta4l' / os_profile / 'gta4l/payload/payload.img'
        built_json = built.with_name('payload.json')
        if not built.is_file():
            raise SystemExit(f'{built}: payload output not found')

        contract = subprocess.run(
            [sys.executable, str(CHECKER), '--payload', str(built),
             '--expect-diagnostic', args.diagnostic, '--json'],
            capture_output=True, text=True)
        if contract.returncode != 0:
            if contract.stdout:
                print(contract.stdout, file=sys.stderr)
            if contract.stderr:
                print(contract.stderr, file=sys.stderr)
            raise SystemExit('payload/ADT contract failed; output not published')
        contract_result = json.loads(contract.stdout)

        output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(built, output)
        output_hash = sha(output)

        manifest = {
            'schema_version': 1,
            'created_utc': datetime.datetime.now(
                datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ'),
            'device': str(device),
            'unixnu': str(unixnu),
            'uefi': str(uefi),
            'kernel': ({
                'path': str(args.kernel.resolve()),
                'sha256': sha(args.kernel),
            } if args.kernel else None),
            'os_profile': os_profile,
            'source_board_sha256': board_hash,
            'diagnostic_board_sha256': temp_hash,
            'payload_size_mib': args.payload_size_mib,
            'owned_memory_size': args.owned_memory_size,
            'packed_data_ramdisk': args.diagnostic in ROOT_DATA_DIAGNOSTICS,
            'quiet_boot': args.quiet_boot,
            'no_entry_bars': args.no_entry_bars,
            'diagnostic': args.diagnostic,
            'diagnostic_argument': DIAGNOSTICS[args.diagnostic],
            'kernel_args': args.kernel_arg,
            'data_ramdisk': ({
                'path': str(args.data_ramdisk.resolve()),
                'bytes': args.data_ramdisk.stat().st_size,
                'sha256': data_hash,
                'manifest': (str(args.data_ramdisk_manifest.resolve())
                             if args.data_ramdisk_manifest else None),
                'manifest_sha256': data_ramdisk_manifest_hash,
                'diagnostic': data_ramdisk_diagnostic,
                'hold_after_success': data_ramdisk_hold,
            } if args.data_ramdisk else None),
            'data_seed': ({
                'path': str(args.data_seed_manifest.resolve()),
                'manifest_sha256': data_seed_manifest_hash,
                'volume_uuid': data_seed['volume_uuid'],
                'seed': data_seed.get('seed'),
                'packed': data_seed.get('packed'),
                'launchd_disabled': data_seed.get('launchd_disabled'),
                'metadata_repair': data_seed.get('metadata_repair'),
                'skip_setup': data_seed.get('skip_setup'),
                'report': data_seed.get('report'),
            } if data_seed else None),
            'trust_cache': {
                'path': str(args.trust_cache.resolve()),
                'bytes': args.trust_cache.stat().st_size,
                'sha256': trust_hash,
                'owner': args.owner_trust_cache,
            },
            'output': {
                'path': str(output),
                'bytes': output.stat().st_size,
                'sha256': output_hash,
            },
            'unixnu_payload_json': str(built_json),
            'payload_contract': contract_result,
            'command': command,
        }
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
        print(f'wrote {output} ({output.stat().st_size} bytes, {output_hash})')
        print(f'wrote {manifest_path}')
        return 0
    finally:
        # Preparation repoints the shared tree at temp_device. Restore even
        # on build/checker failure and --keep-workdir. A failed restoration
        # must retain its sources and return an error, not dangling links.
        try:
            restore_device_tree(
                unixnu, device,
                out_dir / 'gta4l' / os_profile / 'gta4l/tree', workdir)
        except BaseException:
            print('device tree restoration failed; temporary sources retained '
                  f'at {workdir}', file=sys.stderr)
            raise
        if args.keep_workdir:
            print(f'kept workdir {workdir}')
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
