#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the T1 Himax touch board wiring without a device.

The gate pins the board.toml arguments and archive line, the kernel patch that
calls the board glue and appends the gta4l t1: line, the staged board glue
(clocks before QUP, ID before any SRAM write, GPIO reset last, HID on), the
build script's firmware hash binding and the report fields. Every pin is
removed once as a control. No kernel, image or device is touched.
"""
import argparse
import re
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'board.toml'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-himax-touch.patch'
SERIES = ROOT / 'patches' / 'xnu' / 'series'
GLUE = ROOT / 'package' / 'Gta4lHimaxTouch.c'
HEADER = ROOT / 'package' / 'Gta4lHimaxTouch.h'
PROTOCOL = ROOT / 'package' / 'HimaxTddiTouch.c'
BUILD = ROOT / 'scripts' / 'build-gta4l-himax-touch.py'

NEEDLES = [
    ('board-touch', 'board', '"gta4l-touch=1"'),
    ('board-spimode', 'board', '"gta4l-touch-spimode=3"'),
    ('board-hid-on', 'board', '"gta4l-touch-hid=1"'),
    ('board-poll', 'board', '"gta4l-touch-poll=1"'),
    ('board-reset', 'board', '"gta4l-touch-reset=1"'),
    ('board-archive', 'board', '"build-gta4l-himax-touch.py"'),
    ('series-entry', 'series', 'gta4l-himax-touch.patch'),
    ('patch-preflight', 'patch', 'gta4l_himax_preflight();'),
    ('patch-run', 'patch', 'gta4l_himax_start();'),
    ('patch-report', 'patch', '(void)gta4l_himax_report(touch, sizeof(touch));'),
    ('patch-report-buffer', 'patch', 'char touch[1024];'),
    ('arg-touch', 'header', '#define GTA4L_HIMAX_ARG "gta4l-touch"'),
    ('arg-spimode', 'header', '#define GTA4L_HIMAX_SPIMODE_ARG '
     '"gta4l-touch-spimode"'),
    ('arg-hid', 'header', '#define GTA4L_HIMAX_HID_ARG "gta4l-touch-hid"'),
    ('arg-reset', 'header', '#define GTA4L_HIMAX_RESET_ARG '
     '"gta4l-touch-reset"'),
    ('stage-clock', 'header', '#define GTA4L_HIMAX_STAGE_CLOCK 1u'),
    ('stage-upload', 'header', '#define GTA4L_HIMAX_STAGE_UPLOAD 8u'),
    ('stage-version', 'header', '#define GTA4L_HIMAX_STAGE_VERSION 9u'),
    ('stage-events', 'header', '#define GTA4L_HIMAX_STAGE_EVENTS 10u'),
    ('gcc-vote', 'glue', 'GTA4L_GCC_VOTE_SE0'),
    ('gcc-branch-page', 'glue', '#define GTA4L_GCC_BRANCH_PHYS 0x0141F000u'),
    ('gcc-halt-offset', 'glue', '#define GTA4L_GCC_HALT_CORE 0x00Cu'),
    ('gcc-cbcr-off', 'glue', '#define GTA4L_GCC_CBCR_CLK_OFF (1u << 31)'),
    ('gcc-halt-helper', 'glue', 'gta4l_himax_branch_off('),
    ('qup-wrapper', 'glue', '#define GTA4L_QUP_WRAP_PHYS 0x04AC0000u'),
    ('tlmm-east', 'glue', '#define GTA4L_TLMM_EAST_PHYS 0x00D00000u'),
    ('reset-latch', 'glue', 'GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO), 2u);'),
    ('poll-only', 'glue', 'gta4l_spi.poll_only ='),
    ('poll-guard', 'glue', 'if (gta4l_touch_poll == 0u) {'),
    ('summary-intid', 'glue', '#define GTA4L_TLMM_SUMMARY_INTID 259u'),
    ('progress-marker', 'glue', 'GTA4L_HIMAX_PROGRESS_HALT'),
    ('delay-sleep', 'glue', 'IOSleep((microseconds + 999u) / 1000u);'),
    ('delay-fault', 'glue', 'gta4l_delay_fault = 1u;'),
    ('rcg-snapshot', 'glue', 'gta4l_himax.rcg_cfg'),
    ('halt-check', 'glue', 'GTA4L_GCC_HALT_SE0'),
    ('tlmm-qup', 'glue', 'GTA4L_TLMM_CTL_MUX_QUP0'),
    ('tlmm-irq', 'glue', 'GTA4L_TLMM_INTR_EDGE_FALLING'),
    ('irq-latch', 'glue', 'gta4l_himax_irq_latch_init();'),
    ('event-edge-input', 'glue', '(level & 1u)'),
    ('event-read-error', 'glue', 'gta4l_himax.read_errors++;'),
    ('event-zero', 'glue', 'gta4l_himax.zero_reports++;'),
    ('event-exception', 'glue', 'gta4l_himax.exception_count++;'),
    ('event-fallback', 'glue', 'gta4l_himax.fallback_reports++;'),
    ('report-compact', 'glue', 'eg=%u lo=%u rd=%u re=%u de=%u'),
    ('geni-init', 'glue', 'geni_spi_init(&gta4l_spi)'),
    ('geni-clock', 'glue', 'geni_spi_set_clock(&gta4l_spi'),
    ('bus-init', 'glue', 'himax_bus_init(&gta4l_bus, &gta4l_io);'),
    ('id-match', 'glue', 'gta4l_himax_id_matches(id)'),
    ('id-83', 'glue', '(id[3] == 0x83u)'),
    ('id-2e', 'glue', '(id[1] == 0x2Eu)'),
    ('upload', 'glue', 'himax_upload(&gta4l_bus, &blob'),
    ('version-read', 'glue', 'gta4l_himax_read_info(&panel, &fw, &cid'),
    ('irq-attach', 'glue',
     'armcpu_spi_attach(GTA4L_TLMM_SUMMARY_INTID'),
    ('poll-thread', 'glue', 'kernel_thread_start(gta4l_himax_poll_thread'),
    ('hid-publish', 'glue', 'native_touch_xs[index]'),
    ('hid-report', 'glue', 'gta4l_himax.hid_reports++'),
    ('start-thread', 'glue', 'kernel_thread_start(gta4l_himax_thread'),
    ('start-delay', 'glue', 'IOSleep(60000u);'),
    ('report-stage', 'glue', '"\\ngta4l t1: st=%u/%d id=%02x%02x%02x%02x'),
    ('report-crc', 'glue', 'mc=%08x cc=%08x/%08x'),
    ('report-events', 'glue', 'up=%u ck=%u raw=%u last=%u'),
    ('report-interface', 'glue',
     'ci=%02x/%02x sm=%08x/%08x/%u gs=%08x/%08x/%u'),
    ('single-window-reg', 'glue',
     'gta4l_himax_spi_transfer(gta4l_himax_frame, NULL, len + 2u,'),
    ('single-window-addr', 'glue',
     'gta4l_himax_spi_transfer(gta4l_himax_frame, NULL, len + 6u,'),
    ('pin-snapshot', 'glue', 'gta4l_himax_snapshot_pins();'),
    ('loopback', 'glue', 'gta4l_himax_loopback();'),
    ('report-pin', 'glue',
     'pin=%08x/%08x/%08x/%08x/%08x/%08x'),
    ('report-loopback', 'glue', 'lb=%u/%08x'),
    ('report-attempts', 'glue', 'p0=%02x/%02x/%08x/%08x/%u'),
    ('detect-timing', 'glue', '20000u, 0u, 16u, 10000u, 1u, 1u'),
    ('conti-wake', 'protocol',
     'himax_bus_read(bus, HIMAX_REG_CONTI, &dummy, 1u)'),
    ('safe-mode-first', 'protocol', 'bus->safe_mode_first = state;'),
    ('safe-mode-last', 'protocol', 'bus->safe_mode_last = state;'),
    ('conti-readback', 'protocol', 'bus->conti_readback = conti;'),
    ('firmware-hash', 'build', 'bb4ae5973d32dfffa26506aac0f415e457a4daa3'
     'a21eb49da7f6339e9975d286'),
    ('firmware-bytes', 'build', 'FIRMWARE_BYTES = 131072'),
    ('firmware-generated', 'build', 'Gta4lHimaxPanels.h'),
    ('entry-preflight', 'build', "'gta4l_himax_preflight'"),
    ('entry-run', 'build', "'gta4l_himax_run'"),
    ('main-crc-protocol', 'protocol', 'local.main_crc != 0u'),
]


def load():
    return {
        'board': BOARD.read_text(),
        'series': SERIES.read_text(),
        'patch': PATCH.read_text(),
        'glue': GLUE.read_text(),
        'header': HEADER.read_text(),
        'protocol': PROTOCOL.read_text(),
        'build': BUILD.read_text(),
    }


def report_budgets(glue):
    """Worst-case widths of both gta4l t1: forms in the 1024-byte buffer.

    Every conversion is charged its full field width (u32/u64 decimals and
    hex), independent of the values a boot happens to produce. The line is
    rendered into char touch[1024] in the deadline panic, so 1023 characters
    must hold the literal text and every field. There are two forms: the
    compact success line (stage >= 7) and the verbose identification line.
    """
    starts = [match.start() for match in re.finditer(r'"\\ngta4l t1:', glue)]
    budgets = []
    pattern = re.compile(r'%[-+ #0]*(\d+)?(?:ll|l|h)?([diouxXcsp%])')
    for start in starts:
        match = re.search(r',\n\s*\(unsigned int\)gta4l_himax\.stage',
                          glue[start:])
        if match is None:
            continue
        end = start + match.start()
        literal = ''.join(
            re.findall(r'"((?:[^"\\]|\\.)*)"', glue[start:end]))
        text = literal.replace('\\n', '\n').replace('\\0', '\0')
        total = 0
        position = 0
        for match in pattern.finditer(text):
            total += match.start() - position
            conversion = match.group(2)
            if conversion == '%':
                total += 1
            elif conversion in 'di':
                total += max(int(match.group(1) or 0), 11)
            elif conversion in 'uxXo':
                total += max(int(match.group(1) or 0), 10)
            elif conversion == 'c':
                total += 1
            position = match.end()
        total += len(text) - position
        budgets.append(total)
    return budgets


def structural(texts):
    bad = []
    glue = texts['glue']
    board = tomllib.loads(texts['board'])
    args = board['payload']['kernel_args'] if 'payload' in board else []
    if 'gta4l-touch=1' not in args:
        bad.append('touch-not-in-payload')
    if 'gta4l-touch-hid=1' not in args:
        bad.append('hid-not-on')
    archives = board.get('kernel', {}).get('archives', [])
    if 'build-gta4l-himax-touch.py' not in archives:
        bad.append('archive-not-in-kernel')

    # The clock vote must precede the first QUP access.
    vote = glue.find('gta4l_himax_vote_clocks()')
    qup = glue.find('gta4l_himax_spi_init()')
    if (vote < 0) or (qup < 0) or (vote > qup):
        bad.append('qup-before-clock')

    # T1b read 0x0015F000, which is not GCC (base 0x01400000); the wrap0
    # branch/RCG page is GCC + 0x1F000. CLK_OFF is CBCR bit 31.
    if '0x015F000u' in glue:
        bad.append('stale-branch-page')
    if '#define GTA4L_GCC_BRANCH_PHYS 0x0141F000u' not in glue:
        bad.append('branch-page-wrong')
    for name, offset in (('GTA4L_GCC_HALT_M_AHB', '0x004u'),
                         ('GTA4L_GCC_HALT_S_AHB', '0x008u'),
                         ('GTA4L_GCC_HALT_CORE', '0x00Cu'),
                         ('GTA4L_GCC_HALT_CORE_2X', '0x014u'),
                         ('GTA4L_GCC_HALT_SE0', '0x144u')):
        if f'#define {name} {offset}' not in glue:
            bad.append('halt-offset-' + name.split('_')[-1].lower())
    if 'GTA4L_GCC_CBCR_CLK_OFF (1u << 31)' not in glue:
        bad.append('cbcr-off-not-bit31')
    if 'GTA4L_GCC_HALT_CORE_2X) & 1u' in glue:
        bad.append('halt-bit-zero')
    if 'gta4l_himax_branch_off(' not in glue:
        bad.append('halt-helper-missing')

    # The QUP wrapper is geniqup@4ac0000; 0x04a00000 is the GPI DMA page.
    if 'GTA4L_QUP_WRAP_PHYS 0x04A00000u' in glue:
        bad.append('wrapper-is-gpi-dma')
    if 'GTA4L_QUP_WRAP_PHYS 0x04AC0000u' not in glue:
        bad.append('wrapper-wrong')

    # No SE register is read inside the clock gate; the snapshot follows it,
    # and the QUP block is not even mapped before the gate returns.
    start = glue.find('gta4l_himax_vote_clocks(void)')
    end = glue.find('\n}\n', start)
    vote_body = glue[start:end] if start >= 0 else ''
    if (start < 0) or ('gta4l_se0' in vote_body):
        bad.append('se-before-clock-gate')
    gate = glue.find('if (gta4l_himax_vote_clocks() != 0)')
    qmap = glue.find('gta4l_se0 = ml_io_map')
    if (gate < 0) or (qmap < 0) or (gate > qmap):
        bad.append('qup-mapped-before-gate')
    stage = glue.find('\tgta4l_himax.stage = GTA4L_HIMAX_STAGE_CLOCK;')
    maps = glue.find('\tgta4l_gcc_branch = ml_io_map')
    if (stage < 0) or (maps < 0) or (stage > maps):
        bad.append('clock-stage-after-map')
    marker = glue.find('\tgta4l_himax.error = GTA4L_HIMAX_PROGRESS_MAP;')
    if (marker < 0) or (marker > maps):
        bad.append('map-not-marked')

    # GPIO 31 is east; pins_init must not touch it, and the reset must latch
    # the deasserted level before enabling the output.
    pins = glue[glue.find('gta4l_himax_pins_init(void)'):]
    pins = pins[:pins.find('\n}\n')]
    if 'GTA4L_TOUCH_RESET_GPIO' in pins:
        bad.append('reset-in-pins')
    reset = glue[glue.find('gta4l_himax_reset_pin(void *context)'):]
    reset = reset[:reset.find('\n}\n')]
    if 'gta4l_tlmm_east' not in reset:
        bad.append('reset-wrong-tile')
    latch = reset.find('GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO), 2u);')
    outen = reset.find('GTA4L_TLMM_CTL_MUX_GPIO | GTA4L_TLMM_CTL_OE')
    if (latch < 0) or (outen < 0) or (latch > outen):
        bad.append('reset-glitch')

    # Poll-only must not configure or attach the GPIO 80 interrupt, must not
    # attach GIC SPI 259, and must report a failed poll thread.
    events = glue[glue.find('gta4l_himax_start_events(void)'):]
    events = events[:events.find('\n}\n')]
    if 'if (gta4l_touch_poll == 0u) {' not in events:
        bad.append('poll-still-attaches')
    if 'armcpu_spi_attach(GTA4L_TLMM_SUMMARY_INTID' not in events:
        bad.append('poll-intid-missing')
    if 'return HIMAX_ERR_IO;' not in events:
        bad.append('poll-failure-hidden')
    if 'gta4l_spi.poll_only = (gta4l_touch_poll != 0u) ? 1 : 0;' not in glue:
        bad.append('geni-poll-only-missing')

    # Long protocol delays sleep; the short poll delay is bounded and marks
    # a fault that fails the transfer.
    delay = glue[glue.find('gta4l_himax_delay(void *context'):]
    delay = delay[:delay.find('\n}\n')]
    if 'IOSleep(' not in delay:
        bad.append('delay-never-sleeps')
    if 'GTA4L_HIMAX_SPIN_LIMIT' not in glue:
        bad.append('delay-unbounded')
    if 'gta4l_delay_fault = 1u;' not in delay:
        bad.append('delay-fault-not-marked')
    transfer = glue[glue.find('gta4l_himax_spi_transfer(const uint8_t *tx'):
                    glue.find('gta4l_himax_write_reg(void *context')]
    if 'gta4l_delay_fault' not in transfer:
        bad.append('transfer-ignores-fault')

    # The Himax transport must be installed after SPI setup and before the
    # first register access. T1c skipped it and failed at stage 4 with -1.
    bus_init = glue.find('himax_bus_init(&gta4l_bus, &gta4l_io);')
    spi = glue.find('\tresult = gta4l_himax_spi_init();')
    identify = glue.find('\tresult = gta4l_himax_identify(&path);')
    if (bus_init < 0) or (spi < 0) or (identify < 0) or (bus_init < spi) or \
            (bus_init > identify):
        bad.append('bus-init-order')
    if 'himax_bus_init(' not in glue:
        bad.append('bus-init-missing')

    # T1e: every write must leave as one chip-select window. The old glue sent
    # the header and the payload as two GENI commands; if fragmentation drops
    # chip select between them the password and address writes never land.
    write_reg = glue[glue.find('gta4l_himax_write_reg(void *context'):]
    write_reg = write_reg[:write_reg.find('\n}\n')]
    if write_reg.count('gta4l_himax_spi_transfer(') != 1:
        bad.append('write-reg-split')
    if 'len + 2u' not in write_reg:
        bad.append('write-reg-header-only')
    write_addr = glue[glue.find('gta4l_himax_write_addr(void *context'):]
    write_addr = write_addr[:write_addr.find('\n}\n')]
    if write_addr.count('gta4l_himax_spi_transfer(') != 1:
        bad.append('write-addr-split')
    if 'len + 6u' not in write_addr:
        bad.append('write-addr-header-only')
    if '#define GTA4L_HIMAX_FRAME_MAX (HIMAX_MAX_WRITE + 6u)' not in glue:
        bad.append('write-frame-unbounded')

    # Detection must use the vendor 16 tries at 10 ms with TCON release and
    # ADC reset; 6/5 ms is the firmware-load timing and was the T1d value.
    identify_body = glue[glue.find('gta4l_himax_identify(uint32_t *path)'):]
    if '20000u, 0u, 16u, 10000u, 1u, 1u' not in identify_body:
        bad.append('detect-timing')

    # T1f: mode 3 is the vendor/Arch baseline; the bootloader pin state is
    # read before the first TLMM write; loopback separates our RX path from
    # the chip; a safe-mode timeout falls through to the GPIO 31 pulse.
    if 'static uint32_t gta4l_touch_mode = 3u;' not in glue:
        bad.append('mode-default')
    if 'gta4l-touch-spimode=3' not in args:
        bad.append('mode-not-3')
    snap = glue.find('\tgta4l_himax_snapshot_pins();')
    pins = glue.find('\tgta4l_himax_pins_init();')
    if (snap < 0) or (pins < 0) or (snap > pins):
        bad.append('pin-snapshot-order')
    loop = glue.find('\tgta4l_himax_loopback();')
    spi = glue.find('\tresult = gta4l_himax_spi_init();')
    ident = glue.find('\tresult = gta4l_himax_identify(&path);')
    if (loop < 0) or (spi < 0) or (ident < 0) or (loop < spi) or (loop > ident):
        bad.append('loopback-order')
    if 'capture_attempt(0u);\n\tif (result == HIMAX_OK) {' not in identify_body:
        bad.append('p0-no-fallthrough')
    reset = identify_body.find('gta4l_himax_reset_pin(NULL);')
    p2 = identify_body.find('capture_attempt(2u);')
    if (reset < 0) or (p2 < 0) or (reset > p2):
        bad.append('reset-before-p2')

    # The wake read and the safe-mode state capture are protocol-layer duties.
    safe = texts['protocol']
    safe_body = safe[safe.find('himax_safe_mode(struct himax_bus *bus'):]
    wake = safe_body.find('himax_conti_wake(bus)')
    stop = safe_body.find('HIMAX_ADDR_CTRL_FW')
    if (wake < 0) or (stop < 0) or (wake > stop):
        bad.append('conti-wake-order')
    if 'bus->safe_mode_first = state;' not in safe_body:
        bad.append('safe-mode-first-missing')
    if ('bus->safe_mode_last = state;' not in safe_body or
            'bus->safe_mode_tries = retry + 1u;' not in safe_body):
        bad.append('safe-mode-last-missing')
    id_body = safe[safe.find('himax_id_read(struct himax_bus *bus'):]
    id_body = id_body[:id_body.find('\n}\n')]
    if 'retry < 5u' not in id_body:
        bad.append('id-read-not-retried')

    # The latest interface readbacks must reach the report.
    if 'gta4l_bus.conti_readback' not in glue or \
            'gta4l_bus.incr4_readback' not in glue:
        bad.append('conti-readback-not-reported')
    if 'gta4l_himax.geni_snap' not in glue:
        bad.append('geni-snapshot-not-reported')

    # The t1 line has its own 1024-byte panic buffer; the S5z line keeps its
    # 1280-byte budget. Worst case must fit 1023 characters.
    if 'char touch[1024];' not in texts['patch']:
        bad.append('report-buffer-missing')
    budgets = report_budgets(glue)
    if len(budgets) != 2 or max(budgets) > 1023:
        bad.append('report-budget-' + '/'.join(str(x) for x in budgets))

    # T1g: poll-only latches falling edges without the GIC; the service uses
    # the pad input bit (1), not the output latch (0); every event-path
    # outcome is counted; the compact form is selected only after stage 7.
    latch = glue[glue.find('gta4l_himax_irq_latch_init(void)'):]
    latch = latch[:latch.find('\n}\n')]
    if 'GTA4L_TLMM_INTR_ENABLE' in latch:
        bad.append('latch-forwards-irq')
    if 'GTA4L_TLMM_INTR_EDGE_FALLING' not in latch:
        bad.append('latch-not-edge')
    service = glue[glue.find('gta4l_himax_events_service(void)'):]
    service = service[:service.find('\n}\n')]
    if '(level & 1u)' not in service or '(level & 2u)' in service:
        bad.append('event-wrong-input-bit')
    if 'idle >= 12u' not in glue:
        bad.append('event-fallback-missing')
    if 'if (gta4l_himax.stage >= GTA4L_HIMAX_STAGE_BLOB) {' not in glue:
        bad.append('compact-not-gated')

    # The event path result must reach the report.
    if '\tresult = gta4l_himax_start_events();\n\tif (result != 0) {' not in glue:
        bad.append('events-result-dropped')

    # The ID gate must precede the blob parse and the upload.
    identify = glue.find('gta4l_himax_identify(&path)')
    blob = glue.find('himax_blob_parse(gta4l_panel->blob')
    upload = glue.find('himax_upload(&gta4l_bus, &blob')
    if (identify < 0) or (blob < 0) or (identify > blob):
        bad.append('blob-before-id')
    if (blob < 0) or (upload < 0) or (blob > upload):
        bad.append('upload-before-blob')
    if 'if (result != HIMAX_OK) {\n\t\tgta4l_himax.error = result;\n' \
            '\t\treturn;\n\t}\n\tgta4l_himax.stage = (path == 0u)' \
            not in glue:
        bad.append('id-not-gated')
    if not re.search(r'if \(gta4l_himax_id_matches\(id\)\) \{\s*\*path = 0u;',
                    glue):
        bad.append('id-no-reset-first')

    # GPIO reset must be the last identification path.
    soft = glue.find('/* Software reset, no GPIO. */')
    gpio = glue.find('/* GPIO pulse last')
    if (soft < 0) or (gpio < 0) or (soft > gpio):
        bad.append('gpio-not-last')
    if '(path == 2u) ? 1 : 0' not in glue:
        bad.append('upload-pin-not-gated')

    # The upload must be refused before any write on a bad main CRC.
    if 'if (gta4l_himax.main_crc != 0u) {' not in glue:
        bad.append('main-crc-not-gated')
    if 'himax_upload(&gta4l_bus, &blob, gta4l_cfg' not in glue:
        bad.append('upload-missing')
    if 'himax_reg_write32(bus, HIMAX_ADDR_SYSTEM_RESET' in glue:
        bad.append('board-writes-chip')

    # HID defaults on in code; =0 opts out on the command line.
    if 'static uint32_t gta4l_touch_hid;' not in glue:
        bad.append('hid-default-missing')
    if 'gta4l_touch_hid = (parsed && (value == 0)) ? 0u : 1u;' not in glue:
        bad.append('hid-default-missing')

    return bad


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    for path in (BOARD, PATCH, SERIES, GLUE, HEADER, PROTOCOL, BUILD):
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    texts = load()
    bad = [name for name, key, needle in NEEDLES
           if needle not in texts[key]] + structural(texts)
    if bad:
        raise SystemExit('T1 touch wiring missing: ' + ', '.join(bad))

    for name, key, needle in NEEDLES:
        mutated = dict(texts)
        mutated[key] = texts[key].replace(needle, '')
        hit = [item[0] for item in NEEDLES
               if item[2] not in mutated[item[1]]]
        if name not in hit:
            raise SystemExit(f'{name}: removal was not detected')

    controls = [
        ('gpio-first', 'glue',
         '\t/* Software reset, no GPIO. */\n', ''),
        ('id-not-gated', 'glue',
         '\tif (result != HIMAX_OK) {\n\t\tgta4l_himax.error = result;\n'
         '\t\treturn;\n\t}\n\tgta4l_himax.stage = (path == 0u) ? '
         'GTA4L_HIMAX_STAGE_ID :', '\tif (0) {\n\t}\n\tgta4l_himax.stage = '
         '(path == 0u) ? GTA4L_HIMAX_STAGE_ID :'),
        ('upload-pin-always', 'glue',
         '(path == 2u) ? 1 : 0', '1'),
        ('main-crc-open', 'glue',
         'if (gta4l_himax.main_crc != 0u) {', 'if (0) {'),
        ('hid-on', 'glue',
         'static uint32_t gta4l_touch_hid;',
         'static uint32_t gta4l_touch_hid = 1u;'),
        ('board-arg-dropped', 'board', '"gta4l-touch=1",\n', ''),
        ('branch-page-old', 'glue', '0x0141F000u', '0x015F000u'),
        ('cbcr-bit-zero', 'glue',
         'GTA4L_GCC_CBCR_CLK_OFF (1u << 31)',
         'GTA4L_GCC_CBCR_CLK_OFF (1u << 0)'),
        ('wrapper-gpi-dma', 'glue',
         'GTA4L_QUP_WRAP_PHYS 0x04AC0000u',
         'GTA4L_QUP_WRAP_PHYS 0x04A00000u'),
        ('reset-latch-removed', 'glue',
         '\tgta4l_himax_write32(gta4l_tlmm_east,\n'
         '\t    GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO), 2u);\n', ''),
        ('poll-attaches', 'glue',
         'if (gta4l_touch_poll == 0u) {\n\t\tgta4l_himax_irq_init();',
         'if (1) {\n\t\tgta4l_himax_irq_init();'),
        ('poll-only-dropped', 'glue',
         '\tgta4l_spi.poll_only = (gta4l_touch_poll != 0u) ? 1 : 0;\n', ''),
        ('clock-marker-dropped', 'glue',
         '\tgta4l_himax.stage = GTA4L_HIMAX_STAGE_CLOCK;\n'
         '\tgta4l_himax.error = GTA4L_HIMAX_PROGRESS_MAP;\n', ''),
        ('delay-spins-forever', 'glue',
         '\tif (microseconds >= 1000u) {\n'
         '\t\tIOSleep((microseconds + 999u) / 1000u);\n'
         '\t\treturn;\n\t}\n', ''),
        ('bus-init-removed', 'glue',
         '\thimax_bus_init(&gta4l_bus, &gta4l_io);\n', ''),
        ('bus-init-late', 'glue',
         '\thimax_bus_init(&gta4l_bus, &gta4l_io);\n'
         '\tgta4l_himax.stage = GTA4L_HIMAX_STAGE_ID;\n'
         '\tresult = gta4l_himax_identify(&path);\n',
         '\tgta4l_himax.stage = GTA4L_HIMAX_STAGE_ID;\n'
         '\tresult = gta4l_himax_identify(&path);\n'
         '\thimax_bus_init(&gta4l_bus, &gta4l_io);\n'),
        ('write-reg-split', 'glue',
         '\tif (gta4l_himax_spi_transfer(gta4l_himax_frame, NULL, len + 2u,\n'
         '\t    0) != 0) {\n\t\treturn HIMAX_ERR_IO;\n\t}\n',
         '\tif (gta4l_himax_spi_transfer(gta4l_himax_frame, NULL, 2u,\n'
         '\t    1) != 0) {\n\t\treturn HIMAX_ERR_IO;\n\t}\n'
         '\tif (gta4l_himax_spi_transfer(data, NULL, len, 0) != 0) {\n'
         '\t\treturn HIMAX_ERR_IO;\n\t}\n'),
        ('detect-timing-old', 'glue',
         '20000u, 0u, 16u, 10000u, 1u, 1u',
         '20000u, 0u, 6u, 5000u, 0u, 0u'),
        ('conti-wake-removed', 'protocol',
         '\tresult = himax_conti_wake(bus);\n'
         '\tif (result != HIMAX_OK) {\n\t\treturn result;\n\t}\n', ''),
        ('id-retry-dropped', 'protocol', 'retry < 5u', 'retry < 1u'),
        ('mode-1-default', 'glue',
         'static uint32_t gta4l_touch_mode = 3u;',
         'static uint32_t gta4l_touch_mode = 1u;'),
        ('pin-snapshot-removed', 'glue',
         '\tgta4l_himax_snapshot_pins();\n', ''),
        ('loopback-removed', 'glue',
         '\tgta4l_himax_loopback();\n', ''),
        ('p2-reset-removed', 'glue',
         '\tgta4l_himax_reset_pin(NULL);\n', ''),
        ('p0-early-return', 'glue',
         'capture_attempt(0u);\n\tif (result == HIMAX_OK) {',
         'capture_attempt(0u);\n\tif (result != HIMAX_OK) {\n'
         '\t\treturn result;\n\t}\n\tif (result == HIMAX_OK) {'),
        ('event-output-bit', 'glue',
         'if ((level & 1u) != 0u) {', 'if ((level & 2u) != 0u) {'),
        ('compact-always', 'glue',
         'if (gta4l_himax.stage >= GTA4L_HIMAX_STAGE_BLOB) {',
         'if (1) {'),
        ('fallback-removed', 'glue', 'idle >= 12u', 'idle >= 12000u'),
    ]
    for name, key, old, new in controls:
        mutated = dict(texts)
        assert old in mutated[key], f'{name}: control anchor missing'
        mutated[key] = mutated[key].replace(old, new, 1)
        if not structural(mutated):
            raise SystemExit(f'{name}: control was not detected')

    print('PASS T1g Himax touch wiring: boot args and archive, kernel calls '
          'and bsd_init, one chip-select window per write, mode 3 with the '
          'vendor 16 x 10 ms detection and TCON/ADC release, pre-init pin '
          'snapshot, GENI loopback, CONTI wake and ID retry, p0/p2 attempt '
          'capture with a GPIO 31 fall-through, latch-driven poll-only events '
          'on the pad input bit, counted read/decode/zero/exception outcomes, '
          'bounded fallback reads, edge and level counters, compact success '
          'line with the verbose form on early failure, correct GCC page and '
          'CBCR halt bits, wrapper page, clock gate before any QUP map/read, '
          'east-tile reset with a latched output, transport init after SPI '
          'setup and before identify, ID before blob/upload, main CRC before '
          'any write, HID on, firmware hash '
          f'binding; controls rejected: {len(NEEDLES)} needles + '
          f'{len(controls)} structural')


if __name__ == '__main__':
    main()
