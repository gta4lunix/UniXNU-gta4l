#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the T2 touch-to-HID wiring without a device.

Pins the board archive and force-load, the vendored ShengHidInput consumer,
the gta4l probe, the dense physical-slot publish, the HID start gate, the
out-of-lock sink notification and the ABI table. No kernel or device is
touched.
"""
import argparse
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'board.toml'
DEFCONFIG = ROOT / 'configs' / 'gta4l_defconfig'
PROBE = ROOT / 'package' / 'Gta4lHidProbe.cpp'
CONSUMER = ROOT / 'package' / 'NativeHidInput.cpp'
GLUE = ROOT / 'package' / 'Gta4lHimaxTouch.c'
PROTOCOL = ROOT / 'package' / 'HimaxTddiTouch.c'
BUILD = ROOT / 'scripts' / 'build-gta4l-hid-input.py'
ABI = ROOT / 'scripts' / 'gta4l_hid_abi.py'

NEEDLES = [
    ('board-archive', 'board', '"build-gta4l-hid-input.py"'),
    ('board-force-load', 'defconfig', 'libGta4lHidInput.a'),
    ('probe-entry', 'probe', 'gta4l_hid_start(void)'),
    ('probe-family', 'probe', '"com.apple.iokit.IOHIDFamily"'),
    ('probe-event-driver', 'probe',
     '"com.apple.iokit.IOHIDEventDriver"'),
    ('probe-allocate', 'probe', 'native_hid_input_allocate()'),
    ('probe-built-in', 'probe', '"Built-In"'),
    ('probe-primary', 'probe', '"PrimaryUsagePage"'),
    ('probe-gate', 'probe', '"gta4l-touch-hid"'),
    ('consumer-sink', 'consumer', 'native_touch_set_sink'),
    ('consumer-collection', 'consumer', 'DigitizerCollectionDispatch'),
    ('consumer-digitizer', 'consumer', '"sheng-touch-hid"'),
    ('consumer-report', 'consumer', 'handleReport'),
    ('glue-sink', 'glue', 'native_touch_set_sink'),
    ('glue-start', 'glue', '\tgta4l_hid_start();'),
    ('glue-scan', 'glue', 'himax_event_scan(gta4l_event'),
    ('glue-slot-id', 'glue', 'native_touch_ids[index] = (int)event->slot[index];'),
    ('glue-hid-fields', 'glue', 'hs=%d/%d/%u/%u/%x'),
    ('protocol-scan', 'protocol', 'himax_event_scan(const uint8_t *raw'),
    ('build-abi', 'build', 'from gta4l_hid_abi import'),
    ('build-slots', 'build', "'Compiled exact 207-slot vtable'"),
    ('build-owned', 'build', "'Only qualified HID methods overridden'"),
    ('abi-vptr', 'abi', 'VPTR = 0xfffffff005d045c0'),
    ('abi-owned', 'abi',
     'OWNED = [0, 1, 7, 14, 86, 87, 111, 171, 173, 180]'),
]


def load():
    return {
        'board': BOARD.read_text(),
        'defconfig': DEFCONFIG.read_text(),
        'probe': PROBE.read_text(),
        'consumer': CONSUMER.read_text(),
        'glue': GLUE.read_text(),
        'protocol': PROTOCOL.read_text(),
        'build': BUILD.read_text(),
        'abi': ABI.read_text(),
    }


def structural(texts):
    bad = []
    glob = texts['glue']
    board = tomllib.loads(texts['board'])
    archives = board.get('kernel', {}).get('archives', [])
    if 'build-gta4l-hid-input.py' not in archives:
        bad.append('hid-archive-not-in-kernel')
    if 'libGta4lHidInput.a' not in texts['defconfig']:
        bad.append('hid-not-force-loaded')
    if 'if (gta4l_touch_hid != 0u) {' not in glob or \
            '\tgta4l_hid_start();' not in glob:
        bad.append('hid-start-not-gated')
    if 'himax_event_scan(gta4l_event' not in glob or \
            'himax_event_decode(gta4l_event' in glob:
        bad.append('scan-not-used')
    if 'native_touch_count = event->count;' not in glob:
        bad.append('count-not-published')
    if 'native_touch_ids[index] = (int)event->slot[index];' not in glob:
        bad.append('slot-id-lost')
    service = glob[glob.find('gta4l_himax_events_service(void)'):]
    service = service[:service.find('\n}\n')]
    release = service.rfind('__atomic_store_n(&gta4l_events_lock, 0u')
    notify = service.rfind('gta4l_himax_notify();')
    if (release < 0) or (notify < 0) or (notify < release):
        bad.append('notify-inside-lock')
    if 'hs=%d/%d/%u/%u/%x' not in glob:
        bad.append('hid-fields-missing')
    if 'PE_parse_boot_argn("gta4l-touch-hid"' not in texts['probe']:
        bad.append('probe-gate-missing')
    if 'gta4l_hid_state[7]' not in glob:
        bad.append('hid-state-missing')
    return bad


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    for path in (BOARD, DEFCONFIG, PROBE, CONSUMER, GLUE, PROTOCOL, BUILD,
                 ABI):
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    texts = load()
    bad = [name for name, key, needle in NEEDLES
           if needle not in texts[key]] + structural(texts)
    if bad:
        raise SystemExit('T2 touch HID wiring missing: ' + ', '.join(bad))
    for name, key, needle in NEEDLES:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(needle, '')
        hit = [item[0] for item in NEEDLES
               if item[2] not in mutated[item[1]]]
        if name not in hit:
            raise SystemExit(f'{name}: removal was not detected')
    controls = [
        ('hid-start-removed', 'glue', '\tgta4l_hid_start();\n', ''),
        ('slot-id-index', 'glue',
         'native_touch_ids[index] = (int)event->slot[index];',
         'native_touch_ids[index] = (int)index;'),
        ('scan-to-decode', 'glue',
         'himax_event_scan(gta4l_event, GTA4L_TOUCH_EVENT_MS,',
         'himax_event_decode(gta4l_event, GTA4L_TOUCH_EVENT_MS,'),
        ('notify-removed', 'glue',
         '\t__atomic_store_n(&gta4l_events_lock, 0u, __ATOMIC_RELEASE);\n'
         '\tgta4l_himax_notify();\n',
         '\t__atomic_store_n(&gta4l_events_lock, 0u, __ATOMIC_RELEASE);\n'),
        ('probe-gate-open', 'probe',
         'unsigned touch = 1;\n    (void)PE_parse_boot_argn("gta4l-touch-hid", &touch, sizeof touch);',
         'unsigned touch = 0;'),
    ]
    for name, key, old, new in controls:
        mutated = dict(texts)
        assert old in mutated[key], f'{name}: control anchor missing'
        mutated[key] = mutated[key].replace(old, new, 1)
        if not structural(mutated):
            raise SystemExit(f'{name}: control was not detected')
    print(f'PASS T2 touch HID: archive and force-load, probe load/start, '
          f'dense physical slots, out-of-lock notification, HID counters; '
          f'controls rejected: {len(NEEDLES)} needles + {len(controls)} '
          f'structural')


if __name__ == '__main__':
    main()
