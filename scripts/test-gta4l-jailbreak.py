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
TWEAK = ROOT / 'patches' / 'xnu-11417' / 'gta4l-jailbreak-tweak.patch'
STAGED = ROOT / 'patches' / 'xnu-11417' / 'gta4l-staged-apps.patch'
SERIES18 = [ROOT / 'patches' / 'xnu' / 'series-18',
            ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = ROOT / 'patches' / 'xnu' / 'series'


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [BUILDER, PATCH, SANDBOX, PERSONA, TWEAK, STAGED, *SERIES18, SERIES17]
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
            'jb/.installed_dopamine', 'add_pwd_mkdb_job', 'pwd_mkdb',
            'org.unixnu.gta4l-pwd-mkdb', 'sign_launchd_plist',
            'org.unixnu.gta4l-ellekit-loader', 'add_ellekit_loader_job',
            'ELLEKIT_LOADER_JOB', 'thin_arm64_macho',
            '/var/jb/usr/bin/sbreload',
            'ellekit_1.2_iphoneos-arm64.deb',
            'e21dc91bdc1be193dc915daecfff45256239b4fe583a36861e662ab1f43906dc',
            'preferenceloader_2.2.8_iphoneos-arm64.deb',
            'a22e3a248ea18a6fae3ea0ae8f55f5f31f246cd63041cf3ed0c756c2046671dd',
            'usr/lib/TweakInject/',
            'jb/bin/bash', 'jb/var/mobile/Library/Preferences',
            'libkrw0-tfp0_1.1.1-2_iphoneos-arm64.deb',
            'be27d936f73ee220160058cac7f7360988232da1053979ffaa7651a14f15ec80',
            'VIRTUAL_PACKAGES', 'add_virtual_packages', 'collect_deb_package',
            'libkrw0_tfp0',
            "bytes.fromhex('1f2003d5')"):
        assert needle in builder, needle
    patch = PATCH.read_text()
    for needle in (
            'NGPUADD3', 'native_jb_addon_mkdir', 'native_jb_addon_symlink',
            'native_jb_addon_write', 'native_jb_addon_prefs',
            'native_staged_apps_prefs_apply', 'SBShowNonDefaultSystemApps',
            '/private/var/jb', '/private/var/staged_system_apps',
            'gta4l-jb-18-v5', 'staged/', 'native_gpu_addon_install_v3',
            'GTA4L-JB:', 'struct symlink_args request = {.path = scratch, .link = scratch + 0x800};',
            'copyout(target_buf, request.path,', 'copyout(path, request.link,',
            'native_jb_addon_rmdir', 'native_jb_addon_rename',
            'native_jb_addon_migrate_dir', 'preserving live dpkg/status',
            'GTA4L-JB: fail kind=%u err=%d path=%s'):
        assert needle in patch, needle
    sandbox = SANDBOX.read_text()
    for needle in (
            'mac_vnode_is_jailbreak_path', '/private/var/jb',
            'mac_vnode_is_jailbreak_lookup', 'mac_vnode_is_jailbreak_preflight',
            'MAC_CHECK_SKIP_SANDBOX', 'mac_access_mode_is_readonly',
            'MAP_PRIVATE', 'file_check_mmap', 'exec_spawnattr_getmacpolicyinfo',
            '"Sandbox"', 'exec_suid_on_data_allowed', '/private/var/staged_system_apps',
            'MNT_NOSUID', 'com.apple.sandbox.executable'):
        assert needle in sandbox, needle
    persona = PERSONA.read_text()
    for needle in (
            'px_persona->pspi_uid == 0', 'SPAWN_SUBSYSTEM_ROOT_ENTITLEMENT',
            'IOCurrentTaskHasEntitlement(SPAWN_SUBSYSTEM_ROOT_ENTITLEMENT)'):
        assert needle in persona, needle
    tweak = TWEAK.read_text()
    for needle in (
            'gta4l_jb_trust_cdhash', 'allow_legacy_caches = true',
            'GTA4L_JB_DYNAMIC_TC_MAX', 'kTCTypeLegacy',
            'mac_vnode_is_ellekit_path', 'mac_vnode_is_ellekit_loader',
            '/private/var/jb/usr/libexec/ellekit/loader',
            '/private/var/jb/usr/lib/ellekit/',
            'mac_caller_is_ellekit_loader', 'task_for_pid-allow',
            'mac_proc_check_remote_thread_create', 'mac_proc_check_get_task',
            'vm_map_cs_enforcement_set', 'vm_map_switch_protect',
            'uap->call == 90 || uap->call == 91', '0x22ULL',
            'csblob_get_cdhash', 'csblob_get_hashtype'):
        assert needle in tweak, needle
    staged = STAGED.read_text()
    assert 'gta4l-apps-18-ls-v8' in staged
    for series in SERIES18:
        lines = [line.strip() for line in series.read_text().splitlines()
                 if line.strip() and not line.lstrip().startswith('#')]
        entry = 'device:patches/xnu-11417/gta4l-jailbreak-addon.patch'
        sandbox_entry = 'device:patches/xnu-11417/gta4l-jailbreak-sandbox.patch'
        persona_entry = 'device:patches/xnu-11417/gta4l-jailbreak-persona.patch'
        tweak_entry = 'device:patches/xnu-11417/gta4l-jailbreak-tweak.patch'
        assert lines.count(entry) == 1, series.name
        assert lines.count(sandbox_entry) == 1, series.name
        assert lines.count(persona_entry) == 1, series.name
        assert lines.count(tweak_entry) == 1, series.name
        assert lines.index(entry) < lines.index(sandbox_entry) < lines.index(persona_entry) < lines.index(tweak_entry) < lines.index('device:patches/xnu/gta4l-usb.patch')
        assert lines.index('device:patches/xnu-11417/gta4l-staged-apps.patch') < lines.index(entry)
    assert 'gta4l-jailbreak-addon.patch' not in SERIES17.read_text()
    assert 'gta4l-jailbreak-sandbox.patch' not in SERIES17.read_text()
    assert 'gta4l-jailbreak-persona.patch' not in SERIES17.read_text()
    assert 'gta4l-jailbreak-tweak.patch' not in SERIES17.read_text()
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
