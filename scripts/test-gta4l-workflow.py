#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only contract checks for .github/workflows/package.yml.

The workflow is parsed with an available YAML backend (the Python ``yaml``
module, then Ruby Psych).  Both are YAML 1.1 parsers that read the unquoted
``on`` key as a boolean, so the top-level key is normalized before the checks.

The checks are static: manual trigger with profile/release inputs, read-only
permissions, immutable action and source pins, neutral /tmp/gta4l-ci build
root, component patch application, host contract tests before building,
22H390 seven-app/jailbreak/NativeMetal/Wi-Fi supplicant build stages,
first-boot (persist=2) and second-boot (persist=3) image generation, flashable
TWRP zip packaging, fail-closed strict privacy gate before artifact upload,
seed masking without echoing, and shell syntax validation. No network, runner,
build or device operation is performed.
"""
import json
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORKFLOW = ROOT / '.github/workflows/package.yml'
UNIXNU_PIN = 'e6176d38ad6b5d05decaba19cd2b764ef0876ee2'
MU_SILICIUM_PIN = '4a6084d995c1f60f371ba621d592d864eb737b8a'
PROFILE_18 = 'ipados-18.7.12-22H390'
PROFILE_17 = 'ipados-17.7.11-21H461'
ACTIONS = {
    'actions/checkout': '3d3c42e5aac5ba805825da76410c181273ba90b1',
    'actions/setup-python': '6d4fd22b20465ccc0f7354476588e8df7c9ca0e0',
    'actions/cache': '55cc8345863c7cc4c66a329aec7e433d2d1c52a9',
    'actions/upload-artifact': 'cf430e030ddbb5b0abf93d22962f4752f3646cd9',
}
NEUTRAL_STEP = 'Stage neutral workspace and apply component patches'
HOST_STEP = 'Run the host contract tests'
CHECK_STEP = 'Check the profile, sources and patch order'
ADDON_STEP = 'Build NativeMetal GPU, Wi-Fi supplicant and rootless jailbreak addons'
KERNEL_STEP = 'Build 22H390 kernel (pass 1 -> QEMU storage audit -> pass 2), package and firmware'
IMAGES_STEP = 'Build first-boot and second-boot images, TWRP zips and verify privacy'

PYTHON_YAML = """
import json, sys, yaml
with open(sys.argv[1]) as stream:
    print(json.dumps(yaml.safe_load(stream)))
"""
RUBY_YAML = """
require 'yaml'
require 'json'
print JSON.generate(YAML.load_file(ARGV[0]))
"""


def parse_workflow():
    """Return the workflow mapping with the YAML 1.1 ``on`` key normalized."""
    backends = (
        [sys.executable, '-c', PYTHON_YAML, str(WORKFLOW)],
        ['python3', '-c', PYTHON_YAML, str(WORKFLOW)],
        ['ruby', '-e', RUBY_YAML, str(WORKFLOW)],
    )
    problems = []
    for command in backends:
        try:
            result = subprocess.run(command, text=True, capture_output=True)
        except FileNotFoundError:
            problems.append(f'{command[0]}: not installed')
            continue
        if result.returncode == 0 and result.stdout.strip():
            data = json.loads(result.stdout)
            if 'true' in data and 'on' not in data:
                data['on'] = data.pop('true')
            return data
        problems.append(f'{command[0]}: {result.stderr.strip() or "no output"}')
    raise SystemExit('FAIL no YAML parser backend: ' + '; '.join(problems))


class WorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = parse_workflow()
        cls.job = cls.data['jobs']['package']
        cls.steps = cls.job['steps']
        cls.names = [step.get('name', '') for step in cls.steps]

    def step(self, name):
        matches = [step for step in self.steps if step.get('name') == name]
        self.assertEqual(len(matches), 1, name)
        return matches[0]

    def run_text(self, name):
        return self.step(name).get('run', '')

    def test_manual_trigger_permissions_and_concurrency(self):
        self.assertEqual(self.data['name'], 'package')
        dispatch = self.data['on']['workflow_dispatch']
        inputs = dispatch['inputs']
        self.assertEqual(inputs['os_profile']['default'], PROFILE_18)
        self.assertEqual(inputs['os_profile']['options'], [PROFILE_18, PROFILE_17])
        self.assertTrue(inputs['build_twrp_zips']['default'])
        self.assertTrue(inputs['upload_userdata_zip']['default'])
        self.assertEqual(self.data['permissions'], {'contents': 'read'})
        self.assertEqual(self.data['concurrency'], {
            'group': 'package-${{ github.ref }}', 'cancel-in-progress': False})

    def test_job_runner_timeout_and_neutral_root(self):
        self.assertIn('macos-26', str(self.job['runs-on']))
        self.assertIn('macos-15-intel',
                      self.data['on']['workflow_dispatch']['inputs']['runner']['options'])
        self.assertEqual(self.job['timeout-minutes'], 360)
        self.assertEqual(self.job['defaults'], {'run': {'shell': 'bash'}})
        self.assertEqual(self.data['env']['CI_ROOT'], '/tmp/gta4l-ci')
        self.assertEqual(len(set(self.names)), len(self.names))

    def test_checkouts_and_actions_use_immutable_pins(self):
        device = self.step('Check out the device repository')
        self.assertEqual(device['uses'],
                         f'actions/checkout@{ACTIONS["actions/checkout"]}')
        self.assertEqual(device['with']['path'], 'device')
        self.assertIs(device['with']['persist-credentials'], False)

        unixnu = self.step('Check out UniXNU')
        self.assertEqual(unixnu['with']['repository'], 'gta4lunix/UniXNU')
        self.assertEqual(unixnu['with']['ref'], UNIXNU_PIN)
        self.assertEqual(unixnu['with']['submodules'], 'recursive')
        self.assertIs(unixnu['with']['persist-credentials'], False)

        firmware = self.step('Check out Mu-Silicium')
        self.assertEqual(firmware['with']['repository'], 'gta4lunix/Mu-Silicium')
        self.assertEqual(firmware['with']['ref'], MU_SILICIUM_PIN)
        self.assertIs(firmware['with']['persist-credentials'], False)

        for step in self.steps:
            uses = step.get('uses')
            if uses is not None:
                action, _, ref = uses.partition('@')
                self.assertIn(action, ACTIONS, uses)
                self.assertRegex(ref, r'^[0-9a-f]{40}$', uses)
                self.assertEqual(ref, ACTIONS[action], uses)
            ref = step.get('with', {}).get('ref')
            if ref is not None:
                self.assertRegex(ref, r'^[0-9a-f]{40}$')

    def test_neutral_workspace_applies_required_component_patches(self):
        neutral = self.run_text(NEUTRAL_STEP)
        for patch in (
            'gta4l-payload-ngpuadd3-mbr.patch',
            'gta4l-ngpuadd3.patch',
            'gta4l-spi-route.patch',
            'gta4l-panel-args-dxe.patch',
        ):
            self.assertIn(patch, neutral)
            matches = list((ROOT / 'patches/components').rglob(patch))
            self.assertEqual(len(matches), 1, patch)
        self.assertIn('mv "$GITHUB_WORKSPACE/device" "$CI_ROOT/UniXNU-gta4l"', neutral)
        self.assertIn('mv "$GITHUB_WORKSPACE/UniXNU" "$CI_ROOT/UniXNU"', neutral)
        self.assertIn('mv "$GITHUB_WORKSPACE/Mu-Silicium" "$CI_ROOT/Mu-Silicium"', neutral)

    def test_tools_include_22H390_and_jailbreak_requirements(self):
        tools = self.run_text('Install and assert tools')
        for package in ('dtc', 'llvm', 'lld', 'cmake', 'mtools', 'ninja', 'unifdef',
                        'zstd', 'qemu', 'openssl@3', 'pigz', 'blacktop/tap/ipsw'):
            self.assertIn(package, tools)
        for tool in ('clang', 'llvm-objcopy', 'llvm-nm', 'llvm-ar', 'llvm-dwarfdump',
                     'fdtput', 'fdtget', 'compression_tool', 'aea', 'ipsw', 'hdiutil',
                     'diskutil', 'mformat', 'mcopy', 'unifdef', 'zstd', 'pigz',
                     'qemu-system-aarch64', 'codesign', 'plutil', 'xcodebuild'):
            self.assertIn(tool, tools)

    def test_seed_is_validated_and_masked_without_being_echoed(self):
        seed = self.step('Validate the platform seed and inputs')
        self.assertEqual(seed['env']['secret_seed'], '${{ secrets.UNIXNU_UNIQUE_CHIP_ID }}')
        self.assertIn('1122334455667788', seed['run'])
        self.assertIn('8877665544332211', seed['run'])
        self.assertIn('^[0-9a-fA-F]{8,16}$', seed['run'])
        self.assertIn('::add-mask::$seed', seed['run'])
        self.assertNotIn('echo "$seed"', seed['run'])
        self.assertNotIn('echo $seed', seed['run'])

    def test_host_contract_tests_precede_builds(self):
        host = self.run_text(HOST_STEP)
        for script in (
            'scripts/test-gta4l-workflow.py',
            'scripts/test-gta4l-packaging.py',
            'scripts/test-gta4l-apps.py',
            'scripts/test-gta4l-jailbreak.py',
            'scripts/test-gta4l-boot-args.py',
            'scripts/test-gta4l-persona-data.py',
            'scripts/test-gta4l-twrp-zips.py',
            'scripts/check-gta4l-release-privacy.py',
        ):
            self.assertIn(script, host)
        host_idx = self.names.index(HOST_STEP)
        self.assertLess(host_idx, self.names.index(CHECK_STEP))
        self.assertLess(host_idx, self.names.index(ADDON_STEP))
        self.assertLess(host_idx, self.names.index(KERNEL_STEP))
        self.assertLess(host_idx, self.names.index(IMAGES_STEP))

    def test_22H390_addons_kernel_twrp_and_privacy_gate(self):
        addons = self.run_text(ADDON_STEP)
        self.assertIn('build-gta4l-native-metal.py', addons)
        self.assertIn('build-gta4l-gpu-addon.py', addons)
        self.assertIn('build-gta4l-wifi-supplicant.py', addons)
        self.assertIn('build-gta4l-jailbreak.py --fetch', addons)

        kernel = self.run_text(KERNEL_STEP)
        self.assertIn('audit-gta4l-storage-interface.py', kernel)
        self.assertIn('check-gta4l-hid-abi.py', kernel)
        self.assertIn('patch-amfi-ce-stack.py', kernel)

        images = self.run_text(IMAGES_STEP)
        self.assertIn('gta4l-data-persist=2', images)
        self.assertIn('gta4l-data-persist=3', images)
        self.assertIn('check-gta4l-payload.py --expect-diagnostic release', images)
        self.assertIn('test-gta4l-boot-args.py --effective', images)
        self.assertIn('check-gta4l-boot-image.py', images)
        self.assertIn('build-gta4l-twrp-zips.py', images)
        self.assertIn('check-gta4l-release-privacy.py --strict-no-runner', images)

        # Privacy gate must run BEFORE every upload-artifact step.
        images_idx = self.names.index(IMAGES_STEP)
        upload_indices = [i for i, s in enumerate(self.steps)
                          if s.get('uses', '').startswith('actions/upload-artifact@')]
        self.assertEqual(len(upload_indices), 3)
        self.assertTrue(all(images_idx < i for i in upload_indices))

    def test_comment_pins_match_checkout_pins(self):
        text = WORKFLOW.read_text()
        self.assertIn(UNIXNU_PIN, text)
        self.assertIn(MU_SILICIUM_PIN, text)

    def test_embedded_shell_scripts_parse(self):
        for step in self.steps:
            script = step.get('run')
            if not script:
                continue
            result = subprocess.run(['bash', '-n'], input=script, text=True,
                                    capture_output=True)
            self.assertEqual(result.returncode, 0,
                             f"{step.get('name')}: {result.stderr.strip()}")


if __name__ == '__main__':
    unittest.main()
