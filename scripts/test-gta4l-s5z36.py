#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the S5z36 measurement wiring.

S5z36 is a measurement rung: it changes no policy, it makes the boot report
what S5z35 could not. This gate pins:

  - the post-write clock sample: the ArmCpu rearm flag, the per-core mask and
    the `mhz2=` field, sampled from the timer branch;
  - the raw EPSS words (control, chosen LUT row, perf-state readback, current
    vote) and the `cfw=` field that replaces the guessed vote decode;
  - the verified-read phase counters in the block adapter (lock, transport,
    hash, copy), the export and the `vr=`/`cs=` fields;
  - the TSENS v2 monitor read (TM base, Sn_STATUS, VALID before the value)
    and the `t=` field;
  - the `\ngta4l s5z36:` line after the S5z34 line, the offset advance that
    keeps both lines, and the larger timer buffer.

Every pinned needle is removed once as a control and must be reported.
No kernel, image or device is touched.
"""
import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHARED = ROOT.parent / 'UniXNU'
TREE = (SHARED / 'out/gta4l/ipados-17.7.11-21H461'
        '/gta4l/tree/.cache/xnu-work')
PATCH = ROOT / 'patches/xnu/gta4l-s5z36-timing.patch'
SERIES = ROOT / 'patches/xnu/series'
ARMCPU = SHARED / 'drivers/ArmCpu/ArmCpu.cpp'
BLOCK = ROOT / 'package/Gta4lEmmcBlock.cpp'

NEEDLES = [
    ('armcpu-rearm', 'armcpu', 'volatile uint32_t armcpu_clock_rearm = 0;'),
    ('armcpu-mask', 'armcpu', 'armcpu_clock_rearm_mask'),
    ('armcpu-mhz2', 'armcpu', 'volatile uint32_t armcpu_core_mhz2[8];'),
    ('armcpu-sample', 'armcpu', 'measureCoreClockAfterWrite (logicalId);'),
    ('armcpu-rearm-check', 'armcpu', 'armcpu_clock_rearm, __ATOMIC_RELAXED'),
    ('rearm-decl', 'exec', 'extern volatile uint32_t armcpu_clock_rearm;'),
    ('rearm-set', 'exec', '\tarmcpu_clock_rearm = 1;'),
    ('mhz2-decl', 'exec', 'extern volatile uint32_t armcpu_core_mhz2[8];'),
    ('mhz2-field', 'exec',
     '"\\ngta4l s5z36: mhz2=%u/%u/%u/%u/%u/%u/%u/%u "'),
    ('cfw-field', 'exec',
     '"cfw=%08x/%08x/%08x/%08x,%08x/%08x/%08x/%08x "'),
    ('vr-field', 'exec', '"vr=%llu/%llu/%llu/%llu/%llu cs=%llu/%llu "'),
    ('temp-field', 'exec', '"t=%d/%d/%d bw='),
    ('ctl-word', 'exec', 'uint32_t gta4l_cpufreq_ctl[GTA4L_EPSS_DOMAINS];'),
    ('row-word', 'exec', 'uint32_t gta4l_cpufreq_row[GTA4L_EPSS_DOMAINS];'),
    ('state-word', 'exec',
     'uint32_t gta4l_cpufreq_state[GTA4L_EPSS_DOMAINS];'),
    ('vote-word', 'exec',
     'uint32_t gta4l_cpufreq_vote_raw[GTA4L_EPSS_DOMAINS];'),
    ('tsens-base', 'exec', '#define GTA4L_TSENS_TM_PHYS 0x04411000ULL'),
    ('tsens-status', 'exec', '0xA0U + 4U * index'),
    ('tsens-valid', 'exec', 'if ((value & (1U << 21)) == 0U) {'),
    ('tsens-a53', 'exec', 'gta4l_tsens_decic(12)'),
    ('tsens-a73', 'exec', 'gta4l_tsens_decic(10)'),
    ('tsens-display', 'exec', 'gta4l_tsens_decic(14)'),
    ('line-separator', 'exec', '"\\ngta4l s5z36: mhz2=%u'),
    ('line-order', 'exec', '\t\t\twritten += line1;'),
    ('timer-buffer', 'exec', 'char timer[1024];'),
    ('block-ticks', 'block',
     '__asm__ volatile("isb\\n\\tmrs %0, cntvct_el0" : "=r"(value));'),
    ('block-calls', 'block', 'volatile uint64_t gta4l_emmc_verify_calls = 0;'),
    ('block-lock', 'block',
     'volatile uint64_t gta4l_emmc_verify_lock_ticks = 0;'),
    ('block-io', 'block', 'volatile uint64_t gta4l_emmc_verify_io_ticks = 0;'),
    ('block-hash', 'block',
     'volatile uint64_t gta4l_emmc_verify_hash_ticks = 0;'),
    ('block-copy', 'block',
     'volatile uint64_t gta4l_emmc_verify_copy_ticks = 0;'),
    ('block-export', 'block',
     'native_gta4l_emmc_verify_times(uint64_t out[5])'),
    ('block-host-guard', 'block', '#ifdef GTA4L_EMMC_BLOCK_HOST_TEST'),
    ('exec-weak', 'exec', 'native_gta4l_emmc_verify_times(uint64_t *)'),
    ('series-entry', 'series', 'gta4l-s5z36-timing.patch'),
    ('patch-line', 'patch', '"\\ngta4l s5z36: mhz2='),
]


def load(device, tree):
    return {
        'exec': (tree / 'bsd/kern/kern_exec.c').read_text(),
        'armcpu': ARMCPU.read_text(),
        'block': (device / 'package/Gta4lEmmcBlock.cpp').read_text(),
        'series': SERIES.read_text(),
        'patch': PATCH.read_text(),
    }


def structural(texts):
    bad = []
    exec_text = texts['exec']
    armcpu = texts['armcpu']
    block = texts['block']

    # Every domain write must land before the rearm, otherwise a core could
    # sample while one cluster is still at the old row.
    last_write = exec_text.rfind('gta4l_epss_write(')
    rearm = exec_text.find('\tarmcpu_clock_rearm = 1;')
    if (last_write < 0) or (rearm < 0) or (last_write > rearm):
        bad.append('rearm-before-write')

    # The post-write sample must run from the timer branch, after the counter
    # and before the real timer interrupt handler.
    branch = armcpu.find('if (intid == armcpu_timer_intid) {')
    sample = armcpu.find('measureCoreClockAfterWrite (logicalId);')
    handler = armcpu.find('rtclock_intr (0);', branch)
    if (branch < 0) or (sample < 0) or (handler < 0) or \
            not (branch < sample < handler):
        bad.append('sample-not-in-timer')

    # The sample must be gated by the probe and the rearm flag.
    before = armcpu[branch:sample] if (branch >= 0 and sample >= 0) else ''
    if 'gClockProbe' not in before or 'armcpu_clock_rearm' not in before:
        bad.append('sample-ungated')

    # TSENS: VALID must be tested before the value is used.
    valid = exec_text.find('if ((value & (1U << 21)) == 0U) {')
    use = exec_text.find('return (int)(value << 20) >> 20;')
    if (valid < 0) or (use < 0) or (valid > use):
        bad.append('tsens-unvalidated')

    # The phase counters must be added to, not assigned once, or the split
    # would only show the last request.
    for name in ('lock', 'io', 'hash', 'copy'):
        if f'__atomic_fetch_add(&gta4l_emmc_verify_{name}_ticks' not in block \
                and f'&gta4l_emmc_verify_{name}_ticks,' not in block:
            bad.append('counter-' + name)

    # The S5z36 line must follow the S5z34 line and reuse the advanced offset.
    s34 = exec_text.find('"\\ngta4l s5z34: c=')
    s36 = exec_text.find('"\\ngta4l s5z36: mhz2=')
    if (s34 < 0) or (s36 < 0) or (s34 > s36):
        bad.append('line-order')
    if 'written += line1;' not in exec_text:
        bad.append('line-offset')
    return bad


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', type=Path, default=ROOT)
    parser.add_argument('--tree', type=Path, default=TREE)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    for path in (args.tree / 'bsd/kern/kern_exec.c', ARMCPU,
                 args.device / 'package/Gta4lEmmcBlock.cpp', PATCH, SERIES):
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    texts = load(args.device, args.tree)
    bad = [name for name, key, needle in NEEDLES
           if needle not in texts[key]] + structural(texts)
    if bad:
        raise SystemExit('S5z36 wiring missing: ' + ', '.join(bad))

    for name, key, needle in NEEDLES:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(needle, '')
        hit = [item[0] for item in NEEDLES
               if item[2] not in mutated[item[1]]]
        if name not in hit:
            raise SystemExit(f'{name}: removal was not detected')

    controls = [
        ('rearm-before-write', 'exec', [
            ('\tarmcpu_clock_rearm = 1;\n', ''),
            ('\tfor (uint32_t d = 0; d < GTA4L_EPSS_DOMAINS; d++) {\n'
             '\t\tvm_offset_t base;',
             '\tarmcpu_clock_rearm = 1;\n'
             '\tfor (uint32_t d = 0; d < GTA4L_EPSS_DOMAINS; d++) {\n'
             '\t\tvm_offset_t base;'),
        ]),
        ('line-offset', 'exec', [('\t\t\twritten += line1;\n', '')]),
        ('sample-ungated', 'armcpu', [
            ('if (gClockProbe &&\n'
             '          (__atomic_load_n (&armcpu_clock_rearm, '
             '__ATOMIC_RELAXED) != 0)) {',
             'if (0) {'),
        ]),
    ]
    for name, key, edits in controls:
        mutated = dict(texts)
        for old, new in edits:
            assert old in mutated[key], f'{name}: control anchor missing'
            mutated[key] = mutated[key].replace(old, new, 1)
        if not structural(mutated):
            raise SystemExit(f'{name}: control was not detected')
    print('PASS S5z36 measurement wiring: post-write per-core sample in the '
          'timer branch behind the rearm mask, raw EPSS words, verified-read '
          'phase counters and export, TSENS valid-before-value, and the '
          f'S5z36 line after S5z34; controls rejected: {len(NEEDLES)} '
          'needles + 3 structural')


if __name__ == '__main__':
    main()
