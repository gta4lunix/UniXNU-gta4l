#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static and self-tests for the gta4l 18.7.12 rootless jailbreak addon.

The board builder stages Procursus bootstrap 1900, Sileo 2.5.1,
TrollStore Lite 2.1.1 and ldid into an NGPUADD3 addon; the 22H390 kernel
patch installs jb/, staged/ and the existing /private/var/ngpu prefixes with
symlink/uid/gid/mode support and applies SBShowNonDefaultSystemApps. No
kernel, image or device is touched.
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILDER = ROOT / 'scripts' / 'build-gta4l-jailbreak.py'
PATCH = ROOT / 'patches' / 'xnu-11417' / 'gta4l-jailbreak-addon.patch'
SANDBOX = ROOT / 'patches' / 'xnu-11417' / 'gta4l-jailbreak-sandbox.patch'
PERSONA = ROOT / 'patches' / 'xnu-11417' / 'gta4l-jailbreak-persona.patch'
AMFI = ROOT / 'patches' / 'xnu-11417' / 'gta4l-jailbreak-amfi.patch'
STAGED = ROOT / 'patches' / 'xnu-11417' / 'gta4l-staged-apps.patch'
SERIES18 = [ROOT / 'patches' / 'xnu' / 'series-18',
            ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = ROOT / 'patches' / 'xnu' / 'series'


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [BUILDER, PATCH, SANDBOX, PERSONA, AMFI, STAGED, *SERIES18, SERIES17]
    for path in paths:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    builder = BUILDER.read_text()
    for needle in (
            'NGPUADD3', 'bootstrap-iphoneos-arm64.tar.zst',
            '8354c3aa1ecdad8ebc47d9a76dfca6f830a2b757278068bd33b98bf1d638a9cb',
            'org.coolstar.sileo_2.5.1_iphoneos-arm64.deb',
            '8e3c90e5a7d32f4ca207a0ac30d3cfa8a13dca86a2b4e11cb3f9e5c68d7bc97a',
            'trollstorelite_2.1.1_iphoneos-arm64.deb',
            '61ffce0715de3043abaf995c303a5975ecae87a406eff9219b15d7d0bba17b33',
            'v2.1.5-procursus7-new',
            'b6aa4018e7ef3df9ee3fee5889d162649719109521c5a2136ca98a81fccdf52a',
            'TRIM_PREFIXES', 'TRIM_FILES', 'mirror_staged_apps',
            'link_jb_apps', 'collect_extra_addon',
            'parse_addon_v3', 'build_trust', 'MAX_ENTRIES = 8192',
            "'staged/'", 'TYPE_SYMLINK', 'patch_trollstorelite',
            'patch_macho_page', 'signature_cdhash', 'TROLLSTORE_PATCH_OFFSET = 0x4580',
            'jb/.installed_dopamine', 'add_launchd_jobs', 'pwd_mkdb',
            'org.unixnu.gta4l-pwd-mkdb', 'sign_launchd_plist',
            'org.unixnu.gta4l-tweak-loader', 'ellekit_0.4.3_iphoneos-arm64.deb',
            '19e8423b16a2a0f8f79b98cb209a65e3dd8b7d14fdf38369090b4d53a41d6941',
            'ellekit-loader', '/var/jb/usr/libexec/ellekit/loader',
            'libkrw0-tfp0_1.1.1-2_iphoneos-arm64.deb',
            'be27d936f73ee220160058cac7f7360988232da1053979ffaa7651a14f15ec80',
            'VIRTUAL_PACKAGES', 'add_virtual_packages', 'collect_deb_package',
            'libkrw0_tfp0', 'ellekit', 'macho_cdhashes', 'thin_macho_arm64',
            "bytes.fromhex('1f2003d5')"):
        assert needle in builder, needle
    patch = PATCH.read_text()
    for needle in (
            'NGPUADD3', 'native_jb_addon_mkdir', 'native_jb_addon_symlink',
            'native_jb_addon_write', 'native_jb_addon_prefs',
            'native_staged_apps_prefs_apply', 'SBShowNonDefaultSystemApps',
            '/private/var/jb', '/private/var/staged_system_apps',
            'gta4l-jb-18-v4', 'staged/', 'native_gpu_addon_install_v3',
            'GTA4L-JB:', 'struct symlink_args request = {.path = scratch, .link = scratch + 0x800};',
            'copyout(target_buf, request.path,', 'copyout(path, request.link,'):
        assert needle in patch, needle
    sandbox = SANDBOX.read_text()
    for needle in (
            'mac_vnode_is_jailbreak_path', '/private/var/jb',
            'mpo_file_check_mmap', 'exec_spawnattr_getmacpolicyinfo', '"Sandbox"',
            'exec_suid_on_data_allowed', '/private/var/staged_system_apps',
            'MNT_NOSUID', 'com.apple.sandbox.executable'):
        assert needle in sandbox, needle
    persona = PERSONA.read_text()
    for needle in (
            'px_persona->pspi_uid == 0', 'SPAWN_SUBSYSTEM_ROOT_ENTITLEMENT',
            'IOCurrentTaskHasEntitlement(SPAWN_SUBSYSTEM_ROOT_ENTITLEMENT)'):
        assert needle in persona, needle
    amfi = AMFI.read_text()
    for needle in (
            'mac_policy_is_amfi', 'mac_proc_check_get_task',
            'mpo_vnode_check_signature',
            'mpo_file_check_library_validation', 'mpo_file_check_mmap',
            'mpo_proc_check_get_task_with_flavor',
            'AppleMobileFileIntegrity'):
        assert needle in amfi, needle
    staged = STAGED.read_text()
    assert 'gta4l-apps-18-ls-v8' in staged
    for series in SERIES18:
        lines = [line.strip() for line in series.read_text().splitlines()
                 if line.strip() and not line.lstrip().startswith('#')]
        entry = 'device:patches/xnu-11417/gta4l-jailbreak-addon.patch'
        sandbox_entry = 'device:patches/xnu-11417/gta4l-jailbreak-sandbox.patch'
        persona_entry = 'device:patches/xnu-11417/gta4l-jailbreak-persona.patch'
        amfi_entry = 'device:patches/xnu-11417/gta4l-jailbreak-amfi.patch'
        assert lines.count(entry) == 1, series.name
        assert lines.count(sandbox_entry) == 1, series.name
        assert lines.count(persona_entry) == 1, series.name
        assert lines.count(amfi_entry) == 1, series.name
        assert lines.index(entry) < lines.index(sandbox_entry) < lines.index(persona_entry) < lines.index(amfi_entry) < lines.index('device:patches/xnu/gta4l-usb.patch')
        assert lines.index('device:patches/xnu-11417/gta4l-staged-apps.patch') < lines.index(entry)
    assert 'gta4l-jailbreak-addon.patch' not in SERIES17.read_text()
    assert 'gta4l-jailbreak-sandbox.patch' not in SERIES17.read_text()
    assert 'gta4l-jailbreak-persona.patch' not in SERIES17.read_text()
    assert 'gta4l-jailbreak-amfi.patch' not in SERIES17.read_text()
    result = subprocess.run([sys.executable, '-B', str(BUILDER), '--self-test'],
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit('build-gta4l-jailbreak self-test failed: ' +
                         result.stdout + result.stderr)
    assert result.stdout.startswith('PASS gta4l jailbreak builder self-test')
    print('PASS gta4l jailbreak: NGPUADD3 addon builder, 22H390 kernel routes, '
          'trust CDHash merge and staged app registration tests')


if __name__ == '__main__':
    main()
