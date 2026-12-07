#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the S5z35 CPU-frequency wiring.

The sm6115 boot chain leaves the A73 cluster at the lowest qcom,cpufreq-hw
performance state, so S5z35 writes the highest non-turbo XO row before
userland starts. This gate pins:

  - both domain bases (0xF521000 A53, 0xF523000 A73);
  - the qcom_soc_data offsets (LUT 0x110, 32-byte rows, perf state 0x920,
    current vote 0x704, per-core DCVS flag 0xBC bit 0);
  - the "XO row, not turbo, nonzero multiplier" selection;
  - the enable-bit guard that prevents a write to a disabled block;
  - the opt-in `gta4l-cpufreq=1` argument and the post-autoconf call in bsd_init;
  - the `cf=`/`now=` fields on the diagnostic line.

Every pinned needle is removed once as a control and must be reported.
No kernel, image or device is touched.
"""
import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TREE = (ROOT.parent / 'UniXNU/out/gta4l/ipados-17.7.11-21H461'
        '/gta4l/tree/.cache/xnu-work')
PATCH = ROOT / 'patches/xnu/gta4l-s5z35-cpufreq.patch'
SERIES = ROOT / 'patches/xnu/series'

NEEDLES = [
    ('a53-base', 'exec', '0x0F521000ULL'),
    ('a73-base', 'exec', '0x0F523000ULL'),
    ('lut-offset', 'exec', '#define GTA4L_EPSS_LUT 0x110U'),
    ('lut-row', 'exec', '#define GTA4L_EPSS_LUT_ROW 32U'),
    ('perf-state', 'exec', '#define GTA4L_EPSS_PERF_STATE 0x920U'),
    ('current-vote', 'exec', '#define GTA4L_EPSS_CURRENT_VOTE 0x704U'),
    ('dcvs-ctrl', 'exec', '#define GTA4L_EPSS_DCVS_CTRL 0xBCU'),
    ('xo-row', 'exec', '((row >> 30) == 1U)'),
    ('not-turbo', 'exec', '(((row >> 16) & 7U) != 1U)'),
    ('enable-guard', 'exec', 'if ((ctl & 1U) == 0U) {'),
    ('modalias', 'exec', 'PE_parse_boot_argn("gta4l-cpufreq", &mode'),
    ('early-call', 'bsd', '\tgta4l_cpufreq_init();'),
    ('line-fields', 'exec', '"cf=%d/%u,%d/%u now=%u"'),
    ('line-separator', 'exec', '"\\ngta4l s5z34: c=%u/%u/%u/%u/%u/%u/%u "'),
    ('board-arg', 'board', '"gta4l-cpufreq=1",'),
    ('series-entry', 'series', 'gta4l-s5z35-cpufreq.patch'),
]


def load(device, tree):
    return {
        'exec': (tree / 'bsd/kern/kern_exec.c').read_text(),
        'bsd': (tree / 'bsd/kern/bsd_init.c').read_text(),
        'board': (device / 'board.toml').read_text(),
        'series': SERIES.read_text(),
        'patch': PATCH.read_text(),
    }


def structural(texts):
    bad = []
    # The apply call must be after the enable check and the row selection, or a
    # disabled domain could still be written.
    guard = texts['exec'].find('if ((ctl & 1U) == 0U) {')
    write = texts['exec'].find('gta4l_epss_write(base, GTA4L_EPSS_PERF_STATE')
    if (guard < 0) or (write < 0) or (guard > write):
        bad.append('write-before-guard')
    # Exactly one call, in bsd_init after bsd_autoconf; the old load_init_program call is gone.
    if texts['bsd'].count('gta4l_cpufreq_init();') != 1:
        bad.append('call-count')
    if 'gta4l_cpufreq_init();' in texts['exec']:
        bad.append('late-call')
    autoconf = texts['bsd'].find('bsd_autoconf();')
    call = texts['bsd'].find('gta4l_cpufreq_init();')
    mount = texts['bsd'].find('vfs_mountroot()')
    if autoconf < 0 or call < 0 or mount < 0 or not (autoconf < call < mount):
        bad.append('call-placement')
    if 'gta4l-cpufreq=1' not in texts['board']:
        bad.append('board-arg')
    if '"\\ngta4l s5z34:' not in texts['patch']:
        bad.append('patch-separator')
    return bad


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', type=Path, default=ROOT)
    parser.add_argument('--tree', type=Path, default=TREE)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    for path in (args.device / 'board.toml', args.tree / 'bsd/kern/kern_exec.c',
                 args.tree / 'bsd/kern/bsd_init.c', PATCH, SERIES):
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    texts = load(args.device, args.tree)
    bad = [name for name, key, needle in NEEDLES
           if needle not in texts[key]] + structural(texts)
    if bad:
        raise SystemExit('S5z35 wiring missing: ' + ', '.join(bad))

    rejected = []
    for name, key, needle in NEEDLES:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(needle, '')
        if name not in [item[0] for item in NEEDLES
                        if item[2] not in mutated[item[1]]]:
            raise SystemExit(f'{name}: removal was not detected')
        rejected.append(name)

    controls = [
        ('guard', 'exec', 'if ((ctl & 1U) == 0U) {', 'if (ctl == 0xdeadU) {'),
        ('arg', 'board', '"gta4l-cpufreq=1",', '"gta4l-cpufreq=0",'),
        ('sep', 'patch', '"\\ngta4l s5z34: c=', '"gta4l s5z34: c='),
        ('autoconf', 'bsd', '\tbsd_autoconf();\n', '\t/* removed */\n'),
    ]
    for name, key, old, new in controls:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(old, new, 1)
        if not structural(mutated):
            raise SystemExit(f'{name}: control was not detected')
    print('PASS S5z35 cpufreq wiring: both domains, qcom_soc_data offsets, '
          'XO/non-turbo row choice, enable guard before the write, opt-in '
          'argument, one post-autoconf call, cf/now fields and the line '
          'separator; '
          f'controls rejected: {len(rejected)} needles + 3 structural')


if __name__ == '__main__':
    main()
